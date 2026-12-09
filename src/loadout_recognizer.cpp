#include "loadout_recognizer.hpp"

#include "hud_recognizer.hpp"

#include <algorithm>
#include <cmath>
#include <cwctype>

namespace hd2 {

namespace {

bool IsPngExtension(const std::filesystem::path& p) {
    std::wstring ext = p.extension().wstring();
    for (wchar_t& c : ext) c = static_cast<wchar_t>(std::towlower(c));
    return ext == L".png";
}

}  // namespace

std::array<float, 32 * 32 * 3> LoadoutRecognizer::BuildFeatureFromRect(
    const BgraImage& src, int x, int y, int w, int h) {
    std::array<float, 32 * 32 * 3> f{};
    if (src.Empty() || w <= 0 || h <= 0) return f;

    // Crop inner ~86% directly in one pass (zero heap allocations) to ignore border alignment jitter.
    const int margin_x = std::max(1, w / 14);
    const int margin_y = std::max(1, h / 14);
    const int rx0 = std::clamp(x + margin_x, 0, src.width - 1);
    const int ry0 = std::clamp(y + margin_y, 0, src.height - 1);
    const int rx1 = std::clamp(x + w - margin_x, rx0 + 1, src.width);
    const int ry1 = std::clamp(y + h - margin_y, ry0 + 1, src.height);
    const int cw = rx1 - rx0;
    const int ch = ry1 - ry0;

    double sum = 0.0;
    size_t k = 0;
    for (int dy = 0; dy < 32; ++dy) {
        const float fy = (static_cast<float>(dy) + 0.5f) * static_cast<float>(ch) / 32.0f - 0.5f;
        const int sy0 = std::clamp(static_cast<int>(std::floor(fy)), 0, ch - 1);
        const int sy1 = std::min(sy0 + 1, ch - 1);
        const float wy = std::clamp(fy - static_cast<float>(sy0), 0.0f, 1.0f);

        const size_t row0 = static_cast<size_t>(ry0 + sy0) * static_cast<size_t>(src.width);
        const size_t row1 = static_cast<size_t>(ry0 + sy1) * static_cast<size_t>(src.width);

        for (int dx = 0; dx < 32; ++dx) {
            const float fx = (static_cast<float>(dx) + 0.5f) * static_cast<float>(cw) / 32.0f - 0.5f;
            const int sx0 = std::clamp(static_cast<int>(std::floor(fx)), 0, cw - 1);
            const int sx1 = std::min(sx0 + 1, cw - 1);
            const float wx = std::clamp(fx - static_cast<float>(sx0), 0.0f, 1.0f);

            const size_t i00 = (row0 + static_cast<size_t>(rx0 + sx0)) * 4u;
            const size_t i10 = (row0 + static_cast<size_t>(rx0 + sx1)) * 4u;
            const size_t i01 = (row1 + static_cast<size_t>(rx0 + sx0)) * 4u;
            const size_t i11 = (row1 + static_cast<size_t>(rx0 + sx1)) * 4u;

            auto interp = [&](int c) -> float {
                const float top = static_cast<float>(src.bgra[i00 + c]) * (1.0f - wx) +
                                  static_cast<float>(src.bgra[i10 + c]) * wx;
                const float bot = static_cast<float>(src.bgra[i01 + c]) * (1.0f - wx) +
                                  static_cast<float>(src.bgra[i11 + c]) * wx;
                return top * (1.0f - wy) + bot * wy;
            };

            // Attenuate bottom-right corner where count badges appear in HUD/Loadout icons.
            const float weight = (dx >= 20 && dy >= 20) ? 0.15f : 1.0f;
            const float rv = interp(2) * weight;
            const float gv = interp(1) * weight;
            const float bv = interp(0) * weight;
            f[k++] = rv;
            f[k++] = gv;
            f[k++] = bv;
            sum += static_cast<double>(rv) + static_cast<double>(gv) + static_cast<double>(bv);
        }
    }

    const double mean = sum / static_cast<double>(f.size());
    double sq = 0.0;
    for (float& v : f) {
        v = static_cast<float>(v - mean);
        sq += static_cast<double>(v) * static_cast<double>(v);
    }
    const double denom = std::sqrt(sq);
    if (denom > 1e-6) {
        for (float& v : f) v = static_cast<float>(v / denom);
    }
    return f;
}

std::array<float, 32 * 32 * 3> LoadoutRecognizer::BuildFeature(const BgraImage& img) {
    if (img.Empty()) return {};
    return BuildFeatureFromRect(img, 0, 0, img.width, img.height);
}

float LoadoutRecognizer::CompareIcons(const BgraImage& a, const BgraImage& b) {
    if (a.Empty() || b.Empty()) return -1.0f;
    const auto fa = BuildFeature(a);
    const auto fb = BuildFeature(b);
    double dot = 0.0;
    for (size_t i = 0; i < fa.size(); ++i) dot += static_cast<double>(fa[i]) * static_cast<double>(fb[i]);
    return static_cast<float>(dot);
}

int LoadoutRecognizer::LoadIconCache(FastScreenCapturer& capturer, const std::filesystem::path& icon_cache_dir) {
    std::error_code ec;
    if (!std::filesystem::exists(icon_cache_dir, ec)) return 0;

    std::unordered_map<std::string, IconFeature> loaded;
    for (const auto& entry : std::filesystem::directory_iterator(icon_cache_dir, ec)) {
        if (!entry.is_regular_file(ec) || !IsPngExtension(entry.path())) continue;
        const std::string id = WideToUtf8(entry.path().stem().wstring());
        if (id.empty()) continue;
        BgraImage img;
        std::string err;
        if (capturer.LoadPng(entry.path(), img, err) && !img.Empty()) {
            IconFeature feat;
            feat.feat = BuildFeature(img);
            feat.img = std::move(img);
            loaded[id] = std::move(feat);
        }
    }

    std::lock_guard<std::mutex> lk(cache_mtx_);
    for (auto& [id, feat] : loaded) {
        icon_cache_[id] = std::move(feat);
    }
    return static_cast<int>(icon_cache_.size());
}

void LoadoutRecognizer::CacheIcon(FastScreenCapturer& capturer, const std::filesystem::path& icon_cache_dir,
                                  const std::string& stratagem_id, const BgraImage& icon) {
    if (stratagem_id.empty() || icon.Empty()) return;
    {
        std::lock_guard<std::mutex> lk(cache_mtx_);
        if (icon_cache_.find(stratagem_id) != icon_cache_.end()) return;
    }

    IconFeature feat;
    feat.img = icon;
    feat.feat = BuildFeature(icon);
    {
        std::lock_guard<std::mutex> lk(cache_mtx_);
        if (icon_cache_.find(stratagem_id) != icon_cache_.end()) return;
        icon_cache_[stratagem_id] = std::move(feat);
    }

    std::string err;
    capturer.SavePng(icon, icon_cache_dir / Utf8ToWide(stratagem_id + ".png"), err);
}

bool LoadoutRecognizer::CopyCachedIcon(const std::string& stratagem_id, BgraImage& out_icon) const {
    std::lock_guard<std::mutex> lk(cache_mtx_);
    auto it = icon_cache_.find(stratagem_id);
    if (it == icon_cache_.end()) return false;
    out_icon = it->second.img;
    return !out_icon.Empty();
}

int LoadoutRecognizer::CachedIconCount() const {
    std::lock_guard<std::mutex> lk(cache_mtx_);
    return static_cast<int>(icon_cache_.size());
}

LoadoutScanResult LoadoutRecognizer::RecognizeLoadout(const BgraImage& full_frame,
                                                      const RectI& saved_anchor,
                                                      const StratagemDatabase& db) const {
    LoadoutScanResult res{};
    if (full_frame.Empty()) {
        res.message = "截屏为空，无法识别选装界面";
        return res;
    }

    // Snapshot feature vectors under lock so recognition never holds mutex during heavy math.
    std::vector<std::pair<std::string, std::array<float, 32 * 32 * 3>>> features;
    std::array<float, 32 * 32 * 3> reinforce_feat{};
    bool has_reinforce = false;
    {
        std::lock_guard<std::mutex> lk(cache_mtx_);
        features.reserve(icon_cache_.size());
        for (const auto& [id, feat] : icon_cache_) {
            if (id == "reinforce") {
                reinforce_feat = feat.feat;
                has_reinforce = true;
            }
            features.emplace_back(id, feat.feat);
        }
    }

    RectI anchor = saved_anchor;

    // If not yet calibrated, attempt multi-scale localization of the Reinforce icon in lower-left quadrant
    // (same geometric relationship observed in HD2 Hellpod Loadout screen).
    if (!anchor.Valid()) {
        if (!has_reinforce) {
            res.message = "尚未缓存增援(reinforce)基准图标且未标定选装区域。请先在战局按 Ctrl 识别一次或手动在设置页挑选 4 个携带战备。";
            return res;
        }

        const int half_w = full_frame.width / 2;
        const int half_h = full_frame.height / 2;
        const int min_sz = std::max(24, full_frame.width / 80);
        const int max_sz = std::max(min_sz + 8, full_frame.width / 32);

        float best_sc = -1.0f;
        RectI best_rc{};
        for (int sz = min_sz; sz <= max_sz; sz += std::max(4, (max_sz - min_sz) / 8)) {
            const int step = std::max(6, sz / 4);
            for (int y = half_h; y + sz < full_frame.height; y += step) {
                for (int x = 0; x + sz < half_w; x += step) {
                    const auto pf = BuildFeatureFromRect(full_frame, x, y, sz, sz);
                    double dot = 0.0;
                    for (size_t i = 0; i < pf.size(); ++i) {
                        dot += static_cast<double>(pf[i]) * static_cast<double>(reinforce_feat[i]);
                    }
                    if (static_cast<float>(dot) > best_sc) {
                        best_sc = static_cast<float>(dot);
                        best_rc = {x, y, sz, sz};
                    }
                }
            }
        }
        if (best_sc < 0.65f) {
            res.message = "未在当前画面检测到空投舱选装界面的增援锚点 (最高分=" + std::to_string(best_sc) + ")";
            return res;
        }
        anchor = best_rc;
        res.calibrated_now = true;
    }

    res.anchor_rect = anchor;
    if (features.size() < 4) {
        res.message = "本地图标缓存不足 (" + std::to_string(features.size()) +
                      " 个)。进入战局使用动态轮盘时会自动缓存高清游戏原图，也可在设置页手动选择 4 个携带战备。";
        return res;
    }

    // Compute 4 carried stratagem slot rects below the Reinforce anchor.
    const int refer_sz = std::clamp(anchor.w, 8, 512);
    const int icon_sz = static_cast<int>(std::ceil(refer_sz * 1.6f));
    const int gap = static_cast<int>(std::lround(refer_sz * 0.3f));
    const int y0 = anchor.y + static_cast<int>(std::lround(refer_sz * 1.4f));

    int matched_count = 0;
    for (int s = 0; s < 4; ++s) {
        const int sx = anchor.x + s * (icon_sz + gap);
        if (sx < 0 || y0 < 0 || sx + icon_sz > full_frame.width || y0 + icon_sz > full_frame.height) {
            continue;
        }
        const auto sf = BuildFeatureFromRect(full_frame, sx, y0, icon_sz, icon_sz);

        float best_sc = -1.0f;
        std::string best_id;
        for (const auto& [id, feat_vec] : features) {
            const StratagemEntry* entry = db.FindById(id);
            if (entry && entry->color == StratagemColor::Yellow) continue;  // Carried loadout slots exclude yellow mission stratagems
            double dot = 0.0;
            for (size_t i = 0; i < sf.size(); ++i) {
                dot += static_cast<double>(sf[i]) * static_cast<double>(feat_vec[i]);
            }
            if (static_cast<float>(dot) > best_sc) {
                best_sc = static_cast<float>(dot);
                best_id = id;
            }
        }
        if (best_sc >= 0.55f && !best_id.empty()) {
            res.matched_ids[s] = best_id;
            res.scores[s] = best_sc;
            ++matched_count;
        }
    }

    res.ok = (matched_count > 0);
    res.message = res.ok
                      ? ("选装界面识别完成，匹配 " + std::to_string(matched_count) + "/4 个战备")
                      : "选装槽位未匹配到已知缓存图标，请先在战局自动缓存图标或手动选择";
    return res;
}

}  // namespace hd2
