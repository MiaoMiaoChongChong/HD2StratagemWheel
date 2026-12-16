#include "loadout_recognizer.hpp"

#include "hud_recognizer.hpp"

#include <algorithm>
#include <cmath>

namespace hd2 {

std::array<float, 32 * 32 * 3> LoadoutRecognizer::BuildFeature(const BgraImage& img) {
    std::array<float, 32 * 32 * 3> f{};
    if (img.Empty()) return f;

    // Crop inner 86% to ignore slight border alignment jitter, avoiding bottom-right ammo badge area.
    const int margin_x = std::max(1, img.width / 14);
    const int margin_y = std::max(1, img.height / 14);
    const BgraImage norm = HudStratagemRecognizer::CropAndResizeIcon(
        img, margin_x, margin_y,
        std::max(1, img.width - margin_x * 2),
        std::max(1, img.height - margin_y * 2),
        32);
    if (norm.Empty()) return f;

    double sum = 0.0;
    size_t k = 0;
    for (int y = 0; y < 32; ++y) {
        for (int x = 0; x < 32; ++x) {
            const size_t idx = (static_cast<size_t>(y) * 32u + static_cast<size_t>(x)) * 4u;
            // Attenuate bottom-right corner where count badges appear in HUD/Loadout icons.
            const float w = (x >= 20 && y >= 20) ? 0.15f : 1.0f;
            f[k++] = static_cast<float>(norm.bgra[idx + 2]) * w;
            f[k++] = static_cast<float>(norm.bgra[idx + 1]) * w;
            f[k++] = static_cast<float>(norm.bgra[idx + 0]) * w;
        }
    }
    for (float v : f) sum += v;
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

    int count = 0;
    for (const auto& entry : std::filesystem::directory_iterator(icon_cache_dir, ec)) {
        if (!entry.is_regular_file() || entry.path().extension() != L".png") continue;
        const std::string id = entry.path().stem().string();
        BgraImage img;
        std::string err;
        if (capturer.LoadPng(entry.path(), img, err) && !img.Empty()) {
            IconFeature feat;
            feat.feat = BuildFeature(img);
            feat.img = std::move(img);
            icon_cache_[id] = std::move(feat);
            ++count;
        }
    }
    return count;
}

int LoadoutRecognizer::LoadWikiIconCache(FastScreenCapturer& capturer, const std::filesystem::path& wiki_icons_dir) {
    std::error_code ec;
    if (!std::filesystem::exists(wiki_icons_dir, ec)) return 0;

    int count = 0;
    for (const auto& entry : std::filesystem::directory_iterator(wiki_icons_dir, ec)) {
        if (!entry.is_regular_file(ec) || entry.path().extension() != L".png") continue;
        const std::string id = entry.path().stem().string();
        BgraImage img;
        std::string err;
        if (capturer.LoadPng(entry.path(), img, err) && !img.Empty()) {
            wiki_icon_cache_[id] = std::move(img);
            ++count;
        }
    }
    return count;
}

bool LoadoutRecognizer::RegisterInGameIcon(const std::string& stratagem_id, const BgraImage& icon) {
    if (stratagem_id.empty() || icon.Empty()) return false;
    if (icon_cache_.find(stratagem_id) != icon_cache_.end()) return false;

    IconFeature feat;
    feat.img = icon;
    feat.feat = BuildFeature(icon);
    icon_cache_[stratagem_id] = std::move(feat);
    return true;
}

void LoadoutRecognizer::RegisterWikiIcon(const std::string& stratagem_id, BgraImage icon) {
    if (stratagem_id.empty() || icon.Empty()) return;
    wiki_icon_cache_[stratagem_id] = std::move(icon);
}

bool LoadoutRecognizer::CacheIcon(FastScreenCapturer& capturer, const std::filesystem::path& icon_cache_dir,
                                  const std::string& stratagem_id, const BgraImage& icon) {
    if (!RegisterInGameIcon(stratagem_id, icon)) return false;
    std::string err;
    capturer.SavePng(icon, icon_cache_dir / (stratagem_id + ".png"), err);
    return true;
}

int LoadoutRecognizer::ClearIconCache(const std::filesystem::path& icon_cache_dir) {
    icon_cache_.clear();
    int removed = 0;
    std::error_code ec;
    if (!std::filesystem::exists(icon_cache_dir, ec)) return 0;
    for (const auto& entry : std::filesystem::directory_iterator(icon_cache_dir, ec)) {
        if (entry.is_regular_file(ec) && entry.path().extension() == L".png") {
            std::error_code rm_ec;
            if (std::filesystem::remove(entry.path(), rm_ec) && !rm_ec) {
                ++removed;
            }
        }
    }
    return removed;
}

const BgraImage* LoadoutRecognizer::GetCachedIcon(const std::string& stratagem_id) const {
    auto it = icon_cache_.find(stratagem_id);
    if (it != icon_cache_.end()) return &it->second.img;
    auto wit = wiki_icon_cache_.find(stratagem_id);
    if (wit != wiki_icon_cache_.end()) return &wit->second;
    return nullptr;
}

LoadoutScanResult LoadoutRecognizer::RecognizeLoadout(const BgraImage& full_frame,
                                                      const RectI& saved_anchor,
                                                      const StratagemDatabase& db,
                                                      UiLanguage lang) const {
    const bool en = IsEnglish(lang);
    LoadoutScanResult res{};
    if (full_frame.Empty()) {
        res.message = en ? "Empty screenshot; cannot scan the loadout screen"
                         : "截屏为空，无法识别选装界面";
        return res;
    }

    RectI anchor = saved_anchor;

    // If not yet calibrated, attempt multi-scale localization of the Reinforce icon in lower-left quadrant
    // (same geometric relationship observed in HD2 Hellpod Loadout screen).
    if (!anchor.Valid()) {
        auto ref_it = icon_cache_.find("reinforce");
        if (ref_it == icon_cache_.end()) {
            res.message = en
                ? "Reinforce anchor icon is not cached yet and loadout region is uncalibrated. Open the stratagem HUD once in-mission to cache icons, or pick your 4 loadout slots manually in Settings."
                : "尚未缓存增援(reinforce)基准图标且未标定选装区域。请先在战局按 Ctrl 识别一次或手动在设置页挑选 4 个携带战备。";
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
                    const BgraImage patch = HudStratagemRecognizer::CropAndResizeIcon(full_frame, x, y, sz, sz, 32);
                    const auto pf = BuildFeature(patch);
                    double dot = 0.0;
                    for (size_t i = 0; i < pf.size(); ++i) {
                        dot += static_cast<double>(pf[i]) * static_cast<double>(ref_it->second.feat[i]);
                    }
                    if (static_cast<float>(dot) > best_sc) {
                        best_sc = static_cast<float>(dot);
                        best_rc = {x, y, sz, sz};
                    }
                }
            }
        }
        if (best_sc < 0.65f) {
            res.message = en
                ? ("Could not detect the Reinforce anchor on the Hellpod loadout screen (best score=" + std::to_string(best_sc) + ")")
                : ("未在当前画面检测到空投舱选装界面的增援锚点 (最高分=" + std::to_string(best_sc) + ")");
            return res;
        }
        anchor = best_rc;
        res.calibrated_now = true;
    }

    res.anchor_rect = anchor;
    if (icon_cache_.size() < 4) {
        res.message = en
            ? ("Not enough cached icons (" + std::to_string(icon_cache_.size()) +
               "). In-game icons are cached automatically when using the live wheel, or select your 4 loadout slots manually in Settings.")
            : ("本地图标缓存不足 (" + std::to_string(icon_cache_.size()) +
               " 个)。进入战局使用动态轮盘时会自动缓存高清游戏原图，也可在设置页手动选择 4 个携带战备。");
        return res;
    }

    // Compute 4 carried stratagem slot rects below the Reinforce anchor.
    const int refer_sz = anchor.w;
    const int icon_sz = static_cast<int>(std::ceil(refer_sz * 1.6f));
    const int gap = static_cast<int>(std::lround(refer_sz * 0.3f));
    const int y0 = anchor.y + static_cast<int>(std::lround(refer_sz * 1.4f));

    int matched_count = 0;
    for (int s = 0; s < 4; ++s) {
        const int sx = anchor.x + s * (icon_sz + gap);
        if (sx < 0 || y0 < 0 || sx + icon_sz > full_frame.width || y0 + icon_sz > full_frame.height) {
            continue;
        }
        const BgraImage slot_img = HudStratagemRecognizer::CropAndResizeIcon(full_frame, sx, y0, icon_sz, icon_sz, 32);
        const auto sf = BuildFeature(slot_img);

        float best_sc = -1.0f;
        std::string best_id;
        for (const auto& [id, feat] : icon_cache_) {
            const StratagemEntry* entry = db.FindById(id);
            if (entry && entry->color == StratagemColor::Yellow) continue;  // Carried loadout slots exclude yellow mission stratagems
            double dot = 0.0;
            for (size_t i = 0; i < sf.size(); ++i) {
                dot += static_cast<double>(sf[i]) * static_cast<double>(feat.feat[i]);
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
    if (en) {
        res.message = res.ok
                          ? ("Loadout scan complete: matched " + std::to_string(matched_count) + "/4 stratagems")
                          : "No loadout slots matched cached icons. Use the wheel in-mission to cache icons first, or pick them manually.";
    } else {
        res.message = res.ok
                          ? ("选装界面识别完成，匹配 " + std::to_string(matched_count) + "/4 个战备")
                          : "选装槽位未匹配到已知缓存图标，请先在战局自动缓存图标或手动选择";
    }
    return res;
}

}  // namespace hd2
