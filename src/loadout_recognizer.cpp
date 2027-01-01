#include "loadout_recognizer.hpp"

#include "hud_recognizer.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <unordered_set>
#include <vector>

namespace hd2 {

namespace {

float DotFeature(const std::array<float, 32 * 32 * 3>& a,
                 const std::array<float, 32 * 32 * 3>& b) {
    float s0 = 0.0f;
    float s1 = 0.0f;
    float s2 = 0.0f;
    float s3 = 0.0f;
    for (size_t i = 0; i < a.size(); i += 4) {
        s0 += a[i + 0] * b[i + 0];
        s1 += a[i + 1] * b[i + 1];
        s2 += a[i + 2] * b[i + 2];
        s3 += a[i + 3] * b[i + 3];
    }
    return (s0 + s1) + (s2 + s3);
}

// Ultra-fast 4x4 contrast precheck to skip uniform dark/gray background panels during coarse sliding-window scan.
bool HasCoarsePatchContrast(const BgraImage& img, int x, int y, int sz) {
    const int x_end = std::min(img.width - 1, x + sz - 1);
    const int y_end = std::min(img.height - 1, y + sz - 1);
    const int x_start = std::max(0, x);
    const int y_start = std::max(0, y);
    if (x_end <= x_start || y_end <= y_start) return false;

    const int span_x = x_end - x_start;
    const int span_y = y_end - y_start;
    const uint8_t* base = img.bgra.data();
    const size_t stride = static_cast<size_t>(img.width) * 4u;
    int min_v = 255 * 3;
    int max_v = 0;
    for (int gy = 0; gy < 4; ++gy) {
        const int sy = y_start + (span_y * (gy * 2 + 1)) / 8;
        const uint8_t* row = base + static_cast<size_t>(sy) * stride;
        for (int gx = 0; gx < 4; ++gx) {
            const int sx = x_start + (span_x * (gx * 2 + 1)) / 8;
            const size_t o = static_cast<size_t>(sx) * 4u;
            const int v = static_cast<int>(row[o + 0]) + static_cast<int>(row[o + 1]) + static_cast<int>(row[o + 2]);
            if (v < min_v) min_v = v;
            if (v > max_v) max_v = v;
        }
    }
    return (max_v - min_v) >= 36;  // >= 12 gray levels average across R+G+B
}

}  // namespace

bool LoadoutRecognizer::BuildFeatureFromRoi(const BgraImage& full_frame,
                                            int x, int y, int w, int h,
                                            std::array<float, 32 * 32 * 3>& out_feat) {
    out_feat.fill(0.0f);
    if (full_frame.Empty() || w <= 0 || h <= 0) return false;

    // Crop inner ~86% directly in a single allocation-free bilinear pass to ignore slight border alignment
    // jitter and avoid double resampling.
    const float rx = static_cast<float>(x) + static_cast<float>(w) * (1.0f / 14.0f);
    const float ry = static_cast<float>(y) + static_cast<float>(h) * (1.0f / 14.0f);
    const float rw = std::max(1.0f, static_cast<float>(w) * (12.0f / 14.0f));
    const float rh = std::max(1.0f, static_cast<float>(h) * (12.0f / 14.0f));

    const int max_sx = full_frame.width - 1;
    const int max_sy = full_frame.height - 1;
    const float fmax_sx = static_cast<float>(max_sx);
    const float fmax_sy = static_cast<float>(max_sy);
    const float step_x = rw * (1.0f / 32.0f);
    const float step_y = rh * (1.0f / 32.0f);

    int ix0[32];
    int ix1[32];
    float wx[32];
    int iy0[32];
    int iy1[32];
    float wy[32];
    for (int i = 0; i < 32; ++i) {
        const float fx = std::clamp(rx + (static_cast<float>(i) + 0.5f) * step_x - 0.5f, 0.0f, fmax_sx);
        const int sx = static_cast<int>(fx);
        ix0[i] = sx * 4;
        ix1[i] = std::min(sx + 1, max_sx) * 4;
        wx[i] = fx - static_cast<float>(sx);

        const float fy = std::clamp(ry + (static_cast<float>(i) + 0.5f) * step_y - 0.5f, 0.0f, fmax_sy);
        const int sy = static_cast<int>(fy);
        iy0[i] = sy;
        iy1[i] = std::min(sy + 1, max_sy);
        wy[i] = fy - static_cast<float>(sy);
    }

    const uint8_t* base = full_frame.bgra.data();
    const size_t stride = static_cast<size_t>(full_frame.width) * 4u;
    double sum = 0.0;
    size_t k = 0;
    for (int dy = 0; dy < 32; ++dy) {
        const float fwy = wy[dy];
        const float omy = 1.0f - fwy;
        const uint8_t* r0 = base + static_cast<size_t>(iy0[dy]) * stride;
        const uint8_t* r1 = base + static_cast<size_t>(iy1[dy]) * stride;
        for (int dx = 0; dx < 32; ++dx) {
            const int o0 = ix0[dx];
            const int o1 = ix1[dx];
            const float fwx = wx[dx];
            const float omx = 1.0f - fwx;
            const float w00 = omx * omy;
            const float w10 = fwx * omy;
            const float w01 = omx * fwy;
            const float w11 = fwx * fwy;
            // Attenuate bottom-right corner where count badges appear in HUD/Loadout icons.
            const float mask_w = (dx >= 20 && dy >= 20) ? 0.15f : 1.0f;

            const float b = (w00 * static_cast<float>(r0[o0 + 0]) + w10 * static_cast<float>(r0[o1 + 0]) +
                             w01 * static_cast<float>(r1[o0 + 0]) + w11 * static_cast<float>(r1[o1 + 0])) * mask_w;
            const float g = (w00 * static_cast<float>(r0[o0 + 1]) + w10 * static_cast<float>(r0[o1 + 1]) +
                             w01 * static_cast<float>(r1[o0 + 1]) + w11 * static_cast<float>(r1[o1 + 1])) * mask_w;
            const float r = (w00 * static_cast<float>(r0[o0 + 2]) + w10 * static_cast<float>(r0[o1 + 2]) +
                             w01 * static_cast<float>(r1[o0 + 2]) + w11 * static_cast<float>(r1[o1 + 2])) * mask_w;

            out_feat[k++] = r;
            out_feat[k++] = g;
            out_feat[k++] = b;
            sum += static_cast<double>(r) + static_cast<double>(g) + static_cast<double>(b);
        }
    }

    const float mean = static_cast<float>(sum / static_cast<double>(out_feat.size()));
    double sq = 0.0;
    for (float& v : out_feat) {
        v -= mean;
        sq += static_cast<double>(v) * static_cast<double>(v);
    }
    const double denom = std::sqrt(sq);
    if (denom <= 1e-4) {
        out_feat.fill(0.0f);
        return false;
    }
    const float inv_denom = static_cast<float>(1.0 / denom);
    for (float& v : out_feat) v *= inv_denom;
    return true;
}

std::array<float, 32 * 32 * 3> LoadoutRecognizer::BuildFeature(const BgraImage& img) {
    std::array<float, 32 * 32 * 3> f{};
    if (img.Empty()) return f;
    BuildFeatureFromRoi(img, 0, 0, img.width, img.height, f);
    return f;
}

float LoadoutRecognizer::CompareIcons(const BgraImage& a, const BgraImage& b) {
    if (a.Empty() || b.Empty()) return -1.0f;
    std::array<float, 32 * 32 * 3> fa{};
    std::array<float, 32 * 32 * 3> fb{};
    if (!BuildFeatureFromRoi(a, 0, 0, a.width, a.height, fa) ||
        !BuildFeatureFromRoi(b, 0, 0, b.width, b.height, fb)) {
        return -1.0f;
    }
    return DotFeature(fa, fb);
}

int LoadoutRecognizer::LoadIconCache(FastScreenCapturer& capturer, const std::filesystem::path& icon_cache_dir) {
    std::error_code ec;
    if (!std::filesystem::exists(icon_cache_dir, ec) || ec) return 0;

    int count = 0;
    for (std::filesystem::directory_iterator dir_it(icon_cache_dir, ec), end;
         !ec && dir_it != end;
         dir_it.increment(ec)) {
        const auto& entry = *dir_it;
        std::error_code f_ec;
        if (!entry.is_regular_file(f_ec) || f_ec || entry.path().extension() != L".png") continue;
        const std::string id = WideToUtf8(entry.path().stem().wstring());
        if (id.empty()) continue;
        BgraImage img;
        std::string err;
        if (capturer.LoadPng(entry.path(), img, err) && !img.Empty()) {
            auto feat = std::make_shared<IconFeature>();
            feat->feat = BuildFeature(img);
            feat->img = std::move(img);
            // Use 0.85f (not 1.0f) for disk-loaded cache without quality metadata so a previously
            // glare-washed capture can still be upgraded on a future crisp (>= 0.93f) HUD frame.
            feat->quality = 0.85f;
            icon_cache_[id] = std::move(feat);
            ++count;
        }
    }
    return count;
}

int LoadoutRecognizer::LoadWikiIconCache(FastScreenCapturer& capturer, const std::filesystem::path& wiki_icons_dir) {
    std::error_code ec;
    if (!std::filesystem::exists(wiki_icons_dir, ec) || ec) return 0;

    int count = 0;
    for (std::filesystem::directory_iterator dir_it(wiki_icons_dir, ec), end;
         !ec && dir_it != end;
         dir_it.increment(ec)) {
        const auto& entry = *dir_it;
        std::error_code f_ec;
        if (!entry.is_regular_file(f_ec) || f_ec || entry.path().extension() != L".png") continue;
        const std::string id = WideToUtf8(entry.path().stem().wstring());
        if (id.empty()) continue;
        BgraImage img;
        std::string err;
        if (capturer.LoadPng(entry.path(), img, err) && !img.Empty()) {
            auto feat = std::make_shared<IconFeature>();
            feat->feat = BuildFeature(img);
            feat->img = std::move(img);
            feat->quality = 1.0f;
            wiki_icon_cache_[id] = std::move(feat);
            ++count;
        }
    }
    return count;
}

float LoadoutRecognizer::CompareIconsCurtainShift(const BgraImage& candidate, const BgraImage& reference) {
    if (candidate.Empty() || reference.Empty()) return -1.0f;
    std::array<float, 16 * 16> fref{};
    if (!HudStratagemRecognizer::BuildCurtainIconFeature16(
            reference, 0.0f, 0.0f,
            static_cast<float>(reference.width), static_cast<float>(reference.height),
            fref)) {
        return -1.0f;
    }
    const float fw = static_cast<float>(candidate.width);
    const float fh = static_cast<float>(candidate.height);
    const float sw = fw * 0.96f;
    const float sh = fh * 0.96f;
    const float shifts[3] = {-0.05f, 0.0f, 0.05f};
    float best = -1.0f;
    std::array<float, 16 * 16> fc{};
    for (float dy : shifts) {
        for (float dx : shifts) {
            if (HudStratagemRecognizer::BuildCurtainIconFeature16(
                    candidate, dx * fw, dy * fh, sw, sh, fc)) {
                float d = 0.0f;
                for (size_t i = 0; i < fc.size(); ++i) d += fc[i] * fref[i];
                if (d > best) best = d;
            }
        }
    }
    return best;
}

bool LoadoutRecognizer::IsInGameIconConsistentWithWiki(const std::string& stratagem_id,
                                                       const BgraImage& icon,
                                                       float min_sim) const {
    if (icon.Empty()) return false;
    const auto wit = wiki_icon_cache_.find(stratagem_id);
    if (wit == wiki_icon_cache_.end() || !wit->second || wit->second->img.Empty()) {
        return true;
    }
    const float self_sim = CompareIconsCurtainShift(icon, wit->second->img);
    if (self_sim < min_sim) {
        return false;
    }
    // Cross-Wiki dominance check: when self similarity is below a high-confidence floor, ensure no OTHER
    // stratagem's authoritative Wiki icon matches noticeably better (+0.10). This catches same-color
    // mislabeled captures (e.g. a green turret cached under another green stratagem ID) that still clear
    // the 0.45 absolute floor on shared background/foreground color alone.
    if (self_sim < 0.72f) {
        constexpr float kCrossWikiBeatMargin = 0.10f;
        for (const auto& [other_id, other_feat] : wiki_icon_cache_) {
            if (other_id == stratagem_id || !other_feat || other_feat->img.Empty()) continue;
            if (CompareIconsCurtainShift(icon, other_feat->img) > self_sim + kCrossWikiBeatMargin) {
                return false;
            }
        }
    }
    return true;
}

int LoadoutRecognizer::PurgeMismatchedInGameIcons(const std::filesystem::path& icon_cache_dir, float min_sim) {
    int purged = 0;
    for (auto it = icon_cache_.begin(); it != icon_cache_.end(); ) {
        if (it->second && !it->second->img.Empty() && !IsInGameIconConsistentWithWiki(it->first, it->second->img, min_sim)) {
            if (!icon_cache_dir.empty()) {
                std::error_code ec;
                std::filesystem::remove(icon_cache_dir / Utf8ToWide(it->first + ".png"), ec);
            }
            it = icon_cache_.erase(it);
            ++purged;
            continue;
        }
        ++it;
    }
    return purged;
}

bool LoadoutRecognizer::RegisterInGameIcon(const std::string& stratagem_id,
                                           const BgraImage& icon,
                                           float quality_score) {
    if (stratagem_id.empty() || icon.Empty()) return false;
    // Refuse to cache any in-game icon that clearly contradicts the authoritative Wiki icon for this ID.
    if (!IsInGameIconConsistentWithWiki(stratagem_id, icon, 0.45f)) {
        return false;
    }
    const float q = std::isfinite(quality_score) ? std::clamp(quality_score, 0.0f, 1.0f) : 0.0f;

    auto it = icon_cache_.find(stratagem_id);
    if (it != icon_cache_.end() && it->second) {
        // Quality gate: only upgrade an existing cached icon if the new capture is noticeably cleaner (>= +0.08).
        if (q < it->second->quality + 0.08f) return false;
    }

    auto feat = std::make_shared<IconFeature>();
    feat->img = icon;
    feat->feat = BuildFeature(icon);
    feat->quality = q;
    icon_cache_[stratagem_id] = std::move(feat);
    return true;
}

void LoadoutRecognizer::RegisterWikiIcon(const std::string& stratagem_id, BgraImage icon) {
    if (stratagem_id.empty() || icon.Empty()) return;
    auto feat = std::make_shared<IconFeature>();
    feat->feat = BuildFeature(icon);
    feat->img = std::move(icon);
    feat->quality = 1.0f;
    wiki_icon_cache_[stratagem_id] = std::move(feat);
}

bool LoadoutRecognizer::CacheIcon(FastScreenCapturer& capturer, const std::filesystem::path& icon_cache_dir,
                                  const std::string& stratagem_id, const BgraImage& icon,
                                  float quality_score) {
    if (!RegisterInGameIcon(stratagem_id, icon, quality_score)) return false;
    std::string err;
    capturer.SavePng(icon, icon_cache_dir / Utf8ToWide(stratagem_id + ".png"), err);
    return true;
}

int LoadoutRecognizer::ClearIconCache(const std::filesystem::path& icon_cache_dir) {
    icon_cache_.clear();
    int removed = 0;
    std::error_code ec;
    if (!std::filesystem::exists(icon_cache_dir, ec) || ec) return 0;
    for (std::filesystem::directory_iterator dir_it(icon_cache_dir, ec), end;
         !ec && dir_it != end;
         dir_it.increment(ec)) {
        const auto& entry = *dir_it;
        std::error_code f_ec;
        if (entry.is_regular_file(f_ec) && !f_ec && entry.path().extension() == L".png") {
            std::error_code rm_ec;
            if (std::filesystem::remove(entry.path(), rm_ec) && !rm_ec) {
                ++removed;
            }
        }
    }
    return removed;
}

const BgraImage* LoadoutRecognizer::GetCachedIcon(const std::string& stratagem_id) const {
    auto wit = wiki_icon_cache_.find(stratagem_id);
    if (wit != wiki_icon_cache_.end() && wit->second) return &wit->second->img;
    auto it = icon_cache_.find(stratagem_id);
    if (it != icon_cache_.end() && it->second) return &it->second->img;
    return nullptr;
}

float LoadoutRecognizer::DotFeatures(const std::array<float, 32 * 32 * 3>& a,
                                     const std::array<float, 32 * 32 * 3>& b) {
    return DotFeature(a, b);
}

int LoadoutRecognizer::GetIconFeatures(const std::string& stratagem_id,
                                       std::array<std::array<float, 32 * 32 * 3>, 2>& out_feats) const {
    int n = 0;
    if (auto it = icon_cache_.find(stratagem_id); it != icon_cache_.end() && it->second) {
        out_feats[static_cast<size_t>(n++)] = it->second->feat;
    }
    if (auto wit = wiki_icon_cache_.find(stratagem_id); wit != wiki_icon_cache_.end() && wit->second) {
        out_feats[static_cast<size_t>(n++)] = wit->second->feat;
    }
    return n;
}

int LoadoutRecognizer::GetIconImages(const std::string& stratagem_id,
                                     std::array<const BgraImage*, 2>& out_imgs) const {
    out_imgs = {nullptr, nullptr};
    int n = 0;
    if (auto it = icon_cache_.find(stratagem_id); it != icon_cache_.end() && it->second && !it->second->img.Empty()) {
        out_imgs[static_cast<size_t>(n++)] = &it->second->img;
    }
    if (auto wit = wiki_icon_cache_.find(stratagem_id); wit != wiki_icon_cache_.end() && wit->second && !wit->second->img.Empty()) {
        out_imgs[static_cast<size_t>(n++)] = &wit->second->img;
    }
    return n;
}

std::string LoadoutRecognizer::FindBestMatchFromFeature(const std::array<float, 32 * 32 * 3>& feat,
                                                        const StratagemDatabase& db,
                                                        bool exclude_mission,
                                                        float& out_best_score,
                                                        std::string_view specific_id,
                                                        float* out_specific_score) const {
    out_best_score = -1.0f;
    if (out_specific_score) *out_specific_score = -1.0f;

    float best_sc = -1.0f;
    std::string best_id;
    float spec_sc = -1.0f;

    auto eval_map = [&](const std::unordered_map<std::string, std::shared_ptr<const IconFeature>>& cache) {
        for (const auto& [id, f] : cache) {
            if (!f) continue;
            if (exclude_mission) {
                const StratagemEntry* entry = db.FindById(id);
                if (entry && entry->color == StratagemColor::Yellow) continue;
            }
            const float sc = DotFeature(feat, f->feat);
            if (!specific_id.empty() && id == specific_id && sc > spec_sc) {
                spec_sc = sc;
            }
            if (sc > best_sc) {
                best_sc = sc;
                best_id = id;
            }
        }
    };
    eval_map(icon_cache_);
    eval_map(wiki_icon_cache_);

    out_best_score = best_sc;
    if (out_specific_score) *out_specific_score = spec_sc;
    return best_id;
}

std::string LoadoutRecognizer::FindBestMatch(const BgraImage& patch,
                                             const StratagemDatabase& db,
                                             bool exclude_mission,
                                             float& out_score) const {
    out_score = -1.0f;
    if (patch.Empty()) return {};

    std::array<float, 32 * 32 * 3> pf{};
    if (!BuildFeatureFromRoi(patch, 0, 0, patch.width, patch.height, pf)) {
        return {};
    }
    return FindBestMatchFromFeature(pf, db, exclude_mission, out_score);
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
    const bool anchor_in_bounds = anchor.Valid() &&
                                  anchor.x >= 0 && anchor.y >= 0 &&
                                  anchor.x + anchor.w <= full_frame.width &&
                                  anchor.y + anchor.h <= full_frame.height;
    const bool need_calibration = !anchor_in_bounds ||
                                  !anchor.MatchesResolution(full_frame.width, full_frame.height);

    // If not yet calibrated or display resolution changed, run fast coarse-to-fine multi-scale localization
    // of the Reinforce icon in the lower-left quadrant (in-game cache first, falling back to Wiki cache).
    if (need_calibration) {
        const IconFeature* ref_feat = nullptr;
        if (auto it = icon_cache_.find("reinforce"); it != icon_cache_.end() && it->second) {
            ref_feat = it->second.get();
        } else if (auto wit = wiki_icon_cache_.find("reinforce"); wit != wiki_icon_cache_.end() && wit->second) {
            ref_feat = wit->second.get();
        }
        if (!ref_feat) {
            res.message = en
                ? "Reinforce anchor icon is not cached yet and loadout region is uncalibrated. Open the stratagem HUD once in-mission (or sync Wiki icons) to cache icons, or pick your 4 loadout slots manually in Settings."
                : "尚未缓存增援(reinforce)基准图标且未标定选装区域。请先在战局按 Ctrl 识别一次（或同步 Wiki 图标），或手动在设置页挑选 4 个携带战备。";
            return res;
        }

        const int half_w = full_frame.width / 2;
        const int half_h = full_frame.height / 2;
        const int min_sz = std::max(24, full_frame.width / 80);
        const int max_sz = std::max(min_sz + 8, full_frame.width / 32);
        const int sz_step = std::max(4, (max_sz - min_sz) / 8);

        struct CoarsePeak {
            float score = -1.0f;
            int x = 0;
            int y = 0;
            int sz = 0;
            int step = 8;
        };
        constexpr size_t kMaxPeaks = 8;
        std::vector<CoarsePeak> peaks;
        peaks.reserve(kMaxPeaks + 1);

        std::array<float, 32 * 32 * 3> pf{};
        float best_sc = -1.0f;
        RectI best_rc{};

        // Stage 1: Coarse multi-scale sweep with zero-allocation feature extraction & flat-region precheck.
        for (int sz = min_sz; sz <= max_sz; sz += sz_step) {
            const int coarse_step = std::max(8, sz / 6);
            const int x_limit = half_w - sz;
            // The 4 carried loadout slots sit below Reinforce (~3.0 * sz total height), so trim impossible bottom edge.
            const int y_limit = std::min(full_frame.height - sz,
                                         std::max(half_h + 1, full_frame.height - static_cast<int>(sz * 2.5f)));
            for (int y = half_h; y < y_limit; y += coarse_step) {
                for (int x = 0; x < x_limit; x += coarse_step) {
                    if (!HasCoarsePatchContrast(full_frame, x, y, sz)) continue;
                    if (!BuildFeatureFromRoi(full_frame, x, y, sz, sz, pf)) continue;
                    const float sc = DotFeature(pf, ref_feat->feat);
                    if (sc > best_sc) {
                        best_sc = sc;
                        best_rc = {x, y, sz, sz, full_frame.width, full_frame.height};
                    }
                    if (sc <= 0.30f) continue;

                    // Non-maximum suppression into top-K spatially distinct peaks.
                    bool merged = false;
                    for (auto& p : peaks) {
                        if (std::abs(p.x - x) <= static_cast<int>(sz * 0.6f) &&
                            std::abs(p.y - y) <= static_cast<int>(sz * 0.6f) &&
                            std::abs(p.sz - sz) <= sz_step) {
                            if (sc > p.score) {
                                p = {sc, x, y, sz, coarse_step};
                            }
                            merged = true;
                            break;
                        }
                    }
                    if (!merged) {
                        peaks.push_back({sc, x, y, sz, coarse_step});
                        if (peaks.size() > kMaxPeaks) {
                            auto min_it = std::min_element(peaks.begin(), peaks.end(),
                                                           [](const CoarsePeak& a, const CoarsePeak& b) {
                                                               return a.score < b.score;
                                                           });
                            peaks.erase(min_it);
                        }
                    }
                }
            }
        }

        // Stage 2: Fine refinement (step 2) around the top coarse peaks.
        std::sort(peaks.begin(), peaks.end(), [](const CoarsePeak& a, const CoarsePeak& b) {
            return a.score > b.score;
        });
        for (const auto& p : peaks) {
            const int sz_lo = std::max(min_sz, p.sz - sz_step / 2);
            const int sz_hi = std::min(max_sz, p.sz + sz_step / 2);
            for (int sz = sz_lo; sz <= sz_hi; sz += 2) {
                const int x_lo = std::max(0, p.x - p.step);
                const int x_hi = std::min(half_w - sz - 1, p.x + p.step);
                const int y_lo = std::max(half_h, p.y - p.step);
                const int y_hi = std::min(full_frame.height - sz - 1, p.y + p.step);
                for (int y = y_lo; y <= y_hi; y += 2) {
                    for (int x = x_lo; x <= x_hi; x += 2) {
                        if (!BuildFeatureFromRoi(full_frame, x, y, sz, sz, pf)) continue;
                        const float sc = DotFeature(pf, ref_feat->feat);
                        if (sc > best_sc) {
                            best_sc = sc;
                            best_rc = {x, y, sz, sz, full_frame.width, full_frame.height};
                        }
                    }
                }
            }
        }

        // Stage 3: 1px local polish around the best refined candidate.
        if (best_rc.Valid()) {
            const RectI seed = best_rc;
            for (int dsz = -1; dsz <= 1; ++dsz) {
                const int sz = std::clamp(seed.w + dsz, min_sz, max_sz);
                for (int dy = -1; dy <= 1; ++dy) {
                    const int y = seed.y + dy;
                    if (y < half_h || y + sz >= full_frame.height) continue;
                    for (int dx = -1; dx <= 1; ++dx) {
                        const int x = seed.x + dx;
                        if (x < 0 || x + sz >= half_w) continue;
                        if (!BuildFeatureFromRoi(full_frame, x, y, sz, sz, pf)) continue;
                        const float sc = DotFeature(pf, ref_feat->feat);
                        if (sc > best_sc) {
                            best_sc = sc;
                            best_rc = {x, y, sz, sz, full_frame.width, full_frame.height};
                        }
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
    } else if (anchor.ref_w <= 0 || anchor.ref_h <= 0) {
        anchor.ref_w = full_frame.width;
        anchor.ref_h = full_frame.height;
    }

    res.anchor_rect = anchor;

    // Readiness check: count combined distinct non-yellow stratagem icons across both in-game & Wiki caches.
    int combined_non_yellow = 0;
    auto is_loadout_eligible = [&](const std::string& id) {
        const StratagemEntry* entry = db.FindById(id);
        return !(entry && entry->color == StratagemColor::Yellow);
    };
    for (const auto& [id, feat] : icon_cache_) {
        (void)feat;
        if (is_loadout_eligible(id)) ++combined_non_yellow;
    }
    for (const auto& [id, feat] : wiki_icon_cache_) {
        (void)feat;
        if (icon_cache_.find(id) == icon_cache_.end() && is_loadout_eligible(id)) {
            ++combined_non_yellow;
        }
    }
    if (combined_non_yellow < 4) {
        res.message = en
            ? ("Not enough cached icons (" + std::to_string(combined_non_yellow) +
               "). Sync Wiki icons or use the live wheel in-mission to cache icons, or select your 4 loadout slots manually in Settings.")
            : ("本地可用图标不足 (" + std::to_string(combined_non_yellow) +
               " 个)。请同步 Wiki 图标或进入战局使用动态轮盘自动缓存高清游戏原图，也可在设置页手动选择 4 个携带战备。");
        return res;
    }

    // Compute 4 carried stratagem slot rects below the Reinforce anchor.
    const int refer_sz = anchor.w;
    const int icon_sz = static_cast<int>(std::ceil(refer_sz * 1.6f));
    const int gap = static_cast<int>(std::lround(refer_sz * 0.3f));
    const int y0 = anchor.y + static_cast<int>(std::lround(refer_sz * 1.4f));

    struct SlotCandidate {
        float score = -1.0f;
        int slot_idx = 0;
        std::string id;
    };
    std::vector<SlotCandidate> candidates;
    std::array<float, 32 * 32 * 3> sf{};

    for (int s = 0; s < 4; ++s) {
        const int sx = anchor.x + s * (icon_sz + gap);
        if (sx < 0 || y0 < 0 || sx + icon_sz > full_frame.width || y0 + icon_sz > full_frame.height) {
            continue;
        }
        if (!BuildFeatureFromRoi(full_frame, sx, y0, icon_sz, icon_sz, sf)) {
            continue;
        }

        // Search in-game icon_cache_ first and also evaluate wiki_icon_cache_, keeping the best score per ID.
        std::unordered_map<std::string, float> slot_scores;
        slot_scores.reserve(icon_cache_.size() + wiki_icon_cache_.size());

        auto score_cache = [&](const std::unordered_map<std::string, std::shared_ptr<const IconFeature>>& cache) {
            for (const auto& [id, feat] : cache) {
                if (!feat || !is_loadout_eligible(id)) continue;
                const float sc = DotFeature(sf, feat->feat);
                auto it = slot_scores.find(id);
                if (it == slot_scores.end() || sc > it->second) {
                    slot_scores[id] = sc;
                }
            }
        };
        score_cache(icon_cache_);
        score_cache(wiki_icon_cache_);

        for (const auto& [id, sc] : slot_scores) {
            if (sc >= 0.55f) {
                candidates.push_back({sc, s, id});
            }
        }
    }

    // Greedy distinct assignment from highest score down so each of the 4 slots receives a unique stratagem ID.
    std::sort(candidates.begin(), candidates.end(), [](const SlotCandidate& a, const SlotCandidate& b) {
        if (a.score != b.score) return a.score > b.score;
        if (a.slot_idx != b.slot_idx) return a.slot_idx < b.slot_idx;
        return a.id < b.id;
    });

    std::array<bool, 4> slot_assigned{};
    std::unordered_set<std::string> used_ids;
    int matched_count = 0;
    for (const auto& c : candidates) {
        if (slot_assigned[static_cast<size_t>(c.slot_idx)]) continue;
        if (used_ids.find(c.id) != used_ids.end()) continue;
        res.matched_ids[static_cast<size_t>(c.slot_idx)] = c.id;
        res.scores[static_cast<size_t>(c.slot_idx)] = c.score;
        slot_assigned[static_cast<size_t>(c.slot_idx)] = true;
        used_ids.insert(c.id);
        ++matched_count;
        if (matched_count == 4) break;
    }

    res.ok = (matched_count > 0);
    if (en) {
        res.message = res.ok
                          ? ("Loadout scan complete: matched " + std::to_string(matched_count) + "/4 stratagems")
                          : "No loadout slots matched cached icons. Sync Wiki icons or use the wheel in-mission to cache icons first, or pick them manually.";
    } else {
        res.message = res.ok
                          ? ("选装界面识别完成，匹配 " + std::to_string(matched_count) + "/4 个战备")
                          : "选装槽位未匹配到已知缓存图标，请先同步 Wiki 图标或在战局自动缓存图标，或手动选择";
    }
    return res;
}

}  // namespace hd2
