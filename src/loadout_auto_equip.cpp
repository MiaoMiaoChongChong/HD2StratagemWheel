#include "loadout_auto_equip.hpp"

#include "input_engine.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <unordered_set>
#include <vector>

namespace hd2 {

namespace {

constexpr float kScrollMadThreshold = 10.0f;
constexpr float kPickerMinScore = 0.72f;
constexpr float kMinEdgeScore = 0.58f;
constexpr float kEdgeDominantMinScore = 0.70f;
constexpr float kEdgeDominantMinGap = 0.12f;
constexpr float kTopSlotVerifyMad = 2.5f;
constexpr float kPickerClosedTopMad = 32.0f;
constexpr int kMaxScrollSteps = 18;
constexpr int kConsecutiveStallLimit = 2;
constexpr int kNormalWheelTicks = 7;         // ~3.9 rows per step out of ~5.4 detectable rows (~1.5 rows overlap)
constexpr int kCategorySkipWheelTicks = 8;   // ~4.5 rows when skipping an off-screen category (>=1 row safety margin)
constexpr int kReverseWheelTicks = 5;        // ~2.8 rows finer reverse sweep (>2.5 rows overlap)
constexpr int kWheelTickSpacingMs = 18;      // Fast discrete ticks without burst-coalescing
constexpr int kFastScrollExtraSettleMs = 70; // Let Stingray smooth-scroll easing finish before capture/click
constexpr size_t kMaxAutoEquipDebugFiles = 24u;

// Normalized 16:9 safe-frame horizontal origins of the 4 player columns (P1..P4) in the Hellpod loadout screen.
constexpr float kPlayerColX0[4] = {0.022f, 0.262f, 0.502f, 0.742f};
constexpr float kPlayerColW = 0.225f;

enum class ScrollStrategy : uint8_t {
    Untested = 0,
    WheelAtGrid = 1,
    KeyboardArrows = 2,
    CategoryButtons = 3,
};

const char* ScrollStrategyToString(ScrollStrategy s) {
    switch (s) {
        case ScrollStrategy::WheelAtGrid:     return "wheel_at_grid";
        case ScrollStrategy::KeyboardArrows:  return "keyboard_arrows";
        case ScrollStrategy::CategoryButtons: return "category_buttons";
        case ScrollStrategy::Untested:
        default:                              return "untested";
    }
}

struct ScrollState {
    ScrollStrategy strategy = ScrollStrategy::Untested;
    bool has_active_hover_pt = false;
    bool hover_settled = false;   // True when cursor is already settled at active_hover_pt and frame is post-hover
    POINT active_hover_pt{0, 0};  // Frame-local (fx, fy) inside grid_roi verified to scroll the picker
};

struct ScrollStepOutcome {
    bool ok = true;                  // False if aborted, input blocked, or capture failed
    bool scrolled = false;           // True if ComputeRoiMad(pre, post, grid_roi) >= kScrollMadThreshold
    bool exhausted_untested = false; // True if Untested probed wheel + keys + category buttons and all stalled
    float mad = 0.0f;
};

struct PatchChroma {
    float red_frac = 0.0f;
    float blue_frac = 0.0f;
    float green_frac = 0.0f;
};

void ComputeUiSafeFrame(int fw, int fh, int& out_x0, int& out_w) {
    // Helldivers 2 centers its 16:9 HUD/loadout columns on ultrawide monitors while filling 100% on 16:9.
    const int ideal_16_9 = (fh * 16 + 4) / 9;
    out_w = std::max(1, std::min(fw, ideal_16_9));
    out_x0 = (fw - out_w) / 2;
}

inline bool IsYellowHighlightPixel(int r, int g, int b) {
    return r >= 170 && g >= 150 && b <= 112 && (r - b) >= 70;
}

inline bool IsCrispWhitePixel(int r, int g, int b) {
    return r >= 195 && g >= 195 && b >= 185;
}

// Classifies a pixel into HD2 stratagem icon chromatic buckets (HDR-safe):
// - Red (Offensive): coral/red/salmon glyphs, including HDR-clipped peach-red while rejecting yellow borders
// - Green (Defensive): bright lime/emerald glyphs (maxc >= 140 rejects semi-transparent dark-green player banners)
// - Blue (Supply): bright cyan/sky-blue glyphs
inline int ClassifyStratagemChromaPixel(int r, int g, int b) {
    const int maxc = std::max({r, g, b});
    const int minc = std::min({r, g, b});
    if (maxc < 95 || (maxc - minc) < 24) return 0;

    if (r >= g + 22 && r >= b + 35 && (r - g) > (g - b)) {
        return 1;  // Red (SDR + HDR clipped coral; excludes brown/tan armor & yellow borders)
    }
    if (maxc >= 140 && g >= b + 20 && g >= r - 15 && (r + g) >= 2 * b + 38) {
        return 3;  // Bright Green / Lime / Emerald (excludes dark green card banner)
    }
    if (maxc >= 110 && b >= r + 18 && b >= g - 15 && g >= r + 4) {
        return 2;  // Bright Blue / Cyan
    }
    return 0;
}

PatchChroma MeasurePatchChroma(const BgraImage& img, int x, int y, int sz) {
    PatchChroma ch{};
    if (img.Empty() || sz <= 2) return ch;
    const int x0 = std::clamp(x, 0, img.width);
    const int y0 = std::clamp(y, 0, img.height);
    const int x1 = std::clamp(x + sz, x0, img.width);
    const int y1 = std::clamp(y + sz, y0, img.height);
    if (x1 <= x0 || y1 <= y0) return ch;

    const int step = (sz > 36) ? 2 : 1;
    const uint8_t* base = img.bgra.data();
    const size_t stride = static_cast<size_t>(img.width) * 4u;
    int total = 0;
    int red = 0;
    int blue = 0;
    int green = 0;
    for (int py = y0; py < y1; py += step) {
        const uint8_t* row = base + static_cast<size_t>(py) * stride;
        for (int px = x0; px < x1; px += step) {
            const size_t o = static_cast<size_t>(px) * 4u;
            const int cls = ClassifyStratagemChromaPixel(
                static_cast<int>(row[o + 2]),
                static_cast<int>(row[o + 1]),
                static_cast<int>(row[o + 0]));
            if (cls == 1) ++red;
            else if (cls == 2) ++blue;
            else if (cls == 3) ++green;
            ++total;
        }
    }
    if (total > 0) {
        const float inv = 1.0f / static_cast<float>(total);
        ch.red_frac = static_cast<float>(red) * inv;
        ch.blue_frac = static_cast<float>(blue) * inv;
        ch.green_frac = static_cast<float>(green) * inv;
    }
    return ch;
}

bool ChromaMatchesStratagemColor(const PatchChroma& ch, StratagemColor expected_color) {
    constexpr float kMinTargetFrac = 0.055f;
    constexpr float kDominanceRatio = 1.25f;
    switch (expected_color) {
        case StratagemColor::Red:
            return ch.red_frac >= kMinTargetFrac &&
                   ch.red_frac >= std::max(ch.blue_frac, ch.green_frac) * kDominanceRatio;
        case StratagemColor::Blue:
            return ch.blue_frac >= kMinTargetFrac &&
                   ch.blue_frac >= std::max(ch.red_frac, ch.green_frac) * kDominanceRatio;
        case StratagemColor::Green:
            return ch.green_frac >= kMinTargetFrac &&
                   ch.green_frac >= std::max(ch.red_frac, ch.blue_frac) * kDominanceRatio;
        case StratagemColor::Yellow:
        default:
            return true;
    }
}

int ColorToCategoryIndex(StratagemColor c) {
    switch (c) {
        case StratagemColor::Red:   return 0;  // Offensive (top)
        case StratagemColor::Blue:  return 1;  // Supply (middle)
        case StratagemColor::Green: return 2;  // Defensive (bottom)
        case StratagemColor::Yellow:
        default:                    return -1;
    }
}

int ColorToSortRank(StratagemColor c) {
    const int idx = ColorToCategoryIndex(c);
    return (idx >= 0) ? idx : 3;
}

// 2D prefix-sum (integral image) over search_roi for O(1) exact PatchChroma lookup during Stage-1 sweep.
// Eliminates ~97M per-frame pixel classifications on 4K frames with identical chromatic gating.
struct ChromaIntegralGrid {
    int roi_x0 = 0;
    int roi_y0 = 0;
    int step = 1;
    int gw = 0;
    int gh = 0;
    int32_t total_red = 0;
    int32_t total_blue = 0;
    int32_t total_green = 0;
    std::vector<int32_t> ps_r;
    std::vector<int32_t> ps_b;
    std::vector<int32_t> ps_g;

    void Build(const BgraImage& img, int x0, int y0, int x1, int y1, int sample_step) {
        roi_x0 = x0;
        roi_y0 = y0;
        step = std::max(1, sample_step);
        const int rw = std::max(0, x1 - x0);
        const int rh = std::max(0, y1 - y0);
        gw = (rw + step - 1) / step;
        gh = (rh + step - 1) / step;
        const size_t stride_ps = static_cast<size_t>(gw + 1);
        const size_t total_cells = static_cast<size_t>(gh + 1) * stride_ps;
        ps_r.assign(total_cells, 0);
        ps_b.assign(total_cells, 0);
        ps_g.assign(total_cells, 0);
        if (gw <= 0 || gh <= 0 || img.Empty()) return;

        const uint8_t* base = img.bgra.data();
        const size_t img_stride = static_cast<size_t>(img.width) * 4u;
        for (int gy = 0; gy < gh; ++gy) {
            const int py = std::min(img.height - 1, y0 + gy * step);
            const uint8_t* row = base + static_cast<size_t>(py) * img_stride;
            int32_t row_r = 0;
            int32_t row_b = 0;
            int32_t row_g = 0;
            const size_t prev_off = static_cast<size_t>(gy) * stride_ps;
            const size_t cur_off = static_cast<size_t>(gy + 1) * stride_ps;
            for (int gx = 0; gx < gw; ++gx) {
                const int px = std::min(img.width - 1, x0 + gx * step);
                const size_t o = static_cast<size_t>(px) * 4u;
                const int cls = ClassifyStratagemChromaPixel(
                    static_cast<int>(row[o + 2]),
                    static_cast<int>(row[o + 1]),
                    static_cast<int>(row[o + 0]));
                if (cls == 1) ++row_r;
                else if (cls == 2) ++row_b;
                else if (cls == 3) ++row_g;
                const size_t col = static_cast<size_t>(gx + 1);
                ps_r[cur_off + col] = ps_r[prev_off + col] + row_r;
                ps_b[cur_off + col] = ps_b[prev_off + col] + row_b;
                ps_g[cur_off + col] = ps_g[prev_off + col] + row_g;
            }
        }
        const size_t last = static_cast<size_t>(gh) * stride_ps + static_cast<size_t>(gw);
        total_red = ps_r[last];
        total_blue = ps_b[last];
        total_green = ps_g[last];
    }

    bool HasAnyColorFor(StratagemColor c) const noexcept {
        switch (c) {
            case StratagemColor::Red:   return total_red >= 8;
            case StratagemColor::Blue:  return total_blue >= 8;
            case StratagemColor::Green: return total_green >= 8;
            case StratagemColor::Yellow:
            default:                    return true;
        }
    }

    PatchChroma Query(int x, int y, int sz) const noexcept {
        PatchChroma ch{};
        if (gw <= 0 || gh <= 0 || sz <= 2) return ch;
        const int gx0 = std::clamp((x - roi_x0) / step, 0, gw);
        const int gy0 = std::clamp((y - roi_y0) / step, 0, gh);
        const int gx1 = std::clamp((x + sz - roi_x0 + step - 1) / step, gx0, gw);
        const int gy1 = std::clamp((y + sz - roi_y0 + step - 1) / step, gy0, gh);
        const int total = (gx1 - gx0) * (gy1 - gy0);
        if (total <= 0) return ch;

        const size_t stride_ps = static_cast<size_t>(gw + 1);
        const size_t a = static_cast<size_t>(gy0) * stride_ps + static_cast<size_t>(gx0);
        const size_t b = static_cast<size_t>(gy0) * stride_ps + static_cast<size_t>(gx1);
        const size_t c = static_cast<size_t>(gy1) * stride_ps + static_cast<size_t>(gx0);
        const size_t d = static_cast<size_t>(gy1) * stride_ps + static_cast<size_t>(gx1);

        const float inv = 1.0f / static_cast<float>(total);
        ch.red_frac = static_cast<float>(ps_r[d] - ps_r[b] - ps_r[c] + ps_r[a]) * inv;
        ch.blue_frac = static_cast<float>(ps_b[d] - ps_b[b] - ps_b[c] + ps_b[a]) * inv;
        ch.green_frac = static_cast<float>(ps_g[d] - ps_g[b] - ps_g[c] + ps_g[a]) * inv;
        return ch;
    }
};

// Fast 4x4 contrast precheck to reject flat/uniform UI backgrounds during Stage-1 coarse sweep.
bool HasCoarsePatchContrast(const BgraImage& img, int x, int y, int sz) {
    const int x_start = std::max(0, x);
    const int y_start = std::max(0, y);
    const int x_end = std::min(img.width - 1, x + sz - 1);
    const int y_end = std::min(img.height - 1, y + sz - 1);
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
    return (max_v - min_v) >= 36;
}

struct SearchPeak {
    float score = -1.0f;
    int x = 0;
    int y = 0;
    int sz = 0;
    int step = 6;
};

void InsertSpatialPeak(std::vector<SearchPeak>& peaks, const SearchPeak& cand, size_t max_peaks) {
    const int cand_cx = cand.x + cand.sz / 2;
    const int cand_cy = cand.y + cand.sz / 2;
    for (auto& p : peaks) {
        const int p_cx = p.x + p.sz / 2;
        const int p_cy = p.y + p.sz / 2;
        const int merge_r = std::max(8, static_cast<int>(static_cast<float>(std::min(p.sz, cand.sz)) * 0.55f));
        if (std::abs(p_cx - cand_cx) <= merge_r && std::abs(p_cy - cand_cy) <= merge_r) {
            if (cand.score > p.score) {
                p = cand;
            }
            return;
        }
    }

    if (peaks.size() < max_peaks) {
        peaks.push_back(cand);
        return;
    }

    auto min_it = std::min_element(peaks.begin(), peaks.end(), [](const SearchPeak& a, const SearchPeak& b) {
        return a.score < b.score;
    });
    if (min_it != peaks.end() && cand.score > min_it->score) {
        *min_it = cand;
    }
}

// Builds a unit-norm 30x30x2 Sobel luminance-gradient descriptor (Gx, Gy) on the inner ~86% crop.
// Completely invariant to HDR brightness gain, dark background opacity, and player-card banner bleed-through.
bool BuildEdgeFeatureFromRoi(const BgraImage& img, int x, int y, int w, int h,
                             std::array<float, 30 * 30 * 2>& out) {
    out.fill(0.0f);
    if (img.Empty() || w <= 4 || h <= 4) return false;

    const float rx = static_cast<float>(x) + static_cast<float>(w) * (1.0f / 14.0f);
    const float ry = static_cast<float>(y) + static_cast<float>(h) * (1.0f / 14.0f);
    const float rw = std::max(1.0f, static_cast<float>(w) * (12.0f / 14.0f));
    const float rh = std::max(1.0f, static_cast<float>(h) * (12.0f / 14.0f));
    const float sx_step = rw * (1.0f / 32.0f);
    const float sy_step = rh * (1.0f / 32.0f);
    const int max_sx = img.width - 1;
    const int max_sy = img.height - 1;
    const float fmax_sx = static_cast<float>(max_sx);
    const float fmax_sy = static_cast<float>(max_sy);

    float lum[32][32]{};
    const uint8_t* base = img.bgra.data();
    const size_t stride = static_cast<size_t>(img.width) * 4u;
    for (int dy = 0; dy < 32; ++dy) {
        const float fy = std::clamp(ry + (static_cast<float>(dy) + 0.5f) * sy_step - 0.5f, 0.0f, fmax_sy);
        const int iy0 = static_cast<int>(fy);
        const int iy1 = std::min(iy0 + 1, max_sy);
        const float wy = fy - static_cast<float>(iy0);
        const float omy = 1.0f - wy;
        const uint8_t* r0 = base + static_cast<size_t>(iy0) * stride;
        const uint8_t* r1 = base + static_cast<size_t>(iy1) * stride;
        for (int dx = 0; dx < 32; ++dx) {
            const float fx = std::clamp(rx + (static_cast<float>(dx) + 0.5f) * sx_step - 0.5f, 0.0f, fmax_sx);
            const int ix0 = static_cast<int>(fx);
            const int ix1 = std::min(ix0 + 1, max_sx);
            const float wx = fx - static_cast<float>(ix0);
            const float omx = 1.0f - wx;
            auto lpx = [](const uint8_t* row, int ix) -> float {
                const size_t o = static_cast<size_t>(ix) * 4u;
                return 0.114f * static_cast<float>(row[o + 0]) +
                       0.587f * static_cast<float>(row[o + 1]) +
                       0.299f * static_cast<float>(row[o + 2]);
            };
            lum[dy][dx] = omy * (omx * lpx(r0, ix0) + wx * lpx(r0, ix1)) +
                          wy * (omx * lpx(r1, ix0) + wx * lpx(r1, ix1));
        }
    }

    double sq = 0.0;
    size_t k = 0;
    for (int dy = 1; dy <= 30; ++dy) {
        for (int dx = 1; dx <= 30; ++dx) {
            const float mask_w = (dx >= 20 && dy >= 20) ? 0.15f : 1.0f;
            const float gx = (-lum[dy - 1][dx - 1] + lum[dy - 1][dx + 1]
                              - 2.0f * lum[dy][dx - 1] + 2.0f * lum[dy][dx + 1]
                              - lum[dy + 1][dx - 1] + lum[dy + 1][dx + 1]) * mask_w;
            const float gy = (-lum[dy - 1][dx - 1] - 2.0f * lum[dy - 1][dx] - lum[dy - 1][dx + 1]
                              + lum[dy + 1][dx - 1] + 2.0f * lum[dy + 1][dx] + lum[dy + 1][dx + 1]) * mask_w;
            out[k++] = gx;
            out[k++] = gy;
            sq += static_cast<double>(gx) * static_cast<double>(gx) +
                  static_cast<double>(gy) * static_cast<double>(gy);
        }
    }

    const double denom = std::sqrt(sq);
    if (denom <= 1e-4) {
        out.fill(0.0f);
        return false;
    }
    const float inv = static_cast<float>(1.0 / denom);
    for (float& v : out) v *= inv;
    return true;
}

float DotEdgeFeatures(const std::array<float, 30 * 30 * 2>& a,
                      const std::array<float, 30 * 30 * 2>& b) {
    float s0 = 0.0f, s1 = 0.0f, s2 = 0.0f, s3 = 0.0f;
    for (size_t i = 0; i < a.size(); i += 4) {
        s0 += a[i + 0] * b[i + 0];
        s1 += a[i + 1] * b[i + 1];
        s2 += a[i + 2] * b[i + 2];
        s3 += a[i + 3] * b[i + 3];
    }
    return (s0 + s1) + (s2 + s3);
}

struct PreparedTarget {
    int orig_idx = -1;
    std::string id;
    std::array<std::array<float, 32 * 32 * 3>, 2> feats{};
    int feat_count = 0;
    std::array<std::array<float, 30 * 30 * 2>, 2> edge_feats{};
    int edge_feat_count = 0;
    StratagemColor color = StratagemColor::Yellow;
    bool exclude_mission = true;
};

float ScorePreparedTarget(const PreparedTarget& pt, const std::array<float, 32 * 32 * 3>& pf) {
    float sc = LoadoutRecognizer::DotFeatures(pf, pt.feats[0]);
    if (pt.feat_count > 1) {
        const float sc2 = LoadoutRecognizer::DotFeatures(pf, pt.feats[1]);
        if (sc2 > sc) sc = sc2;
    }
    return sc;
}

struct EdgeBankItem {
    std::string id;
    std::array<float, 30 * 30 * 2> ef{};
};

// Reusable lazy per-color Sobel edge bank shared across all scroll/inspect frames in a single Auto-Equip run
// (avoids recomputing 60-80+ template Sobel maps on every frame). When both an auto-cached in-game HUD crop
// (`imgs[0]`) and an authoritative Wiki icon (`imgs[1]`) exist for the same stratagem, validates `imgs[0]`
// against the same-color Wiki bank in alignment-tolerant Sobel edge space so a mis-cached HUD crop (e.g. a
// Flame Sentry accidentally cached under Gas Mortar Sentry's ID) can never poison #1 verification or targeting.
struct EdgeBankCache {
    std::array<bool, 4> built{};
    std::array<std::vector<EdgeBankItem>, 4> buckets{};
    std::array<std::unordered_set<std::string>, 4> rejected_hud_ids{};

    static size_t ColorBucket(StratagemColor c) noexcept {
        switch (c) {
            case StratagemColor::Red:   return 0u;
            case StratagemColor::Blue:  return 1u;
            case StratagemColor::Green: return 2u;
            case StratagemColor::Yellow:
            default:                    return 3u;
        }
    }

    void EnsureBuilt(StratagemColor col,
                     const LoadoutRecognizer& rec,
                     const StratagemDatabase& db) {
        const size_t bi = ColorBucket(col);
        if (built[bi]) return;
        built[bi] = true;

        struct WikiRef {
            std::string id;
            std::array<float, 30 * 30 * 2> ef{};
            std::array<float, 30 * 30 * 2> ef_tight{};
            bool has_tight = false;
        };
        struct DualCandidate {
            std::string id;
            const BgraImage* hud_img = nullptr;
            size_t wiki_ref_idx = 0;
        };

        std::vector<WikiRef> wiki_refs;
        std::vector<DualCandidate> dual_cands;
        wiki_refs.reserve(48u);
        dual_cands.reserve(24u);

        // Pass 1: Add authoritative Wiki templates (and single-source icons) and build tight-crop Wiki refs.
        for (const auto& entry : db.Entries()) {
            if (col != StratagemColor::Yellow && entry.color != col) continue;
            std::array<const BgraImage*, 2> imgs{};
            const int n_imgs = rec.GetIconImages(entry.id, imgs);
            if (n_imgs == 2 && imgs[0] && imgs[1]) {
                EdgeBankItem wiki_item{};
                if (BuildEdgeFeatureFromRoi(*imgs[1], 0, 0, imgs[1]->width, imgs[1]->height, wiki_item.ef)) {
                    WikiRef wr{};
                    wr.id = entry.id;
                    wr.ef = wiki_item.ef;
                    const int dw = std::max(2, std::min(imgs[1]->width, imgs[1]->height) / 22);
                    if (imgs[1]->width > 2 * dw + 8 && imgs[1]->height > 2 * dw + 8) {
                        wr.has_tight = BuildEdgeFeatureFromRoi(
                            *imgs[1], dw, dw, imgs[1]->width - 2 * dw, imgs[1]->height - 2 * dw, wr.ef_tight);
                    }
                    const size_t ref_idx = wiki_refs.size();
                    wiki_refs.push_back(std::move(wr));
                    dual_cands.push_back(DualCandidate{entry.id, imgs[0], ref_idx});

                    wiki_item.id = entry.id;
                    buckets[bi].push_back(std::move(wiki_item));
                } else {
                    EdgeBankItem hud_item{};
                    if (BuildEdgeFeatureFromRoi(*imgs[0], 0, 0, imgs[0]->width, imgs[0]->height, hud_item.ef)) {
                        hud_item.id = entry.id;
                        buckets[bi].push_back(std::move(hud_item));
                    }
                }
            } else {
                for (int ii = 0; ii < n_imgs; ++ii) {
                    if (!imgs[static_cast<size_t>(ii)]) continue;
                    EdgeBankItem item{};
                    if (BuildEdgeFeatureFromRoi(*imgs[static_cast<size_t>(ii)], 0, 0,
                                                imgs[static_cast<size_t>(ii)]->width,
                                                imgs[static_cast<size_t>(ii)]->height,
                                                item.ef)) {
                        WikiRef wr{};
                        wr.id = entry.id;
                        wr.ef = item.ef;
                        const int dw = std::max(2, std::min(imgs[static_cast<size_t>(ii)]->width,
                                                            imgs[static_cast<size_t>(ii)]->height) / 22);
                        if (imgs[static_cast<size_t>(ii)]->width > 2 * dw + 8 &&
                            imgs[static_cast<size_t>(ii)]->height > 2 * dw + 8) {
                            wr.has_tight = BuildEdgeFeatureFromRoi(
                                *imgs[static_cast<size_t>(ii)], dw, dw,
                                imgs[static_cast<size_t>(ii)]->width - 2 * dw,
                                imgs[static_cast<size_t>(ii)]->height - 2 * dw, wr.ef_tight);
                        }
                        wiki_refs.push_back(std::move(wr));
                        item.id = entry.id;
                        buckets[bi].push_back(std::move(item));
                    }
                }
            }
        }

        // Pass 2: Validate each auto-cached HUD icon against its own Wiki icon AND all other same-color Wiki icons.
        constexpr float kMinConsistentHudEdge = 0.42f;
        constexpr float kMaxOtherWikiLead = 0.05f;
        std::vector<std::array<float, 30 * 30 * 2>> hud_crops;
        hud_crops.reserve(18u);
        for (const auto& dc : dual_cands) {
            const BgraImage& himg = *dc.hud_img;
            if (himg.Empty() || himg.width <= 8 || himg.height <= 8) {
                rejected_hud_ids[bi].insert(dc.id);
                continue;
            }
            EdgeBankItem base_hud{};
            if (!BuildEdgeFeatureFromRoi(himg, 0, 0, himg.width, himg.height, base_hud.ef)) {
                rejected_hud_ids[bi].insert(dc.id);
                continue;
            }

            hud_crops.clear();
            const int w = himg.width;
            const int h = himg.height;
            const int d = std::max(2, std::min(w, h) / 22);
            const int pads[2] = {0, d};
            const int offs[3] = {-d, 0, d};
            for (int pad : pads) {
                for (int dy : offs) {
                    for (int dx : offs) {
                        if (pad == 0 && dx == 0 && dy == 0) {
                            hud_crops.push_back(base_hud.ef);
                            continue;
                        }
                        const int x = std::clamp(dx + pad, 0, w - 8);
                        const int y = std::clamp(dy + pad, 0, h - 8);
                        const int rw = std::min(w - x, std::max(8, w - 2 * pad));
                        const int rh = std::min(h - y, std::max(8, h - 2 * pad));
                        std::array<float, 30 * 30 * 2> ce{};
                        if (BuildEdgeFeatureFromRoi(himg, x, y, rw, rh, ce)) {
                            hud_crops.push_back(ce);
                        }
                    }
                }
            }

            auto score_against = [&](const WikiRef& wr) -> float {
                float best = -1.0f;
                for (size_t ci = 0; ci < hud_crops.size(); ++ci) {
                    const float s = DotEdgeFeatures(hud_crops[ci], wr.ef);
                    if (s > best) best = s;
                    // First 9 crops are pad == 0; match against tight-cropped Wiki ref too for HUDs cropped tighter than SVG.
                    if (wr.has_tight && ci < 9u) {
                        const float st = DotEdgeFeatures(hud_crops[ci], wr.ef_tight);
                        if (st > best) best = st;
                    }
                }
                return best;
            };

            const float self_sc = score_against(wiki_refs[dc.wiki_ref_idx]);
            bool consistent = (self_sc >= kMinConsistentHudEdge);
            if (consistent) {
                float best_other = -1.0f;
                for (size_t wi = 0; wi < wiki_refs.size(); ++wi) {
                    if (wi == dc.wiki_ref_idx || wiki_refs[wi].id == dc.id) continue;
                    const float os = score_against(wiki_refs[wi]);
                    if (os > best_other) best_other = os;
                }
                if (best_other > self_sc + kMaxOtherWikiLead) {
                    consistent = false;
                }
            }

            if (consistent) {
                base_hud.id = dc.id;
                buckets[bi].push_back(std::move(base_hud));
            } else {
                rejected_hud_ids[bi].insert(dc.id);
            }
        }
    }

    const std::vector<EdgeBankItem>& Get(StratagemColor col,
                                         const LoadoutRecognizer& rec,
                                         const StratagemDatabase& db) {
        EnsureBuilt(col, rec, db);
        return buckets[ColorBucket(col)];
    }

    bool IsHudIconRejected(const std::string& id,
                           StratagemColor col,
                           const LoadoutRecognizer& rec,
                           const StratagemDatabase& db) {
        EnsureBuilt(col, rec, db);
        return rejected_hud_ids[ColorBucket(col)].count(id) > 0;
    }
};

// Single-pass multi-target locator core shared by LocateAnyTargetInFrame, LocateIconInFrame, and Run().
int LocateAnyTargetInFrameImpl(const BgraImage& frame,
                               const std::vector<std::string>& target_ids,
                               const LoadoutRecognizer& rec,
                               const StratagemDatabase& db,
                               const RectI& search_roi,
                               const RectI& exclude_rect,
                               int hint_icon_size,
                               IconMatchLocation& out_loc,
                               float min_score,
                               std::vector<float>* out_best_scores,
                               EdgeBankCache* shared_edge_bank = nullptr) {
    out_loc = IconMatchLocation{};
    if (out_best_scores) {
        out_best_scores->assign(target_ids.size(), -1.0f);
    }
    if (frame.Empty() || target_ids.empty()) return -1;

    // Resolve and clamp search_roi to frame bounds (defaulting to full frame if empty/invalid).
    int roi_x0 = 0;
    int roi_y0 = 0;
    int roi_x1 = frame.width;
    int roi_y1 = frame.height;
    if (search_roi.Valid()) {
        roi_x0 = std::clamp(search_roi.x, 0, frame.width);
        roi_y0 = std::clamp(search_roi.y, 0, frame.height);
        roi_x1 = std::clamp(search_roi.x + search_roi.w, roi_x0, frame.width);
        roi_y1 = std::clamp(search_roi.y + search_roi.h, roi_y0, frame.height);
    }
    const int roi_w = roi_x1 - roi_x0;
    const int roi_h = roi_y1 - roi_y0;
    const int roi_max_sz = std::min(roi_w, roi_h);
    if (roi_max_sz < 16) return -1;

    // Determine multi-scale icon size search band.
    // Real HD2 Hellpod picker inner icon glyphs are ~4.3%..5.6% of frame height (HUD crops ~4.5%, Wiki SVGs ~5.0%).
    // Use +-12% around hint_icon_size so tight HUD crops and slightly wider Wiki borders both remain reachable
    // while keeping 4 coarse scales for Stage-1 speed.
    int min_sz = 0;
    int max_sz = 0;
    int sz_step = 4;
    if (hint_icon_size > 0) {
        min_sz = std::max(20, (hint_icon_size * 88) / 100);
        max_sz = std::min(std::max(min_sz, frame.height / 4), (hint_icon_size * 112) / 100);
        if (max_sz > roi_max_sz) max_sz = roi_max_sz;
        if (min_sz > max_sz) min_sz = std::max(16, max_sz);
        sz_step = std::max(3, (max_sz - min_sz) / 3);
    } else {
        min_sz = std::max(20, static_cast<int>(static_cast<float>(frame.height) * 0.036f));
        max_sz = std::max(min_sz + 8, static_cast<int>(static_cast<float>(frame.height) * 0.066f));
        if (max_sz > roi_max_sz) max_sz = roi_max_sz;
        if (min_sz > max_sz) min_sz = std::max(16, max_sz);
        sz_step = std::max(3, (max_sz - min_sz) / 6);
    }

    // Build O(1) 2D chromatic prefix-sum table once over search_roi; skip Stage 1 & bank build immediately if none
    // of the remaining targets' color buckets exist in this viewport (e.g. searching for Blue/Green on pure Red).
    ChromaIntegralGrid chroma_grid;
    chroma_grid.Build(frame, roi_x0, roi_y0, roi_x1, roi_y1, (min_sz > 36) ? 2 : 1);

    EdgeBankCache local_edge_bank;
    EdgeBankCache& active_edge_bank = shared_edge_bank ? *shared_edge_bank : local_edge_bank;

    std::vector<PreparedTarget> prepared;
    prepared.reserve(target_ids.size());
    for (size_t i = 0; i < target_ids.size(); ++i) {
        if (target_ids[i].empty()) continue;
        const StratagemEntry* entry = db.FindById(target_ids[i]);
        const StratagemColor color = entry ? entry->color : StratagemColor::Yellow;
        if (!chroma_grid.HasAnyColorFor(color)) continue;

        PreparedTarget pt{};
        pt.orig_idx = static_cast<int>(i);
        pt.id = target_ids[i];
        pt.color = color;
        pt.exclude_mission = !(entry && entry->color == StratagemColor::Yellow);
        pt.feat_count = rec.GetIconFeatures(pt.id, pt.feats);
        if (pt.feat_count <= 0) continue;

        std::array<const BgraImage*, 2> imgs{};
        const int n_imgs = rec.GetIconImages(pt.id, imgs);
        // When both an auto-cached HUD crop (index 0) and authoritative Wiki icon (index 1) exist,
        // drop index 0 if EdgeBankCache validation detected a mis-cached HUD icon.
        const bool skip_hud_idx0 =
            (n_imgs == 2 && pt.feat_count == 2 && imgs[0] && imgs[1] &&
             active_edge_bank.IsHudIconRejected(pt.id, pt.color, rec, db));
        if (skip_hud_idx0) {
            pt.feats[0] = pt.feats[1];
            pt.feat_count = 1;
        }
        for (int ii = skip_hud_idx0 ? 1 : 0; ii < n_imgs; ++ii) {
            if (imgs[static_cast<size_t>(ii)] &&
                BuildEdgeFeatureFromRoi(*imgs[static_cast<size_t>(ii)], 0, 0,
                                        imgs[static_cast<size_t>(ii)]->width,
                                        imgs[static_cast<size_t>(ii)]->height,
                                        pt.edge_feats[static_cast<size_t>(pt.edge_feat_count)])) {
                ++pt.edge_feat_count;
            }
        }
        prepared.push_back(std::move(pt));
    }
    if (prepared.empty()) return -1;

    auto is_excluded = [&](int x, int y, int sz) -> bool {
        if (!exclude_rect.Valid()) return false;
        const int cx = x + sz / 2;
        const int cy = y + sz / 2;
        return cx >= exclude_rect.x && cx < exclude_rect.x + exclude_rect.w &&
               cy >= exclude_rect.y && cy < exclude_rect.y + exclude_rect.h;
    };

    std::vector<int> coarse_sizes;
    for (int sz = min_sz; sz <= max_sz; sz += sz_step) {
        coarse_sizes.push_back(sz);
    }
    if (coarse_sizes.empty() || (max_sz - coarse_sizes.back()) > (sz_step / 2)) {
        coarse_sizes.push_back(max_sz);
    }

    // Retain up to 24 spatial peaks so every cell of a 4x6 visible picker grid is preserved without eviction.
    constexpr size_t kMaxCoarsePeaks = 24u;
    const size_t num_targets = prepared.size();
    std::vector<std::vector<SearchPeak>> per_target_coarse(num_targets);
    for (auto& v : per_target_coarse) {
        v.reserve(kMaxCoarsePeaks);
    }
    std::vector<float> best_raw_scores(num_targets, -1.0f);
    std::array<float, 32 * 32 * 3> pf{};

    // Stage 1: Single-pass color-gated dense coarse sliding-window sweep.
    // Uses sz/12 step (~8px on 4K -> <=4px worst-case offset) so high-frequency icons (e.g. Eagle Strafing Run)
    // never suffer phase-aliasing collapse during coarse scan.
    for (int sz : coarse_sizes) {
        const int coarse_step = (hint_icon_size > 0) ? std::max(3, sz / 12) : std::max(3, sz / 10);
        const int x_end = roi_x1 - sz;
        const int y_end = roi_y1 - sz;
        if (x_end < roi_x0 || y_end < roi_y0) continue;

        for (int y = roi_y0; y <= y_end; y += coarse_step) {
            for (int x = roi_x0; x <= x_end; x += coarse_step) {
                if (is_excluded(x, y, sz)) continue;
                if (!HasCoarsePatchContrast(frame, x, y, sz)) continue;

                const PatchChroma ch = chroma_grid.Query(x, y, sz);
                bool any_color_ok = false;
                for (size_t ti = 0; ti < num_targets; ++ti) {
                    if (ChromaMatchesStratagemColor(ch, prepared[ti].color)) {
                        any_color_ok = true;
                        break;
                    }
                }
                if (!any_color_ok) continue;

                if (!LoadoutRecognizer::BuildFeatureFromRoi(frame, x, y, sz, sz, pf)) continue;

                for (size_t ti = 0; ti < num_targets; ++ti) {
                    if (!ChromaMatchesStratagemColor(ch, prepared[ti].color)) continue;
                    const float sc = ScorePreparedTarget(prepared[ti], pf);
                    if (sc > best_raw_scores[ti]) best_raw_scores[ti] = sc;
                    if (sc < 0.30f) continue;
                    InsertSpatialPeak(per_target_coarse[ti], SearchPeak{sc, x, y, sz, coarse_step}, kMaxCoarsePeaks);
                }
            }
        }
    }

    const float edge_verify_rgb_floor = std::min(min_score, 0.50f);
    int best_orig_idx = -1;
    int best_cat_rank = 99;
    float best_combined = -1.0f;
    IconMatchLocation best_loc{};

    // Stage 2 + Stage 3 + Chroma + Sobel Edge #1 & RGB #1 Identity Verification per target.
    for (size_t ti = 0; ti < num_targets; ++ti) {
        auto& cpeaks = per_target_coarse[ti];
        if (cpeaks.empty()) continue;

        std::sort(cpeaks.begin(), cpeaks.end(), [](const SearchPeak& a, const SearchPeak& b) {
            return a.score > b.score;
        });

        const size_t refine_limit = (num_targets <= 4u) ? cpeaks.size() : std::min<size_t>(12u, cpeaks.size());
        std::vector<SearchPeak> refined_peaks;
        refined_peaks.reserve(refine_limit);

        const int sz_span = max_sz - min_sz;
        const int sz_sweep_step = (sz_span > 40) ? 4 : 2;
        for (size_t ci = 0; ci < refine_limit; ++ci) {
            const SearchPeak& p = cpeaks[ci];
            SearchPeak best = p;

            // Step 2a: Refine (x, y) at p.sz over +-p.step (step 2) to lock onto the true icon center.
            {
                const int sz = p.sz;
                const int x_lo = std::max(roi_x0, p.x - p.step);
                const int x_hi = std::min(roi_x1 - sz, p.x + p.step);
                const int y_lo = std::max(roi_y0, p.y - p.step);
                const int y_hi = std::min(roi_y1 - sz, p.y + p.step);
                for (int y = y_lo; y <= y_hi; y += 2) {
                    for (int x = x_lo; x <= x_hi; x += 2) {
                        if (is_excluded(x, y, sz)) continue;
                        if (!LoadoutRecognizer::BuildFeatureFromRoi(frame, x, y, sz, sz, pf)) continue;
                        const float sc = ScorePreparedTarget(prepared[ti], pf);
                        if (sc > best.score) {
                            best = SearchPeak{sc, x, y, sz, 2};
                        }
                    }
                }
            }

            // Step 2b: Sweep ALL scales across [min_sz, max_sz] anchored to the refined center (cx, cy) with
            // +-2px micro-offsets. Prevents Stage-1 coarse phase aliasing from trapping Stage 2 at a wrong scale!
            const int anchor_cx = best.x + best.sz / 2;
            const int anchor_cy = best.y + best.sz / 2;
            auto eval_scale_at_center = [&](int sz, int cx, int cy) {
                const int bx = cx - sz / 2;
                const int by = cy - sz / 2;
                for (int dy = -2; dy <= 2; dy += 2) {
                    const int y = by + dy;
                    if (y < roi_y0 || y + sz > roi_y1) continue;
                    for (int dx = -2; dx <= 2; dx += 2) {
                        const int x = bx + dx;
                        if (x < roi_x0 || x + sz > roi_x1) continue;
                        if (is_excluded(x, y, sz)) continue;
                        if (!LoadoutRecognizer::BuildFeatureFromRoi(frame, x, y, sz, sz, pf)) continue;
                        const float sc = ScorePreparedTarget(prepared[ti], pf);
                        if (sc > best.score) {
                            best = SearchPeak{sc, x, y, sz, 2};
                        }
                    }
                }
            };
            int last_tested_sz = -1;
            for (int sz = min_sz; sz <= max_sz; sz += sz_sweep_step) {
                eval_scale_at_center(sz, anchor_cx, anchor_cy);
                last_tested_sz = sz;
            }
            if (last_tested_sz != max_sz) {
                eval_scale_at_center(max_sz, anchor_cx, anchor_cy);
            }
            if (sz_sweep_step > 2) {
                const int refined_cx = best.x + best.sz / 2;
                const int refined_cy = best.y + best.sz / 2;
                const int local_lo = std::max(min_sz, best.sz - sz_sweep_step);
                const int local_hi = std::min(max_sz, best.sz + sz_sweep_step);
                for (int sz = local_lo; sz <= local_hi; sz += 2) {
                    eval_scale_at_center(sz, refined_cx, refined_cy);
                }
            }

            // Step 2c: Local +-4px (step 2) position polish at the winning scale to absorb residual center shift.
            {
                const int sz = best.sz;
                const int x_lo = std::max(roi_x0, best.x - 4);
                const int x_hi = std::min(roi_x1 - sz, best.x + 4);
                const int y_lo = std::max(roi_y0, best.y - 4);
                const int y_hi = std::min(roi_y1 - sz, best.y + 4);
                for (int y = y_lo; y <= y_hi; y += 2) {
                    for (int x = x_lo; x <= x_hi; x += 2) {
                        if (is_excluded(x, y, sz)) continue;
                        if (!LoadoutRecognizer::BuildFeatureFromRoi(frame, x, y, sz, sz, pf)) continue;
                        const float sc = ScorePreparedTarget(prepared[ti], pf);
                        if (sc > best.score) {
                            best = SearchPeak{sc, x, y, sz, 2};
                        }
                    }
                }
            }

            InsertSpatialPeak(refined_peaks, best, kMaxCoarsePeaks);
        }

        if (refined_peaks.empty()) continue;

        std::sort(refined_peaks.begin(), refined_peaks.end(), [](const SearchPeak& a, const SearchPeak& b) {
            return a.score > b.score;
        });

        const size_t polish_count = std::min<size_t>(8u, refined_peaks.size());
        std::vector<SearchPeak> polished;
        polished.reserve(polish_count);

        // Stage 3: Iterative 1px (x, y, sz) coordinate hill-climbing until local convergence.
        for (size_t i = 0; i < polish_count; ++i) {
            SearchPeak best = refined_peaks[i];
            for (int iter = 0; iter < 6; ++iter) {
                const SearchPeak cur = best;
                bool improved = false;
                for (int dsz = -1; dsz <= 1; ++dsz) {
                    const int sz = cur.sz + dsz;
                    if (sz < min_sz || sz > max_sz) continue;
                    for (int dy = -1; dy <= 1; ++dy) {
                        const int y = cur.y + dy;
                        if (y < roi_y0 || y + sz > roi_y1) continue;
                        for (int dx = -1; dx <= 1; ++dx) {
                            if (dsz == 0 && dy == 0 && dx == 0) continue;
                            const int x = cur.x + dx;
                            if (x < roi_x0 || x + sz > roi_x1) continue;
                            if (is_excluded(x, y, sz)) continue;
                            if (!LoadoutRecognizer::BuildFeatureFromRoi(frame, x, y, sz, sz, pf)) continue;
                            const float sc = ScorePreparedTarget(prepared[ti], pf);
                            if (sc > best.score) {
                                best = SearchPeak{sc, x, y, sz, 1};
                                improved = true;
                            }
                        }
                    }
                }
                if (!improved) break;
            }
            if (best.score > best_raw_scores[ti]) best_raw_scores[ti] = best.score;
            polished.push_back(best);
        }

        std::sort(polished.begin(), polished.end(), [](const SearchPeak& a, const SearchPeak& b) {
            return a.score > b.score;
        });

        // Final Chroma + HDR-Invariant Sobel Edge #1 + RGB #1 Identity Verification across all polished peaks.
        for (const auto& pk : polished) {
            if (pk.score < edge_verify_rgb_floor) continue;
            if (!LoadoutAutoEquipper::PassesStratagemColorGate(frame, pk.x, pk.y, pk.sz, prepared[ti].color)) {
                continue;
            }

            float edge_sc = 1.0f;
            bool edge_is_top1 = true;
            float edge_gap = 1.0f;
            if (prepared[ti].edge_feat_count > 0) {
                // Compute the 3x3 sub-alignment Sobel edge descriptors ONCE and reuse them for both
                // target scoring and same-color #1 bank verification (bit-for-bit identical to two passes).
                const int align_step = std::max(1, pk.sz / 26);
                const int offs[3] = {-align_step, 0, align_step};
                std::array<std::array<float, 30 * 30 * 2>, 9> aligned_pe{};
                int n_aligned = 0;
                float best_es = -1.0f;
                for (int dy : offs) {
                    for (int dx : offs) {
                        const int rx = pk.x + dx;
                        const int ry = pk.y + dy;
                        if (rx < 0 || ry < 0 || rx + pk.sz > frame.width || ry + pk.sz > frame.height) continue;
                        if (!BuildEdgeFeatureFromRoi(frame, rx, ry, pk.sz, pk.sz, aligned_pe[static_cast<size_t>(n_aligned)])) {
                            continue;
                        }
                        for (int ei = 0; ei < prepared[ti].edge_feat_count; ++ei) {
                            const float es = DotEdgeFeatures(
                                aligned_pe[static_cast<size_t>(n_aligned)],
                                prepared[ti].edge_feats[static_cast<size_t>(ei)]);
                            if (es > best_es) best_es = es;
                        }
                        ++n_aligned;
                    }
                }
                edge_sc = best_es;
                if (n_aligned <= 0 || edge_sc < kMinEdgeScore) {
                    continue;
                }

                // Compare candidate patch against ALL same-color stratagems in Sobel edge space (immune to HDR vs SDR RGB bias!).
                const auto& bank = active_edge_bank.Get(prepared[ti].color, rec, db);
                float best_other_edge = -1.0f;
                for (const auto& item : bank) {
                    if (item.id == prepared[ti].id) continue;
                    for (int a = 0; a < n_aligned; ++a) {
                        const float es = DotEdgeFeatures(aligned_pe[static_cast<size_t>(a)], item.ef);
                        if (es > best_other_edge) best_other_edge = es;
                    }
                }
                edge_gap = edge_sc - best_other_edge;
                edge_is_top1 = (edge_gap >= 0.0f);
                if (!edge_is_top1) {
                    continue;
                }
            }

            if (!LoadoutRecognizer::BuildFeatureFromRoi(frame, pk.x, pk.y, pk.sz, pk.sz, pf)) continue;

            float best_all_score = -1.0f;
            const std::string best_id = rec.FindBestMatchFromFeature(
                pf, db, prepared[ti].exclude_mission, best_all_score);

            const bool rgb_is_top1 = (best_id == prepared[ti].id);
            const float effective_spec = pk.score;
            const bool dual_top1 = rgb_is_top1 && effective_spec >= min_score && edge_is_top1;
            const bool edge_dominant = (prepared[ti].edge_feat_count > 0) &&
                                       edge_is_top1 &&
                                       edge_sc >= kEdgeDominantMinScore &&
                                       edge_gap >= kEdgeDominantMinGap &&
                                       effective_spec >= edge_verify_rgb_floor;
            if (dual_top1 || edge_dominant) {
                const float combined = (prepared[ti].edge_feat_count > 0)
                                           ? (edge_sc * 0.65f + effective_spec * 0.35f)
                                           : effective_spec;
                const int cand_cat_rank = ColorToSortRank(prepared[ti].color);
                bool take_candidate = !best_loc.found;
                if (best_loc.found) {
                    if (prepared[ti].orig_idx == best_orig_idx) {
                        // Multiple peaks for the same stratagem: pick the sharpest alignment.
                        take_candidate = (combined > best_combined);
                    } else if (cand_cat_rank != best_cat_rank) {
                        // Multiple #1-verified stratagems on the same frame: strictly follow HD2's
                        // Red (0) -> Blue (1) -> Green (2) picker order to avoid backtracking!
                        take_candidate = (cand_cat_rank < best_cat_rank);
                    } else {
                        // Same color category: prefer upper rows first, breaking same-row ties by confidence.
                        const int row_tol = std::max(1, std::max(pk.sz, best_loc.size) / 2);
                        if (std::abs(pk.y - best_loc.y) > row_tol) {
                            take_candidate = (pk.y < best_loc.y);
                        } else {
                            take_candidate = (combined > best_combined);
                        }
                    }
                }
                if (take_candidate) {
                    best_loc.found = true;
                    best_loc.x = pk.x;
                    best_loc.y = pk.y;
                    best_loc.size = pk.sz;
                    best_loc.score = effective_spec;
                    best_loc.edge_score = edge_sc;
                    best_loc.confirmed_top1 = true;
                    best_orig_idx = prepared[ti].orig_idx;
                    best_cat_rank = cand_cat_rank;
                    best_combined = combined;
                }
            }
        }
    }

    if (out_best_scores) {
        for (size_t ti = 0; ti < num_targets; ++ti) {
            const size_t oi = static_cast<size_t>(prepared[ti].orig_idx);
            if (oi < out_best_scores->size()) {
                (*out_best_scores)[oi] = best_raw_scores[ti];
            }
        }
    }

    if (best_orig_idx >= 0) {
        out_loc = best_loc;
    }
    return best_orig_idx;
}

// Mirrors FastScreenCapturer::CaptureFullFrame / ResolveTargetCaptureRect so frame pixel (x, y)
// maps identically to absolute virtual-screen pixel (origin_x + x, origin_y + y).
void ResolveCaptureOrigin(HWND target_wnd, int& out_x, int& out_y) {
    out_x = 0;
    out_y = 0;

    HMONITOR mon = (target_wnd && ::IsWindow(target_wnd))
                       ? ::MonitorFromWindow(target_wnd, MONITOR_DEFAULTTONEAREST)
                       : ::MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!mon || !::GetMonitorInfoW(mon, &mi)) {
        return;
    }

    RECT base = mi.rcMonitor;
    if (target_wnd && ::IsWindow(target_wnd) && !::IsIconic(target_wnd)) {
        RECT client_rc{};
        if (::GetClientRect(target_wnd, &client_rc)) {
            const int cw = static_cast<int>(client_rc.right - client_rc.left);
            const int ch = static_cast<int>(client_rc.bottom - client_rc.top);
            if (cw >= 320 && ch >= 240) {
                POINT tl{client_rc.left, client_rc.top};
                POINT br{client_rc.right, client_rc.bottom};
                if (::ClientToScreen(target_wnd, &tl) && ::ClientToScreen(target_wnd, &br)) {
                    RECT client_scr{tl.x, tl.y, br.x, br.y};
                    RECT inter{};
                    if (::IntersectRect(&inter, &client_scr, &mi.rcMonitor) &&
                        (inter.right - inter.left) >= 320 &&
                        (inter.bottom - inter.top) >= 240) {
                        base = inter;
                    }
                }
            }
        }
    }

    out_x = static_cast<int>(base.left);
    out_y = static_cast<int>(base.top);
}

enum class AbortReason : uint8_t {
    None = 0,
    CancelRequested = 1,
    EscapePressed = 2,
    FocusLost = 3,
    UserKeyPressed = 4,
    UserRightClick = 5,
};

struct AutomationGuard {
    const std::atomic<bool>& cancel_flag;
    const std::atomic<uint8_t>* cancel_source = nullptr;
    bool only_in_game = true;
    AbortReason abort_reason = AbortReason::None;
    bool input_blocked = false;

    AutomationGuard(const std::atomic<bool>& cf,
                    bool only_game,
                    const std::atomic<uint8_t>* src = nullptr)
        : cancel_flag(cf), cancel_source(src), only_in_game(only_game) {}
    AutomationGuard(const AutomationGuard&) = delete;
    AutomationGuard& operator=(const AutomationGuard&) = delete;

    bool Aborted() const {
        return abort_reason != AbortReason::None;
    }

    bool CheckAbort() {
        if (abort_reason != AbortReason::None) return true;
        if (cancel_flag.load(std::memory_order_acquire)) {
            const auto src = cancel_source
                                 ? static_cast<AutoEquipCancelSource>(
                                       cancel_source->load(std::memory_order_acquire))
                                 : AutoEquipCancelSource::None;
            switch (src) {
                case AutoEquipCancelSource::EscapeKey:
                    abort_reason = AbortReason::EscapePressed;
                    break;
                case AutoEquipCancelSource::KeyboardKey:
                    abort_reason = AbortReason::UserKeyPressed;
                    break;
                case AutoEquipCancelSource::MouseRightClick:
                    abort_reason = AbortReason::UserRightClick;
                    break;
                case AutoEquipCancelSource::HotkeyOrUi:
                case AutoEquipCancelSource::None:
                default:
                    abort_reason = AbortReason::CancelRequested;
                    break;
            }
            return true;
        }
        if ((::GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0) {
            abort_reason = AbortReason::EscapePressed;
            return true;
        }
        if ((::GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0) {
            abort_reason = AbortReason::UserRightClick;
            return true;
        }
        if (only_in_game && !InputEngine::IsForegroundHelldivers2()) {
            abort_reason = AbortReason::FocusLost;
            return true;
        }
        return false;
    }

    bool SleepInterruptible(int total_ms) {
        if (CheckAbort()) return false;
        if (total_ms <= 0) return true;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(total_ms);
        for (;;) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) break;
            const long long rem = static_cast<long long>(
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
            const DWORD slice = static_cast<DWORD>(std::clamp<long long>(rem, 1LL, 15LL));
            ::Sleep(slice);
            if (CheckAbort()) return false;
        }
        return true;
    }

    bool MoveMouseAbs(int abs_x, int abs_y) {
        if (CheckAbort()) return false;

        const int vx = ::GetSystemMetrics(SM_XVIRTUALSCREEN);
        const int vy = ::GetSystemMetrics(SM_YVIRTUALSCREEN);
        const int vw = ::GetSystemMetrics(SM_CXVIRTUALSCREEN);
        const int vh = ::GetSystemMetrics(SM_CYVIRTUALSCREEN);
        if (vw <= 1 || vh <= 1) return false;

        const int clamped_x = std::clamp(abs_x, vx, vx + vw - 1);
        const int clamped_y = std::clamp(abs_y, vy, vy + vh - 1);

        const LONG norm_x = std::clamp<LONG>(
            static_cast<LONG>(std::floor(((static_cast<double>(clamped_x - vx) + 0.5) * 65536.0) /
                                         static_cast<double>(vw))),
            0L, 65535L);
        const LONG norm_y = std::clamp<LONG>(
            static_cast<LONG>(std::floor(((static_cast<double>(clamped_y - vy) + 0.5) * 65536.0) /
                                         static_cast<double>(vh))),
            0L, 65535L);

        INPUT inp{};
        inp.type = INPUT_MOUSE;
        inp.mi.dx = norm_x;
        inp.mi.dy = norm_y;
        inp.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
        if (::SendInput(1, &inp, sizeof(INPUT)) != 1u) {
            input_blocked = true;
            return false;
        }
        return true;
    }

    bool WaitLeftButtonReleased(int max_wait_ms = 350) {
        if (CheckAbort()) return false;
        if ((::GetAsyncKeyState(VK_LBUTTON) & 0x8000) == 0) return true;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(0, max_wait_ms));
        while ((::GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) {
            if (std::chrono::steady_clock::now() >= deadline) break;
            if (!SleepInterruptible(10)) return false;
        }
        return !CheckAbort();
    }

    bool ClickAbs(int abs_x, int abs_y, int hover_ms = 65, int hold_ms = 45) {
        // Ensure any physical LMB press (e.g. from clicking the quick-pick overlay) has fully
        // released before sending synthetic LEFTDOWN so Windows/HD2 never swallows it as duplicate.
        if (!WaitLeftButtonReleased(350)) return false;
        if (!MoveMouseAbs(abs_x, abs_y)) return false;
        if (!SleepInterruptible(hover_ms)) return false;

        INPUT down{};
        down.type = INPUT_MOUSE;
        down.mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
        if (::SendInput(1, &down, sizeof(INPUT)) != 1u) {
            input_blocked = true;
            return false;
        }

        const bool hold_ok = SleepInterruptible(hold_ms);

        // Always release LMB even if an abort fired mid-click so the button can never stick.
        INPUT up{};
        up.type = INPUT_MOUSE;
        up.mi.dwFlags = MOUSEEVENTF_LEFTUP;
        if (::SendInput(1, &up, sizeof(INPUT)) != 1u) {
            input_blocked = true;
            return false;
        }
        return hold_ok;
    }

    // Sends N discrete physical +/-120 (WHEEL_DELTA) wheel ticks spaced kWheelTickSpacingMs apart.
    bool SendWheelTicks(bool scroll_down, int ticks = kNormalWheelTicks) {
        const int delta = scroll_down ? -WHEEL_DELTA : WHEEL_DELTA;
        const int count = std::max(1, ticks);
        for (int i = 0; i < count; ++i) {
            if (CheckAbort()) return false;
            INPUT wheel{};
            wheel.type = INPUT_MOUSE;
            wheel.mi.dwFlags = MOUSEEVENTF_WHEEL;
            wheel.mi.mouseData = static_cast<DWORD>(static_cast<int32_t>(delta));
            if (::SendInput(1, &wheel, sizeof(INPUT)) != 1u) {
                input_blocked = true;
                return false;
            }
            if (i + 1 < count) {
                if (!SleepInterruptible(kWheelTickSpacingMs)) return false;
            }
        }
        return true;
    }

    bool SendScanKeyPress(UINT vk, int hold_ms) {
        if (CheckAbort()) return false;
        const HardwareScanKey hk = VkToHardwareScanKey(vk);
        if (hk.scan_code == 0) return false;

        const DWORD ext_flag = hk.extended ? KEYEVENTF_EXTENDEDKEY : 0u;
        INPUT down{};
        down.type = INPUT_KEYBOARD;
        down.ki.wVk = 0;
        down.ki.wScan = hk.scan_code;
        down.ki.dwFlags = KEYEVENTF_SCANCODE | ext_flag;
        if (::SendInput(1, &down, sizeof(INPUT)) != 1u) {
            input_blocked = true;
            return false;
        }

        const bool hold_ok = SleepInterruptible(hold_ms);

        INPUT up{};
        up.type = INPUT_KEYBOARD;
        up.ki.wVk = 0;
        up.ki.wScan = hk.scan_code;
        up.ki.dwFlags = KEYEVENTF_SCANCODE | KEYEVENTF_KEYUP | ext_flag;
        if (::SendInput(1, &up, sizeof(INPUT)) != 1u) {
            input_blocked = true;
            return false;
        }
        return hold_ok;
    }

    bool ScrollByKeys(bool scroll_down, int presses = 4) {
        const UINT vk = scroll_down ? VK_DOWN : VK_UP;
        const int count = std::max(1, presses);
        for (int i = 0; i < count; ++i) {
            if (!SendScanKeyPress(vk, 32)) return false;
            if (i + 1 < count) {
                if (!SleepInterruptible(35)) return false;
            }
        }
        return true;
    }
};

// Exact 16:9 safe-frame geometry of a player column's 4 loadout slots (measured directly on 16:9 Hellpod frames):
// Horizontal origin relative to col_x0: +0.0102*ui_w + s * 0.0440*ui_w, square size: 0.0625*H.
// Vertical origin: top_slots (picker open) = 0.2604*H, bottom_slots (picker closed) = 0.7795*H.
std::array<RectI, 4> ComputePlayerSlotRects(int fw, int fh, int player_col, bool top_slots) {
    std::array<RectI, 4> rects{};
    if (fw < 320 || fh < 240 || player_col < 0 || player_col >= 4) return rects;
    int ui_x0 = 0;
    int ui_w = 0;
    ComputeUiSafeFrame(fw, fh, ui_x0, ui_w);

    const float col_x0 = static_cast<float>(ui_x0) + static_cast<float>(ui_w) * kPlayerColX0[player_col];
    const int slot_sz = std::max(14, static_cast<int>(std::lround(static_cast<float>(fh) * 0.0625f)));
    const int slot_y = static_cast<int>(std::lround(static_cast<float>(fh) * (top_slots ? 0.2604f : 0.7795f)));
    for (int s = 0; s < 4; ++s) {
        const float fx = col_x0 + static_cast<float>(ui_w) * (0.0102f + static_cast<float>(s) * 0.0440f);
        const int sx = static_cast<int>(std::lround(fx));
        if (sx >= 0 && slot_y >= 0 && sx + slot_sz <= fw && slot_y + slot_sz <= fh) {
            rects[static_cast<size_t>(s)] = RectI{sx, slot_y, slot_sz, slot_sz, fw, fh};
        }
    }
    return rects;
}

// Detects which of the 4 slots (0..3) currently has the bright yellow selection border ring around it.
int DetectActiveSlotYellowRing(const BgraImage& frame, const std::array<RectI, 4>& rects) {
    if (frame.Empty()) return -1;
    const uint8_t* base = frame.bgra.data();
    const size_t stride = static_cast<size_t>(frame.width) * 4u;
    const int step = std::max(1, frame.height / 720);

    float best_frac = 0.0f;
    float second_frac = 0.0f;
    int best_idx = -1;
    for (int s = 0; s < 4; ++s) {
        const RectI& r = rects[static_cast<size_t>(s)];
        if (!r.Valid()) continue;
        const int pad_out = std::max(3, r.w / 10);
        const int pad_in = std::max(2, r.w / 14);
        const int ox0 = std::clamp(r.x - pad_out, 0, frame.width);
        const int oy0 = std::clamp(r.y - pad_out, 0, frame.height);
        const int ox1 = std::clamp(r.x + r.w + pad_out, ox0, frame.width);
        const int oy1 = std::clamp(r.y + r.h + pad_out, oy0, frame.height);
        const int ix0 = r.x + pad_in;
        const int iy0 = r.y + pad_in;
        const int ix1 = r.x + r.w - pad_in;
        const int iy1 = r.y + r.h - pad_in;

        int tot = 0;
        int yel = 0;
        for (int y = oy0; y < oy1; y += step) {
            const uint8_t* row = base + static_cast<size_t>(y) * stride;
            for (int x = ox0; x < ox1; x += step) {
                if (x >= ix0 && x < ix1 && y >= iy0 && y < iy1) continue;
                const size_t o = static_cast<size_t>(x) * 4u;
                if (IsYellowHighlightPixel(static_cast<int>(row[o + 2]),
                                           static_cast<int>(row[o + 1]),
                                           static_cast<int>(row[o + 0]))) {
                    ++yel;
                }
                ++tot;
            }
        }
        const float frac = (tot > 0) ? (static_cast<float>(yel) / static_cast<float>(tot)) : 0.0f;
        if (frac > best_frac) {
            second_frac = best_frac;
            best_frac = frac;
            best_idx = s;
        } else if (frac > second_frac) {
            second_frac = frac;
        }
    }
    if (best_idx >= 0 && best_frac >= 0.022f && (best_frac >= second_frac * 1.50f || best_frac >= 0.14f)) {
        return best_idx;
    }
    return -1;
}

std::string FormatSlotsSummary(const LoadoutSlotsSnapshot& snap) {
    std::string s = "[";
    for (int i = 0; i < 4; ++i) {
        if (i > 0) s += ", ";
        if (snap.is_empty[static_cast<size_t>(i)]) {
            s += "_";
        } else if (!snap.slot_ids[static_cast<size_t>(i)].empty()) {
            s += snap.slot_ids[static_cast<size_t>(i)];
        } else {
            s += "?";
        }
    }
    s += "]";
    return s;
}

// When the picker is CLOSED (Shot 1 pre-picker loadout screen), finds the local player's column (or uses locked_col)
// and chooses the best slot to open/replace using exact 16:9 4-slot geometry + HDR-invariant Sobel edge recognition.
// Sets out_all_equipped = true if all desired_ids are already equipped across the 4 slots (no click needed!).
bool FindClosedSlotToClick(const BgraImage& frame,
                           int locked_col,
                           const std::array<bool, 4>& protected_slots,
                           const LoadoutRecognizer& rec,
                           const StratagemDatabase& db,
                           UiLanguage lang,
                           const std::unordered_set<std::string>& desired_ids,
                           POINT& out_click_pt,
                           int& out_player_col,
                           int& out_slot_idx,
                           LoadoutSlotsSnapshot& out_snap,
                           bool& out_all_equipped,
                           RectI& out_anchor_rect,
                           bool& out_calibrated) {
    out_click_pt = POINT{0, 0};
    out_player_col = -1;
    out_slot_idx = -1;
    out_snap = LoadoutSlotsSnapshot{};
    out_all_equipped = false;
    out_anchor_rect = RectI{};
    out_calibrated = false;
    if (frame.Empty()) return false;

    int ui_x0 = 0;
    int ui_w = 0;
    ComputeUiSafeFrame(frame.width, frame.height, ui_x0, ui_w);

    int target_col = (locked_col >= 0 && locked_col < 4) ? locked_col : -1;

    // Method 1 (when column not locked yet): locate the local player's column across P1..P4 strictly inside the
    // 4-slot x-range (col_x0 + 0.006..0.182 * ui_w, excluding teammates' bright yellow Booster Hexagons at >= 0.184!).
    if (target_col < 0) {
        const int y0 = std::clamp(static_cast<int>(static_cast<float>(frame.height) * 0.770f), 0, frame.height);
        const int y1 = std::clamp(static_cast<int>(static_cast<float>(frame.height) * 0.850f), y0, frame.height);
        const int step = std::max(1, frame.height / 540);
        const uint8_t* base = frame.bgra.data();
        const size_t stride = static_cast<size_t>(frame.width) * 4u;

        int best_col = -1;
        int best_yellow = 0;
        for (int c = 0; c < 4; ++c) {
            const int cx0 = std::clamp(ui_x0 + static_cast<int>(static_cast<float>(ui_w) * (kPlayerColX0[c] + 0.006f)),
                                       0, frame.width);
            const int cx1 = std::clamp(ui_x0 + static_cast<int>(static_cast<float>(ui_w) * (kPlayerColX0[c] + 0.182f)),
                                       cx0, frame.width);
            int ycnt = 0;
            for (int y = y0; y < y1; y += step) {
                const uint8_t* row = base + static_cast<size_t>(y) * stride;
                for (int x = cx0; x < cx1; x += step) {
                    const size_t o = static_cast<size_t>(x) * 4u;
                    if (IsYellowHighlightPixel(static_cast<int>(row[o + 2]),
                                               static_cast<int>(row[o + 1]),
                                               static_cast<int>(row[o + 0]))) {
                        ++ycnt;
                    }
                }
            }
            if (ycnt > best_yellow) {
                best_yellow = ycnt;
                best_col = c;
            }
        }
        const int min_yellow_needed = std::max(14, (frame.height / 576) * 16);
        if (best_col >= 0 && best_yellow >= min_yellow_needed) {
            target_col = best_col;
        } else {
            // Secondary: if cursor was resting on the yellow "[B] 准备就绪" bar (y=0.858..0.896*H), detect that column!
            const int ry0 = std::clamp(static_cast<int>(static_cast<float>(frame.height) * 0.858f), 0, frame.height);
            const int ry1 = std::clamp(static_cast<int>(static_cast<float>(frame.height) * 0.896f), ry0, frame.height);
            int ready_col = -1;
            int ready_yel = 0;
            for (int c = 0; c < 4; ++c) {
                const int cx0 = std::clamp(ui_x0 + static_cast<int>(static_cast<float>(ui_w) * kPlayerColX0[c]),
                                           0, frame.width);
                const int cx1 = std::clamp(cx0 + static_cast<int>(static_cast<float>(ui_w) * 0.215f), cx0, frame.width);
                int ycnt = 0;
                for (int y = ry0; y < ry1; y += step) {
                    const uint8_t* row = base + static_cast<size_t>(y) * stride;
                    for (int x = cx0; x < cx1; x += step) {
                        const size_t o = static_cast<size_t>(x) * 4u;
                        if (IsYellowHighlightPixel(static_cast<int>(row[o + 2]),
                                                   static_cast<int>(row[o + 1]),
                                                   static_cast<int>(row[o + 0]))) {
                            ++ycnt;
                        }
                    }
                }
                if (ycnt > ready_yel) {
                    ready_yel = ycnt;
                    ready_col = c;
                }
            }
            if (ready_col >= 0 && ready_yel >= std::max(28, (frame.height / 576) * 32)) {
                target_col = ready_col;
            }
        }
    }

    if (target_col >= 0 && target_col < 4) {
        out_snap = LoadoutAutoEquipper::InspectPlayerLoadoutSlots(frame, target_col, false, rec, db);
        out_player_col = target_col;
        const int chosen = LoadoutAutoEquipper::ChooseClosedSlotToReplace(out_snap, desired_ids, protected_slots);
        if (chosen == -2) {
            out_all_equipped = true;
            return true;
        }
        if (chosen >= 0 && chosen < 4 && out_snap.slot_rects[static_cast<size_t>(chosen)].Valid()) {
            const RectI& r = out_snap.slot_rects[static_cast<size_t>(chosen)];
            out_slot_idx = chosen;
            out_click_pt = POINT{r.x + r.w / 2, r.y + r.h / 2};
            return true;
        }
    }

    // Method 2 fallback: Fresh Reinforce-anchor recognition on current frame (never trusting stale anchor).
    const LoadoutScanResult scan = rec.RecognizeLoadout(frame, RectI{}, db, lang);
    if (scan.anchor_rect.Valid()) {
        out_anchor_rect = scan.anchor_rect;
        out_calibrated = scan.calibrated_now;
        const int refer_sz = scan.anchor_rect.w;
        const int icon_sz = static_cast<int>(std::ceil(static_cast<float>(refer_sz) * 1.6f));
        const int gap = static_cast<int>(std::lround(static_cast<float>(refer_sz) * 0.3f));
        const int sy0 = scan.anchor_rect.y + static_cast<int>(std::lround(static_cast<float>(refer_sz) * 1.4f));
        for (int s = 0; s < 4; ++s) {
            const size_t idx = static_cast<size_t>(s);
            if (protected_slots[idx]) continue;
            const bool holds_desired = scan.ok && !scan.matched_ids[idx].empty() &&
                                       scan.scores[idx] >= 0.70f &&
                                       desired_ids.count(scan.matched_ids[idx]) > 0;
            if (!holds_desired) {
                const int sx = scan.anchor_rect.x + s * (icon_sz + gap);
                if (sx >= 0 && sy0 >= 0 && sx + icon_sz <= frame.width && sy0 + icon_sz <= frame.height) {
                    out_slot_idx = s;
                    out_click_pt = POINT{sx + icon_sz / 2, sy0 + icon_sz / 2};
                    return true;
                }
            }
        }
    }
    return false;
}

std::string FormatTimestampCompact() {
    SYSTEMTIME st{};
    ::GetLocalTime(&st);
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "%04u%02u%02u_%02u%02u%02u_%03u",
                  static_cast<unsigned>(st.wYear),
                  static_cast<unsigned>(st.wMonth),
                  static_cast<unsigned>(st.wDay),
                  static_cast<unsigned>(st.wHour),
                  static_cast<unsigned>(st.wMinute),
                  static_cast<unsigned>(st.wSecond),
                  static_cast<unsigned>(st.wMilliseconds));
    return std::string(buf);
}

void PruneAutoEquipDebugFiles(const std::filesystem::path& dir, size_t max_files) {
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec) || ec) return;

    struct DebugFileEntry {
        std::wstring stem;
        std::wstring ext;
        std::filesystem::path path;
    };
    std::vector<DebugFileEntry> entries;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code f_ec;
        if (!it->is_regular_file(f_ec) || f_ec) continue;
        const std::filesystem::path p = it->path();
        const std::wstring fname = p.filename().wstring();
        if (fname.rfind(L"auto_equip_", 0) != 0) continue;
        const std::wstring ext = p.extension().wstring();
        if (ext != L".png" && ext != L".json") continue;
        entries.push_back(DebugFileEntry{p.stem().wstring(), ext, p});
    }

    if (entries.size() <= max_files) return;

    std::sort(entries.begin(), entries.end(), [](const DebugFileEntry& a, const DebugFileEntry& b) {
        if (a.stem != b.stem) return a.stem > b.stem;
        return a.ext < b.ext;
    });

    for (size_t i = max_files; i < entries.size(); ++i) {
        std::error_code rm_ec;
        std::filesystem::remove(entries[i].path, rm_ec);
    }
}

struct DebugCaptureWriter {
    bool enabled;
    const std::filesystem::path& dir;
    const std::function<void(AutoEquipDebugTask)>& enqueue;
    int saved_count = 0;

    void Save(const BgraImage& img,
              const std::string& tag,
              const HellpodPickerLayout& layout,
              int hint_icon_size,
              const ScrollState& scroll_state,
              float mad,
              const std::vector<std::string>& remaining_ids,
              const std::vector<float>& best_scores,
              const nlohmann::json& extra_meta = nlohmann::json::object()) {
        if (!enabled || dir.empty() || img.Empty()) return;
        if (saved_count >= 10 && tag != "miss") return;
        ++saved_count;

        const std::string ts = FormatTimestampCompact();
        const std::string stem = "auto_equip_" + ts + "_" + tag;
        const std::wstring wstem = Utf8ToWide(stem);

        nlohmann::json scores_obj = nlohmann::json::object();
        if (best_scores.size() == remaining_ids.size()) {
            for (size_t i = 0; i < remaining_ids.size(); ++i) {
                scores_obj[remaining_ids[i]] = best_scores[i];
            }
        }

        const POINT hover_pt = scroll_state.has_active_hover_pt ? scroll_state.active_hover_pt : layout.hover_pt;

        nlohmann::json meta = {
            {"timestamp", ts},
            {"tag", tag},
            {"png_file", stem + ".png"},
            {"png_saved", false},
            {"frame_width", img.width},
            {"frame_height", img.height},
            {"picker_open", layout.open},
            {"player_col", layout.player_col},
            {"dominant_category", layout.dominant_category},
            {"grid_roi", {{"x", layout.grid_roi.x}, {"y", layout.grid_roi.y},
                          {"w", layout.grid_roi.w}, {"h", layout.grid_roi.h}}},
            {"top_slots_roi", {{"x", layout.top_slots_roi.x}, {"y", layout.top_slots_roi.y},
                               {"w", layout.top_slots_roi.w}, {"h", layout.top_slots_roi.h}}},
            {"hint_icon_size", hint_icon_size},
            {"hover_pt", {{"x", static_cast<int>(hover_pt.x)}, {"y", static_cast<int>(hover_pt.y)}}},
            {"scroll_strategy", ScrollStrategyToString(scroll_state.strategy)},
            {"mad", mad},
            {"remaining_ids", remaining_ids},
            {"best_scores", std::move(scores_obj)},
        };
        if (extra_meta.is_object() && !extra_meta.empty()) {
            meta["detail"] = extra_meta;
        }

        // The job owns its pixels and paths even after Run returns or another preset starts.
        auto save = [image = img, folder = dir, wstem, meta = std::move(meta)](FastScreenCapturer& saver) mutable {
            std::error_code ec;
            std::filesystem::create_directories(folder, ec);
            std::string error;
            const bool saved = saver.SavePng(image, folder / (wstem + L".png"), error);
            meta["png_saved"] = saved;
            if (!saved && !error.empty()) meta["png_error"] = error;
            std::ofstream ofs(folder / (wstem + L".json"), std::ios::binary | std::ios::trunc);
            if (ofs) ofs << meta.dump(2);
            ofs.close();
            PruneAutoEquipDebugFiles(folder, kMaxAutoEquipDebugFiles);
        };
        if (enqueue) {
            enqueue(std::move(save));
        } else {
            FastScreenCapturer saver;
            save(saver);
        }
    }
};

template <typename CaptureFn, typename SettleFn>
ScrollStepOutcome ScrollPickerVerified(bool down,
                                       BgraImage& frame,
                                       int& cli_x,
                                       int& cli_y,
                                       const HellpodPickerLayout& layout,
                                       ScrollState& st,
                                       AutomationGuard& guard,
                                       CaptureFn&& capture_frame,
                                       SettleFn&& capture_settled,
                                       int step_delay_ms,
                                       std::string& last_cap_err,
                                       int wheel_ticks = kNormalWheelTicks,
                                       bool allow_category_fallback = true) {
    ScrollStepOutcome out{};
    if (frame.Empty() || !layout.grid_roi.Valid()) {
        out.ok = false;
        return out;
    }

    const int eff_wheel_ticks = std::clamp(wheel_ticks, 1, 12);
    const int wheel_settle_ms = step_delay_ms + ((eff_wheel_ticks >= kNormalWheelTicks) ? kFastScrollExtraSettleMs : 0);

    const RectI& grid_roi = layout.grid_roi;
    auto clamp_pt = [&](int fx, int fy) -> POINT {
        return POINT{
            std::clamp(fx, 0, std::max(0, frame.width - 1)),
            std::clamp(fy, 0, std::max(0, frame.height - 1)),
        };
    };

    // Always settle mouse hover BEFORE capturing pre_frame so hover-border changes never spoof scroll MAD!
    // When consecutive wheel scrolls stay at the already-settled active_hover_pt, reuse `frame` directly as
    // `pre_frame` to save ~60ms hover-nudge + a redundant full-resolution BitBlt capture.
    auto try_wheel_at = [&](POINT pt, bool allow_reuse_settled, float& out_mad) -> bool {
        pt = clamp_pt(static_cast<int>(pt.x), static_cast<int>(pt.y));
        const int target_abs_x = cli_x + static_cast<int>(pt.x);
        const int target_abs_y = cli_y + static_cast<int>(pt.y);
        POINT cur_pt{};
        const bool cursor_still_at_target =
            ::GetCursorPos(&cur_pt) &&
            std::abs(cur_pt.x - target_abs_x) <= 2 &&
            std::abs(cur_pt.y - target_abs_y) <= 2;
        const bool already_settled = allow_reuse_settled &&
                                     st.hover_settled &&
                                     cursor_still_at_target;

        BgraImage hovered_frame;
        std::string cap_err;
        if (!already_settled) {
            // Tiny +1px nudge wakes up Stingray UI pointer-over-scroll-container focus reliably.
            if (!guard.MoveMouseAbs(cli_x + std::min(frame.width - 1, static_cast<int>(pt.x) + 1), target_abs_y)) {
                return false;
            }
            if (!guard.SleepInterruptible(16)) return false;
            if (!guard.MoveMouseAbs(target_abs_x, target_abs_y)) return false;
            if (!guard.SleepInterruptible(40)) return false;

            if (!capture_frame(hovered_frame, cli_x, cli_y, cap_err)) {
                if (!cap_err.empty()) last_cap_err = cap_err;
                return false;
            }
        }
        const auto& pre_frame = already_settled ? frame : hovered_frame;
        if (!guard.SendWheelTicks(down, eff_wheel_ticks)) return false;
        BgraImage next_frame;
        if (!capture_settled(pre_frame, next_frame, grid_roi, layout.player_col, wheel_settle_ms, false)) return false;
        out_mad = LoadoutAutoEquipper::ComputeRoiMad(pre_frame, next_frame, grid_roi);
        frame = std::move(next_frame);
        return true;
    };

    auto try_keys = [&](float& out_mad) -> bool {
        // 7 presses push past the 5 visible rows so the list actually scrolls (not just shifting the focus border).
        if (!guard.ScrollByKeys(down, 7)) return false;
        if (!guard.SleepInterruptible(step_delay_ms)) return false;

        BgraImage next_frame;
        std::string cap_err;
        if (!capture_frame(next_frame, cli_x, cli_y, cap_err)) {
            if (!cap_err.empty()) last_cap_err = cap_err;
            return false;
        }
        out_mad = LoadoutAutoEquipper::ComputeRoiMad(frame, next_frame, grid_roi);
        frame = std::move(next_frame);
        return true;
    };

    auto try_category_btn = [&](float& out_mad) -> bool {
        const POINT btn = down ? layout.btn_c_pt : layout.btn_z_pt;
        if (!guard.ClickAbs(cli_x + static_cast<int>(btn.x), cli_y + static_cast<int>(btn.y), 50, 40)) {
            return false;
        }
        if (!guard.SleepInterruptible(step_delay_ms + 60)) return false;

        BgraImage next_frame;
        std::string cap_err;
        if (!capture_frame(next_frame, cli_x, cli_y, cap_err)) {
            if (!cap_err.empty()) last_cap_err = cap_err;
            return false;
        }
        out_mad = LoadoutAutoEquipper::ComputeRoiMad(frame, next_frame, grid_roi);
        frame = std::move(next_frame);
        return true;
    };

    if (st.strategy == ScrollStrategy::Untested) {
        // Probe interior points strictly inside the active player's detected grid_roi.
        const std::array<POINT, 3> wheel_pts = {
            layout.hover_pt,
            POINT{grid_roi.x + (grid_roi.w * 30) / 100, grid_roi.y + (grid_roi.h * 44) / 100},
            POINT{grid_roi.x + (grid_roi.w * 70) / 100, grid_roi.y + (grid_roi.h * 66) / 100},
        };
        for (const POINT& pt : wheel_pts) {
            float mad = 0.0f;
            if (!try_wheel_at(pt, false, mad)) {
                out.ok = false;
                return out;
            }
            out.mad = std::max(out.mad, mad);
            if (mad >= kScrollMadThreshold) {
                st.strategy = ScrollStrategy::WheelAtGrid;
                st.active_hover_pt = pt;
                st.has_active_hover_pt = true;
                st.hover_settled = true;
                out.scrolled = true;
                out.mad = mad;
                return out;
            }
        }

        // Fallback Tier 2: Hardware ScanCode VK_DOWN / VK_UP
        float key_mad = 0.0f;
        if (!try_keys(key_mad)) {
            out.ok = false;
            return out;
        }
        out.mad = std::max(out.mad, key_mad);
        if (key_mad >= kScrollMadThreshold) {
            st.strategy = ScrollStrategy::KeyboardArrows;
            out.scrolled = true;
            out.mad = key_mad;
            return out;
        }

        // Fallback Tier 3: On-screen [C] / [Z] category jump button.
        // Only fall back to category jumping after we have also probed the opposite scroll direction
        // (so starting at the bottom of the list reverses to WheelAtGrid instead of locking CategoryButtons).
        if (allow_category_fallback) {
            float cat_mad = 0.0f;
            if (!try_category_btn(cat_mad)) {
                out.ok = false;
                return out;
            }
            out.mad = std::max(out.mad, cat_mad);
            if (cat_mad >= kScrollMadThreshold) {
                st.strategy = ScrollStrategy::CategoryButtons;
                out.scrolled = true;
                out.mad = cat_mad;
                return out;
            }
        }

        out.scrolled = false;
        out.exhausted_untested = true;
        return out;
    }

    if (st.strategy == ScrollStrategy::WheelAtGrid) {
        const POINT pt = st.has_active_hover_pt ? st.active_hover_pt : layout.hover_pt;
        float mad = 0.0f;
        if (!try_wheel_at(pt, true, mad)) {
            out.ok = false;
            return out;
        }
        out.mad = mad;
        out.scrolled = (mad >= kScrollMadThreshold);
        st.hover_settled = out.scrolled;
        return out;
    }

    if (st.strategy == ScrollStrategy::KeyboardArrows) {
        float key_mad = 0.0f;
        if (!try_keys(key_mad)) {
            out.ok = false;
            return out;
        }
        out.mad = key_mad;
        out.scrolled = (key_mad >= kScrollMadThreshold);
        return out;
    }

    // ScrollStrategy::CategoryButtons
    float cat_mad = 0.0f;
    if (!try_category_btn(cat_mad)) {
        out.ok = false;
        return out;
    }
    out.mad = cat_mad;
    out.scrolled = (cat_mad >= kScrollMadThreshold);
    return out;
}

std::string FormatAbortMessage(AbortReason reason, const AutoEquipResult& res, bool en) {
    std::string msg;
    switch (reason) {
        case AbortReason::EscapePressed:
            msg = en ? "Auto-equip cancelled safely (ESC pressed)"
                     : "检测到按下 ESC，已安全中止自动装备";
            break;
        case AbortReason::FocusLost:
            msg = en ? "Auto-equip cancelled safely (Helldivers 2 is not in foreground)"
                     : "Helldivers 2 未在前台，已安全中止自动装备";
            break;
        case AbortReason::UserKeyPressed:
            msg = en ? "Auto-equip cancelled safely (keyboard input detected)"
                     : "检测到键盘按键，已安全中止自动装备";
            break;
        case AbortReason::UserRightClick:
            msg = en ? "Auto-equip cancelled safely (right-click detected)"
                     : "检测到鼠标右键，已安全中止自动装备";
            break;
        case AbortReason::CancelRequested:
        case AbortReason::None:
        default:
            msg = en ? "Auto-equip cancelled"
                     : "已取消自动装备";
            break;
    }
    if (res.equipped_count > 0 || res.skipped_already_equipped > 0) {
        if (en) {
            msg += " (" + std::to_string(res.equipped_count) + " equipped, " +
                   std::to_string(res.skipped_already_equipped) + " already equipped)";
        } else {
            msg += "（已装备 " + std::to_string(res.equipped_count) + " 项，已跳过 " +
                   std::to_string(res.skipped_already_equipped) + " 项）";
        }
    }
    return msg;
}

}  // namespace

float LoadoutAutoEquipper::ComputeRoiMad(const BgraImage& a,
                                         const BgraImage& b,
                                         const RectI& roi) {
    if (a.Empty() || b.Empty() || a.width != b.width || a.height != b.height) {
        return 0.0f;
    }

    int x0 = 0;
    int y0 = 0;
    int x1 = a.width;
    int y1 = a.height;
    if (roi.Valid()) {
        x0 = std::clamp(roi.x, 0, a.width);
        y0 = std::clamp(roi.y, 0, a.height);
        x1 = std::clamp(roi.x + roi.w, x0, a.width);
        y1 = std::clamp(roi.y + roi.h, y0, a.height);
    }
    if (x1 <= x0 || y1 <= y0) return 0.0f;

    const uint8_t* base_a = a.bgra.data();
    const uint8_t* base_b = b.bgra.data();
    const size_t row_stride = static_cast<size_t>(a.width) * 4u;

    uint64_t sum_abs = 0;
    uint64_t samples = 0;
    for (int y = y0; y < y1; y += 4) {
        const uint8_t* ra = base_a + static_cast<size_t>(y) * row_stride;
        const uint8_t* rb = base_b + static_cast<size_t>(y) * row_stride;
        for (int x = x0; x < x1; x += 4) {
            const size_t o = static_cast<size_t>(x) * 4u;
            const int db = std::abs(static_cast<int>(ra[o + 0]) - static_cast<int>(rb[o + 0]));
            const int dg = std::abs(static_cast<int>(ra[o + 1]) - static_cast<int>(rb[o + 1]));
            const int dr = std::abs(static_cast<int>(ra[o + 2]) - static_cast<int>(rb[o + 2]));
            sum_abs += static_cast<uint64_t>(db + dg + dr);
            ++samples;
        }
    }

    if (samples == 0) return 0.0f;
    return static_cast<float>(static_cast<double>(sum_abs) / (static_cast<double>(samples) * 3.0));
}

bool LoadoutAutoEquipper::PanelHasSettled(const BgraImage& before, const BgraImage& probe,
                                          const BgraImage& after, const RectI& roi, bool slot_click) {
    if (probe.Empty() || after.Empty() || before.Empty() || !roi.Valid() || roi.x < 0 || roi.y < 0 ||
        !roi.MatchesResolution(after.width, after.height) || before.width != after.width || before.height != after.height ||
        roi.x > after.width - roi.w || roi.y > after.height - roi.h || probe.width != roi.w || probe.height != roi.h) {
        return false;
    }

    // Use a stronger threshold than the final verification. A hover highlight alone
    // must not shorten the delay, nor should the picker closing after a replacement.
    const float change = ComputeRoiMad(before, after, roi);
    if (change < (slot_click ? 8.0f : kScrollMadThreshold)) return false;
    if (slot_click && change >= kPickerClosedTopMad) return false;
    uint64_t diff = 0, samples = 0;
    for (int y = 0; y < roi.h; y += 4) {
        const auto* earlier = probe.bgra.data() + static_cast<size_t>(y) * roi.w * 4u;
        const auto* latest = after.bgra.data() + (static_cast<size_t>(y + roi.y) * after.width + roi.x) * 4u;
        for (int x = 0; x < roi.w; x += 4) {
            for (int channel = 0; channel < 3; ++channel) {
                const int i = x * 4 + channel;
                diff += std::abs(earlier[i] - latest[i]);
                ++samples;
            }
        }
    }
    return diff <= samples;  // At most one RGB level per channel between observations.
}

bool LoadoutAutoEquipper::PassesStratagemColorGate(const BgraImage& frame,
                                                   int x,
                                                   int y,
                                                   int sz,
                                                   StratagemColor expected_color) {
    if (expected_color == StratagemColor::Yellow) return true;
    const PatchChroma ch = MeasurePatchChroma(frame, x, y, sz);
    return ChromaMatchesStratagemColor(ch, expected_color);
}

bool LoadoutAutoEquipper::ChooseInitialScrollUpFirst(const HellpodPickerLayout& layout,
                                                     int min_target_cat,
                                                     int max_target_cat) {
    if (layout.dominant_category < 0 || min_target_cat < 0 || max_target_cat < 0) {
        return false;
    }
    if (max_target_cat < layout.dominant_category) {
        return true;
    }
    if (min_target_cat > layout.dominant_category) {
        return false;
    }
    // Picker order is fixed top-to-bottom: Red (0) -> Blue (1) -> Green (2).
    // If starting in Blue (1) with a Red (0) target still pending, scroll UP to finish Red first and
    // then sweep straight down Red -> Blue -> Green instead of diving into Green and backtracking.
    if (layout.dominant_category == 1 && min_target_cat == 0) {
        return true;
    }
    return false;
}

int LoadoutAutoEquipper::ComputeWheelTicksForStep(const HellpodPickerLayout& layout,
                                                  bool down,
                                                  int min_target_cat,
                                                  int max_target_cat,
                                                  bool reverse_pass) {
    if (reverse_pass) {
        return kReverseWheelTicks;
    }
    if (layout.dominant_category >= 0 && min_target_cat >= 0 && max_target_cat >= 0) {
        if (down) {
            // Pure Red viewport while all remaining targets are Blue/Green (none visible in grid yet).
            if (min_target_cat >= 1 && layout.dominant_category == 0 &&
                layout.red_frac >= 0.015f && layout.blue_frac < 0.002f && layout.green_frac < 0.006f) {
                return kCategorySkipWheelTicks;
            }
            // Red/Blue viewport while all remaining targets are Green (no Green icons visible yet).
            if (min_target_cat == 2 && layout.dominant_category <= 1 &&
                layout.green_frac < 0.006f && (layout.red_frac >= 0.012f || layout.blue_frac >= 0.012f)) {
                return kCategorySkipWheelTicks;
            }
        } else {
            // Pure Green viewport scrolling UP while all remaining targets are Red/Blue.
            if (max_target_cat <= 1 && layout.dominant_category == 2 &&
                layout.green_frac >= 0.015f && layout.red_frac < 0.002f && layout.blue_frac < 0.002f) {
                return kCategorySkipWheelTicks;
            }
            // Blue/Green viewport scrolling UP while all remaining targets are Red.
            if (max_target_cat == 0 && layout.dominant_category >= 1 &&
                layout.red_frac < 0.002f && (layout.blue_frac >= 0.012f || layout.green_frac >= 0.012f)) {
                return kCategorySkipWheelTicks;
            }
        }
    }
    return kNormalWheelTicks;
}

bool LoadoutAutoEquipper::ShouldEarlyStopCategoryOvershoot(const HellpodPickerLayout& layout,
                                                           bool down,
                                                           int min_target_cat,
                                                           int max_target_cat) {
    if (layout.dominant_category < 0 || min_target_cat < 0 || max_target_cat < 0) {
        return false;
    }
    if (down) {
        if (max_target_cat == 0 && layout.dominant_category >= 1 &&
            layout.red_frac < 0.002f && (layout.blue_frac >= 0.012f || layout.green_frac >= 0.012f)) {
            return true;
        }
        if (max_target_cat == 1 && layout.dominant_category == 2 &&
            layout.red_frac < 0.002f && layout.blue_frac < 0.002f && layout.green_frac >= 0.015f) {
            return true;
        }
    } else {
        // Fixed HD2 picker order is Red (0) -> Blue (1) -> Green (2).
        // When scrolling UP for Green-only targets (min_target_cat == 2), stop as soon as all Green rows
        // leave the viewport and Blue (or Red) takes over — never climb back through Blue into Red.
        if (min_target_cat == 2 && layout.dominant_category <= 1 &&
            layout.green_frac < 0.005f && (layout.blue_frac >= 0.012f || layout.red_frac >= 0.012f)) {
            return true;
        }
        if (min_target_cat == 1 && layout.dominant_category == 0 &&
            layout.red_frac >= 0.020f && layout.blue_frac < 0.0015f && layout.green_frac < 0.006f) {
            return true;
        }
    }
    return false;
}

HellpodPickerLayout LoadoutAutoEquipper::DetectPickerLayout(const BgraImage& frame, int locked_col) {
    HellpodPickerLayout out{};
    if (frame.Empty() || frame.width < 320 || frame.height < 240) return out;

    const int fw = frame.width;
    const int fh = frame.height;
    int ui_x0 = 0;
    int ui_w = 0;
    ComputeUiSafeFrame(fw, fh, ui_x0, ui_w);

    const uint8_t* base = frame.bgra.data();
    const size_t stride = static_cast<size_t>(fw) * 4u;
    const int step = std::max(1, fh / 360);

    auto region_luma_fractions = [&](int rx0, int ry0, int rx1, int ry1, float& out_white, float& out_dark) {
        rx0 = std::clamp(rx0, 0, fw);
        ry0 = std::clamp(ry0, 0, fh);
        rx1 = std::clamp(rx1, rx0, fw);
        ry1 = std::clamp(ry1, ry0, fh);
        int tot = 0;
        int wht = 0;
        int drk = 0;
        for (int y = ry0; y < ry1; y += step) {
            const uint8_t* row = base + static_cast<size_t>(y) * stride;
            for (int x = rx0; x < rx1; x += step) {
                const size_t o = static_cast<size_t>(x) * 4u;
                const int r = static_cast<int>(row[o + 2]);
                const int g = static_cast<int>(row[o + 1]);
                const int b = static_cast<int>(row[o + 0]);
                if (IsCrispWhitePixel(r, g, b)) ++wht;
                if (std::max({r, g, b}) < 95) ++drk;
                ++tot;
            }
        }
        if (tot > 0) {
            const float inv = 1.0f / static_cast<float>(tot);
            out_white = static_cast<float>(wht) * inv;
            out_dark = static_cast<float>(drk) * inv;
        } else {
            out_white = 0.0f;
            out_dark = 0.0f;
        }
    };

    const int zc_y0 = static_cast<int>(static_cast<float>(fh) * 0.355f);
    const int zc_y1 = static_cast<int>(static_cast<float>(fh) * 0.415f);
    const int zc_core_y0 = static_cast<int>(static_cast<float>(fh) * 0.370f);
    const int zc_core_y1 = static_cast<int>(static_cast<float>(fh) * 0.400f);
    const int zc_above_y0 = static_cast<int>(static_cast<float>(fh) * 0.354f);
    const int zc_above_y1 = static_cast<int>(static_cast<float>(fh) * 0.367f);
    const int top_y0 = static_cast<int>(static_cast<float>(fh) * 0.240f);
    const int top_y1 = static_cast<int>(static_cast<float>(fh) * 0.340f);
    const int grid_y0 = static_cast<int>(static_cast<float>(fh) * 0.430f);
    const int grid_y1 = static_cast<int>(static_cast<float>(fh) * 0.915f);

    const int c_begin = (locked_col >= 0 && locked_col < 4) ? locked_col : 0;
    const int c_end = (locked_col >= 0 && locked_col < 4) ? (locked_col + 1) : 4;

    float best_score = -1e9f;
    for (int c = c_begin; c < c_end; ++c) {
        const int col_x0 = ui_x0 + static_cast<int>(static_cast<float>(ui_w) * kPlayerColX0[c]);
        const int col_x1 = std::min(fw, col_x0 + static_cast<int>(static_cast<float>(ui_w) * kPlayerColW));
        if (col_x1 <= col_x0 + 20) continue;

        // 1. Both [Z] and [C] solid white keycap badges must be present inside the DARK category header bar,
        //    with a clean dark margin immediately above both keycaps. This rejects BOTH closed Shot-1 3D armor
        //    highlights under HDR AND multiplayer teammates overlapped by the wide stratagem tooltip popup!
        const int z_x0 = col_x0 + static_cast<int>(static_cast<float>(ui_w) * 0.022f);
        const int z_x1 = col_x0 + static_cast<int>(static_cast<float>(ui_w) * 0.064f);
        const int c_x0 = col_x0 + static_cast<int>(static_cast<float>(ui_w) * 0.176f);
        const int c_x1 = col_x0 + static_cast<int>(static_cast<float>(ui_w) * 0.218f);
        const int m_x0 = col_x0 + static_cast<int>(static_cast<float>(ui_w) * 0.065f);
        const int m_x1 = col_x0 + static_cast<int>(static_cast<float>(ui_w) * 0.175f);
        float z_wf = 0.0f, z_df = 0.0f;
        float c_wf = 0.0f, c_df = 0.0f;
        float m_wf = 0.0f, m_df = 0.0f;
        region_luma_fractions(z_x0, zc_y0, z_x1, zc_y1, z_wf, z_df);
        region_luma_fractions(c_x0, zc_y0, c_x1, zc_y1, c_wf, c_df);
        region_luma_fractions(m_x0, zc_y0, m_x1, zc_y1, m_wf, m_df);
        (void)m_wf;
        if (z_wf < 0.022f || c_wf < 0.022f || z_wf > 0.65f || c_wf > 0.65f) {
            continue;
        }
        if (z_df < 0.38f || c_df < 0.38f || m_df < 0.52f) {
            continue;
        }

        const int z_core_x0 = col_x0 + static_cast<int>(static_cast<float>(ui_w) * 0.030f);
        const int z_core_x1 = col_x0 + static_cast<int>(static_cast<float>(ui_w) * 0.050f);
        const int c_core_x0 = col_x0 + static_cast<int>(static_cast<float>(ui_w) * 0.188f);
        const int c_core_x1 = col_x0 + static_cast<int>(static_cast<float>(ui_w) * 0.210f);
        float z_core_w = 0.0f, z_core_d = 0.0f;
        float c_core_w = 0.0f, c_core_d = 0.0f;
        region_luma_fractions(z_core_x0, zc_core_y0, z_core_x1, zc_core_y1, z_core_w, z_core_d);
        region_luma_fractions(c_core_x0, zc_core_y0, c_core_x1, zc_core_y1, c_core_w, c_core_d);
        (void)z_core_d;
        (void)c_core_d;
        if (z_core_w < 0.26f || c_core_w < 0.26f) {
            continue;
        }

        const int z_abv_x0 = col_x0 + static_cast<int>(static_cast<float>(ui_w) * 0.024f);
        const int z_abv_x1 = col_x0 + static_cast<int>(static_cast<float>(ui_w) * 0.056f);
        const int c_abv_x0 = col_x0 + static_cast<int>(static_cast<float>(ui_w) * 0.184f);
        const int c_abv_x1 = col_x0 + static_cast<int>(static_cast<float>(ui_w) * 0.216f);
        float z_above_w = 0.0f, z_above_d = 0.0f;
        float c_above_w = 0.0f, c_above_d = 0.0f;
        region_luma_fractions(z_abv_x0, zc_above_y0, z_abv_x1, zc_above_y1, z_above_w, z_above_d);
        region_luma_fractions(c_abv_x0, zc_above_y0, c_abv_x1, zc_above_y1, c_above_w, c_above_d);
        (void)z_above_d;
        (void)c_above_d;
        if (z_above_w > 0.14f || c_above_w > 0.14f) {
            continue;
        }

        // 2. Colored stratagem icon glyphs must be present inside the 4-column grid area.
        const int gx0 = std::clamp(col_x0 + static_cast<int>(static_cast<float>(ui_w) * 0.020f), 0, fw);
        const int gx1 = std::clamp(col_x0 + static_cast<int>(static_cast<float>(ui_w) * 0.218f), gx0, fw);
        const int gstep = std::max(2, fh / 280);
        int gtot = 0, gred = 0, gblue = 0, ggreen = 0;
        for (int y = grid_y0; y < grid_y1; y += gstep) {
            const uint8_t* row = base + static_cast<size_t>(y) * stride;
            for (int x = gx0; x < gx1; x += gstep) {
                const size_t o = static_cast<size_t>(x) * 4u;
                const int cls = ClassifyStratagemChromaPixel(
                    static_cast<int>(row[o + 2]),
                    static_cast<int>(row[o + 1]),
                    static_cast<int>(row[o + 0]));
                if (cls == 1) ++gred;
                else if (cls == 2) ++gblue;
                else if (cls == 3) ++ggreen;
                ++gtot;
            }
        }
        if (gtot <= 0) continue;
        const float rf = static_cast<float>(gred) / static_cast<float>(gtot);
        const float bf = static_cast<float>(gblue) / static_cast<float>(gtot);
        const float gf = static_cast<float>(ggreen) / static_cast<float>(gtot);
        const float total_chroma = rf + bf + gf;
        if (total_chroma < 0.010f) continue;

        // 3. Top loadout slot strip (dark boxes + thin yellow dotted outline; cap yellow so giant capes don't win).
        int ty_cnt = 0;
        int td_cnt = 0;
        int ty_tot = 0;
        const int tx1 = std::min(fw, col_x0 + static_cast<int>(static_cast<float>(ui_w) * 0.205f));
        for (int y = top_y0; y < top_y1; y += step) {
            const uint8_t* row = base + static_cast<size_t>(y) * stride;
            for (int x = col_x0; x < tx1; x += step) {
                const size_t o = static_cast<size_t>(x) * 4u;
                const int r = static_cast<int>(row[o + 2]);
                const int g = static_cast<int>(row[o + 1]);
                const int b = static_cast<int>(row[o + 0]);
                if (IsYellowHighlightPixel(r, g, b)) ++ty_cnt;
                if (std::max({r, g, b}) < 95) ++td_cnt;
                ++ty_tot;
            }
        }
        const float top_yellow_frac = (ty_tot > 0) ? (static_cast<float>(ty_cnt) / static_cast<float>(ty_tot)) : 0.0f;
        const float top_dark_frac = (ty_tot > 0) ? (static_cast<float>(td_cnt) / static_cast<float>(ty_tot)) : 0.0f;

        const float score = std::min(z_core_w, c_core_w) * 12.0f +
                            m_df * 4.0f +
                            top_dark_frac * 4.0f +
                            std::min(total_chroma, 0.25f) * 6.0f +
                            std::min(top_yellow_frac, 0.08f) * 15.0f -
                            (z_above_w + c_above_w) * 10.0f;
        if (score > best_score) {
            best_score = score;
            out.open = true;
            out.player_col = c;
            out.grid_roi = RectI{gx0, grid_y0, std::max(1, gx1 - gx0), std::max(1, grid_y1 - grid_y0), fw, fh};
            out.top_slots_roi = RectI{col_x0, top_y0, std::max(1, tx1 - col_x0), std::max(1, top_y1 - top_y0), fw, fh};
            out.hover_pt = POINT{
                out.grid_roi.x + out.grid_roi.w / 2,
                out.grid_roi.y + (out.grid_roi.h * 52) / 100,
            };
            out.btn_z_pt = POINT{
                col_x0 + static_cast<int>(static_cast<float>(ui_w) * 0.041f),
                static_cast<int>(static_cast<float>(fh) * 0.386f),
            };
            out.btn_c_pt = POINT{
                col_x0 + static_cast<int>(static_cast<float>(ui_w) * 0.198f),
                static_cast<int>(static_cast<float>(fh) * 0.386f),
            };
            out.red_frac = rf;
            out.blue_frac = bf;
            out.green_frac = gf;
            if (rf >= bf && rf >= gf && rf >= 0.008f) out.dominant_category = 0;
            else if (bf >= rf && bf >= gf && bf >= 0.008f) out.dominant_category = 1;
            else if (gf >= rf && gf >= bf && gf >= 0.008f) out.dominant_category = 2;
            else out.dominant_category = -1;
        }
    }

    return out;
}

namespace {

LoadoutSlotsSnapshot InspectPlayerLoadoutSlotsWithCache(const BgraImage& frame,
                                                        int player_col,
                                                        bool top_slots,
                                                        const LoadoutRecognizer& rec,
                                                        const StratagemDatabase& db,
                                                        EdgeBankCache* shared_edge_bank) {
    LoadoutSlotsSnapshot snap{};
    if (frame.Empty() || player_col < 0 || player_col >= 4) return snap;
    snap.player_col = player_col;
    snap.slot_rects = ComputePlayerSlotRects(frame.width, frame.height, player_col, top_slots);
    snap.active_slot_idx = DetectActiveSlotYellowRing(frame, snap.slot_rects);

    EdgeBankCache local_edge_bank;
    EdgeBankCache& active_edge_bank = shared_edge_bank ? *shared_edge_bank : local_edge_bank;

    std::array<float, 32 * 32 * 3> sf{};
    for (int s = 0; s < 4; ++s) {
        const size_t si = static_cast<size_t>(s);
        const RectI& r = snap.slot_rects[si];
        if (!r.Valid()) {
            snap.is_empty[si] = true;
            continue;
        }

        // Check inner 76% of the slot box for empty flat-grey contrast, and 92% box for chroma
        // (preserving colored icon frames near the outer border while excluding the external yellow selection ring).
        const int inner_pad = std::max(2, r.w / 8);
        const int ix = r.x + inner_pad;
        const int iy = r.y + inner_pad;
        const int isz = std::max(10, r.w - 2 * inner_pad);
        const int chroma_pad = std::max(1, r.w / 24);
        const PatchChroma ch = MeasurePatchChroma(
            frame, r.x + chroma_pad, r.y + chroma_pad, std::max(10, r.w - 2 * chroma_pad));
        const float max_chroma = std::max({ch.red_frac, ch.blue_frac, ch.green_frac});
        if (!HasCoarsePatchContrast(frame, ix, iy, isz) && max_chroma < 0.04f) {
            snap.is_empty[si] = true;
            continue;
        }

        // Determine dominant stratagem color bucket of this slot.
        StratagemColor slot_color = StratagemColor::Yellow;
        if (ChromaMatchesStratagemColor(ch, StratagemColor::Red)) slot_color = StratagemColor::Red;
        else if (ChromaMatchesStratagemColor(ch, StratagemColor::Blue)) slot_color = StratagemColor::Blue;
        else if (ChromaMatchesStratagemColor(ch, StratagemColor::Green)) slot_color = StratagemColor::Green;

        // Test full slot box + 90% tight crop + 80% inner crop for best RGB & Sobel edge alignment.
        const int pad90 = std::max(1, r.w / 20);
        const int pad80 = std::max(2, r.w / 10);
        const int crops[3][3] = {
            {r.x, r.y, r.w},
            {r.x + pad90, r.y + pad90, std::max(12, r.w - 2 * pad90)},
            {r.x + pad80, r.y + pad80, std::max(12, r.w - 2 * pad80)},
        };

        std::string best_rgb_id;
        float best_rgb_sc = -1.0f;
        for (int ci = 0; ci < 3; ++ci) {
            if (!LoadoutRecognizer::BuildFeatureFromRoi(frame, crops[ci][0], crops[ci][1], crops[ci][2], crops[ci][2], sf)) {
                continue;
            }
            float sc = -1.0f;
            const std::string id = rec.FindBestMatchFromFeature(sf, db, true, sc);
            if (sc > best_rgb_sc) {
                best_rgb_sc = sc;
                best_rgb_id = id;
            }
        }

        // Build Sobel edge descriptors across the 3 crop scales and +-3% offsets, then score against same-color bank.
        const auto& ebank = active_edge_bank.Get(slot_color, rec, db);
        if (!ebank.empty()) {
            std::vector<std::array<float, 30 * 30 * 2>> patch_edges;
            patch_edges.reserve(15);
            for (int ci = 0; ci < 3; ++ci) {
                const int cx = crops[ci][0];
                const int cy = crops[ci][1];
                const int csz = crops[ci][2];
                const int step_px = std::max(1, csz / 26);
                const int offs[5][2] = {{0, 0}, {-step_px, 0}, {step_px, 0}, {0, -step_px}, {0, step_px}};
                for (int oi = 0; oi < 5; ++oi) {
                    const int rx = cx + offs[oi][0];
                    const int ry = cy + offs[oi][1];
                    if (rx < 0 || ry < 0 || rx + csz > frame.width || ry + csz > frame.height) continue;
                    std::array<float, 30 * 30 * 2> pe{};
                    if (BuildEdgeFeatureFromRoi(frame, rx, ry, csz, csz, pe)) {
                        patch_edges.push_back(pe);
                    }
                }
            }

            if (!patch_edges.empty()) {
                std::string best_edge_id;
                float best_edge_sc = -1.0f;
                float second_edge_sc = -1.0f;
                std::vector<std::pair<std::string, float>> per_id;
                per_id.reserve(40);
                for (const auto& item : ebank) {
                    float best_for_tpl = -1.0f;
                    for (const auto& pe : patch_edges) {
                        const float es = DotEdgeFeatures(pe, item.ef);
                        if (es > best_for_tpl) best_for_tpl = es;
                    }
                    bool found = false;
                    for (auto& kv : per_id) {
                        if (kv.first == item.id) {
                            if (best_for_tpl > kv.second) kv.second = best_for_tpl;
                            found = true;
                            break;
                        }
                    }
                    if (!found) {
                        per_id.emplace_back(item.id, best_for_tpl);
                    }
                }
                for (const auto& kv : per_id) {
                    if (kv.second > best_edge_sc) {
                        second_edge_sc = best_edge_sc;
                        best_edge_sc = kv.second;
                        best_edge_id = kv.first;
                    } else if (kv.second > second_edge_sc) {
                        second_edge_sc = kv.second;
                    }
                }

                const float edge_gap = best_edge_sc - second_edge_sc;
                const bool edge_clear = !best_edge_id.empty() && best_edge_sc >= 0.60f && edge_gap >= 0.05f;
                const bool dual_agree = !best_edge_id.empty() && best_edge_id == best_rgb_id &&
                                        best_rgb_sc >= 0.65f && best_edge_sc >= 0.52f;
                if (edge_clear || dual_agree) {
                    const StratagemEntry* entry = db.FindById(best_edge_id);
                    const StratagemColor expected_col = entry ? entry->color : StratagemColor::Yellow;
                    if (expected_col == StratagemColor::Yellow || ChromaMatchesStratagemColor(ch, expected_col)) {
                        snap.slot_ids[si] = best_edge_id;
                        continue;
                    }
                }
            }
        } else if (!best_rgb_id.empty() && best_rgb_sc >= 0.68f) {
            const StratagemEntry* entry = db.FindById(best_rgb_id);
            const StratagemColor expected_col = entry ? entry->color : StratagemColor::Yellow;
            if (expected_col == StratagemColor::Yellow || ChromaMatchesStratagemColor(ch, expected_col)) {
                snap.slot_ids[si] = best_rgb_id;
                continue;
            }
        }

        // If neither chroma nor a valid icon matched and contrast is modest, treat as empty slot.
        if (max_chroma < 0.03f && best_rgb_sc < 0.50f) {
            snap.is_empty[si] = true;
        }
    }
    return snap;
}

}  // namespace

LoadoutSlotsSnapshot LoadoutAutoEquipper::InspectPlayerLoadoutSlots(const BgraImage& frame,
                                                                    int player_col,
                                                                    bool top_slots,
                                                                    const LoadoutRecognizer& rec,
                                                                    const StratagemDatabase& db) {
    return InspectPlayerLoadoutSlotsWithCache(frame, player_col, top_slots, rec, db, nullptr);
}

int LoadoutAutoEquipper::ChooseClosedSlotToReplace(const LoadoutSlotsSnapshot& snap,
                                                   const std::unordered_set<std::string>& desired_ids,
                                                   const std::array<bool, 4>& protected_slots) {
    if (desired_ids.empty()) return -2;

    // Check if EVERY desired stratagem is already equipped across the 4 slots.
    size_t matched_desired = 0;
    std::unordered_set<std::string> seen_desired;
    for (int s = 0; s < 4; ++s) {
        const std::string& id = snap.slot_ids[static_cast<size_t>(s)];
        if (!id.empty() && desired_ids.count(id) > 0 && seen_desired.insert(id).second) {
            ++matched_desired;
        }
    }
    if (matched_desired >= desired_ids.size()) {
        return -2;
    }

    // Priority 1: Pick the first EMPTY unprotected slot (keeps HD2's picker open for consecutive empty slots!).
    for (int s = 0; s < 4; ++s) {
        const size_t si = static_cast<size_t>(s);
        if (snap.slot_rects[si].Valid() && snap.is_empty[si] && !protected_slots[si]) {
            return s;
        }
    }

    // Priority 2: Pick the first UNWANTED unprotected filled slot (for ABCD -> EBGF slot-by-slot replacement).
    for (int s = 0; s < 4; ++s) {
        const size_t si = static_cast<size_t>(s);
        if (!snap.slot_rects[si].Valid() || protected_slots[si]) continue;
        const std::string& id = snap.slot_ids[si];
        if (id.empty() || desired_ids.count(id) == 0) {
            return s;
        }
    }

    // Priority 3: Fallback ignoring protected_slots (if every slot was marked protected yet a desired item is missing).
    for (int s = 0; s < 4; ++s) {
        const size_t si = static_cast<size_t>(s);
        if (!snap.slot_rects[si].Valid()) continue;
        const std::string& id = snap.slot_ids[si];
        if (id.empty() || desired_ids.count(id) == 0) {
            return s;
        }
    }
    return -1;
}

int LoadoutAutoEquipper::LocateAnyTargetInFrame(const BgraImage& frame,
                                                const std::vector<std::string>& target_ids,
                                                const LoadoutRecognizer& rec,
                                                const StratagemDatabase& db,
                                                const RectI& search_roi,
                                                const RectI& exclude_rect,
                                                int hint_icon_size,
                                                IconMatchLocation& out_loc,
                                                float min_score) {
    return LocateAnyTargetInFrameImpl(
        frame, target_ids, rec, db, search_roi, exclude_rect, hint_icon_size, out_loc, min_score, nullptr);
}

IconMatchLocation LoadoutAutoEquipper::LocateIconInFrame(const BgraImage& frame,
                                                         const std::string& stratagem_id,
                                                         const LoadoutRecognizer& rec,
                                                         const StratagemDatabase& db,
                                                         const RectI& search_roi,
                                                         const RectI& exclude_rect,
                                                         int hint_icon_size,
                                                         float min_score) {
    IconMatchLocation loc{};
    if (frame.Empty() || stratagem_id.empty()) return loc;
    const std::vector<std::string> single_target{stratagem_id};
    LocateAnyTargetInFrameImpl(
        frame, single_target, rec, db, search_roi, exclude_rect, hint_icon_size, loc, min_score, nullptr);
    return loc;
}

AutoEquipResult LoadoutAutoEquipper::Run(
    FastScreenCapturer& capturer,
    const AutoEquipRequest& req,
    const std::atomic<bool>& cancel_flag,
    std::function<void(int step_done, int total_steps, const std::string& status_msg)> on_progress) {
    AutoEquipResult res{};
    const bool en = IsEnglish(req.language);
    const auto run_started = std::chrono::steady_clock::now();

    auto trace = [&](const std::string& line) {
        if (res.trace_lines.size() < 48u) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - run_started).count();
            res.trace_lines.push_back(line + " elapsed=" + std::to_string(elapsed) + "ms");
        }
    };

    if (!req.db || !req.loadout_rec) {
        res.message = en ? "Internal error: stratagem database or icon recognizer is unavailable."
                         : "内部错误：战备数据库或图标识别器未初始化。";
        return res;
    }

    const StratagemDatabase& db = *req.db;
    const LoadoutRecognizer& rec = *req.loadout_rec;
    const int step_delay_ms = std::clamp(req.step_delay_ms, 50, 2000);

    auto display_name = [&](const std::string& id) -> std::string {
        const StratagemEntry* entry = db.FindById(id);
        return entry ? entry->DisplayName(req.language) : id;
    };

    // Step 0: Collect unique non-empty targets and verify cached templates exist.
    struct TargetSlot {
        int slot_idx = 0;
        std::string id;
        int cat_idx = -1;
    };
    std::vector<TargetSlot> targets;
    targets.reserve(4);
    std::unordered_set<std::string> seen_ids;
    for (int s = 0; s < 4; ++s) {
        const std::string& id = req.target_slots[static_cast<size_t>(s)];
        if (id.empty()) continue;
        if (!seen_ids.insert(id).second) continue;
        const StratagemEntry* e = db.FindById(id);
        targets.push_back(TargetSlot{s, id, e ? ColorToCategoryIndex(e->color) : -1});
    }
    // Always order targets strictly along HD2's top-to-bottom picker layout: Red (0) -> Blue (1) -> Green (2),
    // preserving the preset's slot order within each color category.
    std::stable_sort(targets.begin(), targets.end(), [](const TargetSlot& a, const TargetSlot& b) {
        const int ra = (a.cat_idx >= 0) ? a.cat_idx : 3;
        const int rb = (b.cat_idx >= 0) ? b.cat_idx : 3;
        return ra < rb;
    });
    res.target_count = static_cast<int>(targets.size());

    if (targets.empty()) {
        res.message = en
            ? "No target loadout stratagems configured. Please select 1-4 stratagems in your preset first."
            : "当前配装预设为空，请先在「空投舱自动配装」页签中挑选 1~4 个战备。";
        return res;
    }

    std::vector<std::string> missing_names;
    std::array<std::array<float, 32 * 32 * 3>, 2> tmp_feats{};
    for (const auto& t : targets) {
        if (rec.GetIconFeatures(t.id, tmp_feats) <= 0) {
            missing_names.push_back(display_name(t.id));
        }
    }
    if (!missing_names.empty()) {
        std::string name_list;
        const size_t shown = std::min<size_t>(3u, missing_names.size());
        for (size_t i = 0; i < shown; ++i) {
            if (i > 0) name_list += en ? ", " : "、";
            name_list += missing_names[i];
        }
        if (missing_names.size() > 3u) {
            const size_t more = missing_names.size() - 3u;
            name_list += en ? (" (and " + std::to_string(more) + " more)")
                            : (" 等共 " + std::to_string(missing_names.size()) + " 项");
        }
        res.message = en
            ? ("Missing local icons for target stratagems: " + name_list +
               ". Please click \"Fetch Missing Wiki Icons\" first before running auto-equip.")
            : ("以下目标战备缺少本地图标：" + name_list +
               "。请先点击「拉取缺失 Wiki 图标」后再执行自动装备。");
        return res;
    }

    AutomationGuard guard{cancel_flag, req.only_in_game, req.cancel_source};
    if (guard.CheckAbort()) {
        res.cancelled = true;
        res.message = FormatAbortMessage(guard.abort_reason, res, en);
        return res;
    }

    HWND effective_wnd = req.target_wnd;
    if (!effective_wnd || !::IsWindow(effective_wnd)) {
        HWND fg_wnd = nullptr;
        if (InputEngine::IsForegroundHelldivers2(&fg_wnd) && fg_wnd) {
            effective_wnd = fg_wnd;
        }
    }

    // Keep full-frame GDI/DXGI capture buffers alive across all scroll/verify frames in this run,
    // and deterministically release them on every exit path (success, cancel, or early error).
    struct CapturerBufferGuard {
        FastScreenCapturer& cap;
        ~CapturerBufferGuard() {
            cap.ReleaseCaptureSession();
            cap.ReleaseGdiCache();
        }
    } cap_buffer_guard{capturer};

    // Build per-color template Sobel edge banks at most ONCE per Auto-Equip run.
    EdgeBankCache run_edge_bank;

    auto capture_frame = [&](BgraImage& out_img, int& out_cli_x, int& out_cli_y, std::string& out_err) -> bool {
        if (guard.CheckAbort()) return false;
        ResolveCaptureOrigin(effective_wnd, out_cli_x, out_cli_y);
        CaptureFrameResult cap = capturer.CaptureFullFrame(effective_wnd, req.backend, /*keep_buffer=*/true);
        if (!cap.ok || cap.image.Empty()) {
            out_err = cap.error;
            return false;
        }
        out_img = std::move(cap.image);
        return true;
    };

    // Keep the small probe DIB separate so an extra check never evicts the full 4K buffer.
    FastScreenCapturer panel_probe;
    int cli_x = 0, cli_y = 0;
    std::string last_cap_err;
    auto capture_settled = [&](const BgraImage& before, BgraImage& after, const RectI& roi,
                               int col, int wait_ms, bool slot_click) {
        using namespace std::chrono;
        const auto deadline = steady_clock::now() + milliseconds(wait_ms);
        if (req.backend == CaptureBackend::GdiSafe && step_delay_ms <= 180 && wait_ms >= 180 && roi.Valid()) {
            if (!guard.SleepInterruptible(wait_ms / 2 - 10)) return false;
            const BgraImage probe = panel_probe.CaptureGdiRegion(effective_wnd, roi);
            if (!probe.Empty() && steady_clock::now() + milliseconds(55) < deadline) {
                if (!guard.SleepInterruptible(40)) return false;
                std::string error;
                if (capture_frame(after, cli_x, cli_y, error) && PanelHasSettled(before, probe, after, roi, slot_click) &&
                    DetectPickerLayout(after, col).open) {
                    trace("AutoEquip panel stable, normal wait=" + std::to_string(wait_ms) + "ms");
                    return !guard.CheckAbort();
                }
            }
        }
        const auto remaining = std::chrono::ceil<milliseconds>(deadline - steady_clock::now()).count();
        if (!guard.SleepInterruptible(static_cast<int>(remaining))) return false;
        return capture_frame(after, cli_x, cli_y, last_cap_err);
    };

    auto capture_open_picker = [&](BgraImage& image, int col, int wait_ms) {
        const auto slots = ComputePlayerSlotRects(image.width, image.height, col, true);
        RectI strip = slots.front();
        if (strip.Valid() && slots.back().Valid()) strip.w = slots.back().x + slots.back().w - strip.x;
        const auto before = std::move(image);
        return capture_settled(before, image, strip, col, wait_ms, false);
    };

    const int total_steps = static_cast<int>(targets.size());
    if (on_progress) {
        on_progress(0, total_steps, en ? "Detecting Hellpod stratagem picker..." : "正在定位空投舱战备选择列表...");
    }

    // Step 1: Capture initial frame and detect whether the Stratagem Picker is already open (or open it from Shot 1).
    BgraImage frame;
    if (!capture_frame(frame, cli_x, cli_y, last_cap_err)) {
        if (guard.Aborted()) {
            res.cancelled = true;
            res.message = FormatAbortMessage(guard.abort_reason, res, en);
        } else {
            res.message = en
                ? ("Failed to capture game screen: " + (last_cap_err.empty() ? std::string("unknown error") : last_cap_err))
                : ("截取游戏画面失败：" + (last_cap_err.empty() ? std::string("未知错误") : last_cap_err));
        }
        return res;
    }

    std::unordered_set<std::string> desired_ids;
    desired_ids.reserve(targets.size());
    for (const auto& t : targets) desired_ids.insert(t.id);

    HellpodPickerLayout layout = DetectPickerLayout(frame);
    ScrollState scroll_state{};
    // Seed and clamp picker icon size strictly to the real HD2 picker glyph band (~4.7% of screen height,
    // clamped within [4.1%, 5.5%] H) so sub-patch corners can never poison subsequent scans.
    const int min_picker_sz = std::max(20, static_cast<int>(std::lround(static_cast<float>(frame.height) * 0.041f)));
    const int max_picker_sz = std::max(min_picker_sz + 4, static_cast<int>(std::lround(static_cast<float>(frame.height) * 0.055f)));
    int hint_icon_size = std::clamp(
        static_cast<int>(std::lround(static_cast<float>(frame.height) * 0.047f)),
        min_picker_sz, max_picker_sz);

    DebugCaptureWriter dbg{
        req.save_debug_captures && !req.debug_capture_dir.empty(),
        req.debug_capture_dir,
        req.enqueue_debug_capture,
    };

    {
        char buf[160]{};
        std::snprintf(buf, sizeof(buf),
                      "AutoEquip init: frame=%dx%d origin=(%d,%d) picker_open=%d col=P%d cat=%d",
                      frame.width, frame.height, cli_x, cli_y,
                      layout.open ? 1 : 0, layout.player_col + 1, layout.dominant_category);
        trace(buf);
    }

    auto extract_ids_from = [](const std::vector<TargetSlot>& list) -> std::vector<std::string> {
        std::vector<std::string> ids;
        ids.reserve(list.size());
        for (const auto& t : list) ids.push_back(t.id);
        return ids;
    };

    if (dbg.enabled) {
        dbg.Save(frame, "init", layout, hint_icon_size, scroll_state, 0.0f, extract_ids_from(targets), {});
    }

    // Track which of the 4 loadout slots (0..3) are already protected (holding a desired stratagem) and which slot
    // is currently open in the picker so ABCD -> EBGF slot-by-slot replacement never overwrites a desired/equipped slot!
    std::array<bool, 4> protected_slots{false, false, false, false};
    int current_open_slot_idx = -1;

    // If picker is closed (pre-picker loadout screen, Shot 1), dynamically find the user's slot and click it open.
    if (!layout.open) {
        POINT slot_pt{};
        int closed_col = -1;
        int chosen_slot = -1;
        LoadoutSlotsSnapshot closed_snap{};
        bool all_equipped_closed = false;
        RectI cal_anchor{};
        bool cal_now = false;
        if (FindClosedSlotToClick(frame, -1, protected_slots, rec, db, req.language, desired_ids,
                                  slot_pt, closed_col, chosen_slot, closed_snap, all_equipped_closed,
                                  cal_anchor, cal_now)) {
            if (cal_anchor.Valid()) {
                res.anchor_rect = cal_anchor;
                res.calibrated_now = cal_now;
            }
            if (all_equipped_closed) {
                res.skipped_already_equipped = res.target_count;
                res.ok = true;
                trace("AutoEquip closed screen already has all desired stratagems: " + FormatSlotsSummary(closed_snap));
                if (on_progress) {
                    on_progress(total_steps, total_steps,
                                en ? "All target stratagems are already equipped."
                                   : "所有目标战备均已装备。");
                }
                res.message = en
                    ? ("All target stratagems are already equipped (" +
                       std::to_string(res.skipped_already_equipped) + " skipped)")
                    : ("目标战备已全部装备完毕（跳过 " +
                       std::to_string(res.skipped_already_equipped) + " 项）");
                return res;
            }
            if (on_progress) {
                on_progress(0, total_steps,
                            en ? "Opening stratagem picker slot..." : "正在点击空投舱战备槽位打开选择列表...");
            }
            char buf[256]{};
            std::snprintf(buf, sizeof(buf), "AutoEquip open-slot click: col=P%d slot=#%d slots=%s pt=(%d,%d)",
                          closed_col + 1, chosen_slot + 1, FormatSlotsSummary(closed_snap).c_str(),
                          static_cast<int>(slot_pt.x), static_cast<int>(slot_pt.y));
            trace(buf);

            for (int open_try = 0; open_try < 2 && !layout.open; ++open_try) {
                if (open_try > 0) {
                    trace("AutoEquip open-slot click did not expand picker on try 1 -> retrying");
                    // Nudge cursor slightly off & back onto the slot so HD2 refreshes hover focus cleanly.
                    if (!guard.MoveMouseAbs(cli_x + static_cast<int>(slot_pt.x) + 18,
                                            cli_y + static_cast<int>(slot_pt.y) - 18) ||
                        !guard.SleepInterruptible(35)) {
                        res.cancelled = guard.Aborted();
                        res.message = FormatAbortMessage(guard.abort_reason, res, en);
                        return res;
                    }
                }
                const int hover_ms = (open_try == 0) ? 75 : 105;
                const int hold_ms = (open_try == 0) ? 50 : 60;
                if (!guard.ClickAbs(cli_x + static_cast<int>(slot_pt.x), cli_y + static_cast<int>(slot_pt.y),
                                    hover_ms, hold_ms)) {
                    if (guard.Aborted()) {
                        res.cancelled = true;
                        res.message = FormatAbortMessage(guard.abort_reason, res, en);
                    }
                    return res;
                }
                if (!capture_open_picker(frame, closed_col, step_delay_ms + (open_try == 0 ? 150 : 210))) {
                    res.cancelled = guard.Aborted();
                    res.message = res.cancelled
                        ? FormatAbortMessage(guard.abort_reason, res, en)
                        : (en ? "Failed to capture after opening slot." : "打开槽位后截屏失败。");
                    return res;
                }
                layout = DetectPickerLayout(frame, closed_col);
                if (layout.open) {
                    current_open_slot_idx = chosen_slot;
                }
            }
            if (dbg.enabled) {
                dbg.Save(frame, "after_open", layout, hint_icon_size, scroll_state, 0.0f, extract_ids_from(targets), {});
            }
        }
    }

    if (!layout.open) {
        trace("AutoEquip abort: picker did not open after initial detection");
        res.ok = false;
        res.failed_count = res.target_count;
        res.message = en
            ? "Could not detect the Stratagem Picker list. Please click an empty loadout slot to open the stratagem list, then press the auto-equip hotkey."
            : "未检测到已打开的战备选择列表。请先在空投舱界面点击一个空战备槽进入战备列表，再按自动配装热键。";
        return res;
    }

    // Lock the active player's column for the remainder of the run so a teammate overlapped by the wide tooltip
    // popup can NEVER hijack grid_roi / hover_pt mid-run!
    const int locked_col = layout.player_col;

    {
        char buf[192]{};
        std::snprintf(buf, sizeof(buf),
                      "AutoEquip picker ready: col=P%d grid=(%d,%d,%dx%d) hover=(%d,%d) cat=%d",
                      layout.player_col + 1,
                      layout.grid_roi.x, layout.grid_roi.y, layout.grid_roi.w, layout.grid_roi.h,
                      static_cast<int>(layout.hover_pt.x), static_cast<int>(layout.hover_pt.y),
                      layout.dominant_category);
        trace(buf);
    }

    // Inspect the 4 top slots inside the locked player column using exact geometry + Sobel edge verification.
    const LoadoutSlotsSnapshot top_snap =
        InspectPlayerLoadoutSlotsWithCache(frame, locked_col, true, rec, db, &run_edge_bank);
    if (current_open_slot_idx < 0) {
        current_open_slot_idx = top_snap.active_slot_idx;
    }
    trace("AutoEquip top slots: active=#" + std::to_string(current_open_slot_idx + 1) +
          " " + FormatSlotsSummary(top_snap));

    std::unordered_set<std::string> already_equipped_ids;
    for (int s = 0; s < 4; ++s) {
        const std::string& sid = top_snap.slot_ids[static_cast<size_t>(s)];
        if (!sid.empty() && desired_ids.count(sid) > 0) {
            already_equipped_ids.insert(sid);
            protected_slots[static_cast<size_t>(s)] = true;
        }
    }

    // If not all desired stratagems are equipped yet AND the user accidentally opened the picker on a slot that
    // already holds a desired stratagem, clicking a new item will overwrite that slot -> keep that item in
    // `remaining` so it gets cleanly re-equipped into an unwanted slot on the next reopen!
    if (already_equipped_ids.size() < desired_ids.size() &&
        current_open_slot_idx >= 0 && current_open_slot_idx < 4) {
        const std::string& active_id = top_snap.slot_ids[static_cast<size_t>(current_open_slot_idx)];
        if (!active_id.empty() && desired_ids.count(active_id) > 0) {
            already_equipped_ids.erase(active_id);
            protected_slots[static_cast<size_t>(current_open_slot_idx)] = false;
            trace("AutoEquip active slot #" + std::to_string(current_open_slot_idx + 1) +
                  " holds desired " + active_id + " -> will re-equip after slot swap");
        }
    }

    std::vector<TargetSlot> remaining;
    remaining.reserve(targets.size());
    for (const auto& t : targets) {
        if (already_equipped_ids.count(t.id) > 0) {
            ++res.skipped_already_equipped;
            trace("AutoEquip skip already equipped: " + t.id);
        } else {
            remaining.push_back(t);
        }
    }

    if (remaining.empty()) {
        if (on_progress) {
            on_progress(total_steps, total_steps,
                        en ? "All target stratagems are already equipped."
                           : "所有目标战备均已装备。");
        }
        res.ok = true;
        res.message = en
            ? ("All target stratagems are already equipped (" +
               std::to_string(res.skipped_already_equipped) + " skipped)")
            : ("目标战备已全部装备完毕（跳过 " +
               std::to_string(res.skipped_already_equipped) + " 项）");
        return res;
    }

    // Step 2: Single-pass multi-target scan + verified click equip + category-aware deep scroll sweep.
    constexpr int kMaxReopenAttempts = 6;
    int step_done = res.skipped_already_equipped;
    int click_seq = 0;
    int reopen_attempts = 0;
    bool saved_scroll1_dbg = false;
    bool saved_scroll_rev_dbg = false;

    auto reopen_picker_if_closed = [&](bool& out_all_done) -> bool {
        out_all_done = false;
        if (layout.open) return true;
        // Let the picker slide-down animation settle completely before reading the 4 bottom slots on Shot 1.
        if (!guard.SleepInterruptible(100)) return false;
        std::string cap_err;
        if (!capture_frame(frame, cli_x, cli_y, cap_err)) {
            if (!cap_err.empty()) last_cap_err = cap_err;
            return false;
        }
        // Re-check in case the picker was actually still open.
        const HellpodPickerLayout recheck = DetectPickerLayout(frame, locked_col);
        if (recheck.open) {
            layout = recheck;
            current_open_slot_idx = DetectActiveSlotYellowRing(
                frame, ComputePlayerSlotRects(frame.width, frame.height, locked_col, true));
            return true;
        }

        POINT slot_pt{};
        int col = -1;
        int chosen_slot = -1;
        LoadoutSlotsSnapshot closed_snap{};
        bool all_eq = false;
        RectI tmp_anchor{};
        bool tmp_cal = false;
        if (!FindClosedSlotToClick(frame, locked_col, protected_slots, rec, db, req.language, desired_ids,
                                   slot_pt, col, chosen_slot, closed_snap, all_eq, tmp_anchor, tmp_cal)) {
            return false;
        }
        if (all_eq) {
            out_all_done = true;
            trace("AutoEquip reopen check: all desired stratagems already equipped " + FormatSlotsSummary(closed_snap));
            return true;
        }
        {
            char rbuf[256]{};
            std::snprintf(rbuf, sizeof(rbuf), "AutoEquip reopen slot=#%d slots=%s pt=(%d,%d)",
                          chosen_slot + 1, FormatSlotsSummary(closed_snap).c_str(),
                          static_cast<int>(slot_pt.x), static_cast<int>(slot_pt.y));
            trace(rbuf);
        }
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (!guard.ClickAbs(cli_x + static_cast<int>(slot_pt.x), cli_y + static_cast<int>(slot_pt.y), 65, 45)) {
                return false;
            }
            if (!capture_open_picker(frame, locked_col, step_delay_ms + 140)) return false;
            layout = DetectPickerLayout(frame, locked_col);
            if (layout.open) {
                current_open_slot_idx = chosen_slot;
                return true;
            }
            if (attempt == 0 && !guard.SleepInterruptible(80)) return false;
        }
        return false;
    };

    auto equip_matched_target = [&](int matched_idx, const IconMatchLocation& match_loc) -> bool {
        const TargetSlot matched = remaining[static_cast<size_t>(matched_idx)];
        const std::string name = display_name(matched.id);
        ++click_seq;

        const int clamped_sz = std::clamp(match_loc.size, min_picker_sz, max_picker_sz);
        hint_icon_size = std::clamp((hint_icon_size + clamped_sz + 1) / 2, min_picker_sz, max_picker_sz);
        const int target_fx = match_loc.x + match_loc.size / 2;
        const int target_fy = match_loc.y + match_loc.size / 2;

        if (on_progress) {
            on_progress(step_done, total_steps,
                        en ? ("Equipping (" + std::to_string(step_done + 1) + "/" +
                              std::to_string(total_steps) + "): " + name)
                           : ("正在装备 (" + std::to_string(step_done + 1) + "/" +
                              std::to_string(total_steps) + ")：" + name));
        }

        scroll_state.hover_settled = false;
        if (!guard.ClickAbs(cli_x + target_fx, cli_y + target_fy, 65, 45)) return false;
        const BgraImage pre_click_frame = std::move(frame);
        if (!capture_settled(pre_click_frame, frame, layout.top_slots_roi, locked_col,
                             std::max(step_delay_ms, 180), true)) return false;

        std::string cap_err;

        float top_mad = ComputeRoiMad(pre_click_frame, frame, layout.top_slots_roi);
        HellpodPickerLayout post_layout = DetectPickerLayout(frame, locked_col);
        // A large jump in top_slots_roi (top_mad >= 32, vs 12..16 for a single slot fill) means HD2 is closing
        // the picker back to Shot 1 (e.g., after filling slot 4 or replacing an already-filled slot).
        if (top_mad >= kPickerClosedTopMad && post_layout.open && remaining.size() > 1u) {
            if (guard.SleepInterruptible(160) && capture_frame(frame, cli_x, cli_y, cap_err)) {
                post_layout = DetectPickerLayout(frame, locked_col);
            }
        }
        bool verified = (!post_layout.open) || (top_mad >= kTopSlotVerifyMad);
        bool retried = false;

        // If picker stayed open and the top 4 loadout slots did not visually change, retry the click once.
        if (!verified) {
            retried = true;
            if (!guard.MoveMouseAbs(cli_x + target_fx + 2, cli_y + target_fy)) return false;
            if (!guard.SleepInterruptible(30)) return false;
            if (!guard.ClickAbs(cli_x + target_fx, cli_y + target_fy, 75, 55)) return false;
            if (!guard.SleepInterruptible(std::max(step_delay_ms, 210))) return false;
            if (!capture_frame(frame, cli_x, cli_y, cap_err)) {
                if (!cap_err.empty()) last_cap_err = cap_err;
                return false;
            }
            top_mad = ComputeRoiMad(pre_click_frame, frame, layout.top_slots_roi);
            post_layout = DetectPickerLayout(frame, locked_col);
            if (top_mad >= kPickerClosedTopMad && post_layout.open && remaining.size() > 1u) {
                if (guard.SleepInterruptible(160) && capture_frame(frame, cli_x, cli_y, cap_err)) {
                    post_layout = DetectPickerLayout(frame, locked_col);
                }
            }
            verified = (!post_layout.open) || (top_mad >= kTopSlotVerifyMad);
        }

        {
            char buf[256]{};
            std::snprintf(buf, sizeof(buf),
                          "AutoEquip click#%d: id=%s sc=%.3f edge=%.3f top1=%d pt=(%d,%d) sz=%d -> top_mad=%.2f open=%d retry=%d ok=%d",
                          click_seq, matched.id.c_str(), match_loc.score, match_loc.edge_score,
                          match_loc.confirmed_top1 ? 1 : 0, target_fx, target_fy, match_loc.size,
                          top_mad, post_layout.open ? 1 : 0, retried ? 1 : 0, verified ? 1 : 0);
            trace(buf);
        }

        if (dbg.enabled) {
            dbg.Save(frame, "click_" + std::to_string(click_seq), layout, hint_icon_size, scroll_state, top_mad,
                     extract_ids_from(remaining), {},
                     nlohmann::json{
                         {"clicked_id", matched.id},
                         {"score", match_loc.score},
                         {"edge_score", match_loc.edge_score},
                         {"confirmed_top1", match_loc.confirmed_top1},
                         {"click_pt", {{"x", target_fx}, {"y", target_fy}}},
                         {"icon_size", match_loc.size},
                         {"top_mad", top_mad},
                         {"retried", retried},
                         {"verified", verified},
                         {"post_picker_open", post_layout.open},
                     });
        }

        remaining.erase(remaining.begin() + static_cast<std::ptrdiff_t>(matched_idx));
        ++step_done;
        if (verified) {
            ++res.equipped_count;
            if (current_open_slot_idx >= 0 && current_open_slot_idx < 4) {
                protected_slots[static_cast<size_t>(current_open_slot_idx)] = true;
            }
            if (on_progress) {
                on_progress(step_done, total_steps, en ? ("Equipped: " + name) : ("已装备：" + name));
            }
        } else {
            ++res.failed_count;
            if (on_progress) {
                on_progress(step_done, total_steps,
                            en ? ("Click did not equip (locked/duplicate?): " + name)
                               : ("点击未生效（可能未解锁或已装备）：" + name));
            }
        }

        if (post_layout.open) {
            layout = post_layout;
            current_open_slot_idx = DetectActiveSlotYellowRing(
                frame, ComputePlayerSlotRects(frame.width, frame.height, locked_col, true));
        } else {
            layout.open = false;
            current_open_slot_idx = -1;
        }
        return true;
    };

    while (!remaining.empty()) {
        if (guard.CheckAbort() || guard.input_blocked) break;

        if (!layout.open) {
            bool all_done_reopen = false;
            if (reopen_attempts >= kMaxReopenAttempts || !reopen_picker_if_closed(all_done_reopen)) {
                trace("AutoEquip stopped: picker closed and could not reopen");
                break;
            }
            if (all_done_reopen) {
                res.skipped_already_equipped += static_cast<int>(remaining.size());
                step_done += static_cast<int>(remaining.size());
                remaining.clear();
                break;
            }
            ++reopen_attempts;
            // Preserve the already-verified scroll strategy & hover point within the same locked player column;
            // only mark hover_settled=false so the next scroll re-hovers cleanly without re-probing all strategies.
            scroll_state.hover_settled = false;
        }

        const std::vector<std::string> rem_ids = extract_ids_from(remaining);

        // 2a. Scan current picker grid ONCE for all remaining targets simultaneously.
        IconMatchLocation loc{};
        std::vector<float> best_scores;
        const int matched_idx = LocateAnyTargetInFrameImpl(
            frame, rem_ids, rec, db, layout.grid_roi, layout.top_slots_roi, hint_icon_size, loc,
            kPickerMinScore, &best_scores, &run_edge_bank);

        if (matched_idx >= 0 && loc.found) {
            if (!equip_matched_target(matched_idx, loc)) break;
            continue;
        }

        if (guard.Aborted() || guard.input_blocked) break;

        // Re-verify picker is still open before scrolling (guards against delayed close animation after a click).
        {
            const HellpodPickerLayout check_open = DetectPickerLayout(frame, locked_col);
            if (!check_open.open) {
                layout.open = false;
                trace("AutoEquip noticed picker closed before scroll -> reopening");
                continue;
            }
        }

        // 2b. Choose smart initial scroll direction based on current grid category vs remaining target categories.
        int min_target_cat = 99;
        int max_target_cat = -1;
        for (const auto& t : remaining) {
            if (t.cat_idx >= 0) {
                if (t.cat_idx < min_target_cat) min_target_cat = t.cat_idx;
                if (t.cat_idx > max_target_cat) max_target_cat = t.cat_idx;
            }
        }
        const bool up_first = ChooseInitialScrollUpFirst(layout, min_target_cat, max_target_cat);
        const bool directions[2] = { !up_first, up_first };

        bool found_during_sweep = false;
        bool sweep_fatal_error = false;
        int total_effective_scrolls = 0;
        float last_mad = 0.0f;
        std::vector<float> last_best_scores = best_scores;

        if (on_progress) {
            const std::string name = display_name(remaining[0].id);
            on_progress(step_done, total_steps,
                        en ? ("Scrolling picker to find: " + name)
                           : ("正在滚动战备列表查找：" + name));
        }

        for (int dir_pass = 0; dir_pass < 2 && !found_during_sweep && !sweep_fatal_error; ++dir_pass) {
            const bool down = directions[dir_pass];
            int consec_stalls = 0;

            // Avoid starting a reverse pass that is already strictly past the target category band
            // (e.g., scrolling UP from pure Blue/Red when all remaining targets are Green).
            if (dir_pass > 0 && ShouldEarlyStopCategoryOvershoot(layout, down, min_target_cat, max_target_cat)) {
                char obuf[160]{};
                std::snprintf(obuf, sizeof(obuf),
                              "AutoEquip skip-overshot-pass dir=%s dom=%d target=[%d..%d] rgb=(%.3f,%.3f,%.3f)",
                              down ? "down" : "up", layout.dominant_category,
                              min_target_cat, max_target_cat,
                              layout.red_frac, layout.blue_frac, layout.green_frac);
                trace(obuf);
                continue;
            }

            if (dir_pass == 1 && on_progress && !guard.Aborted() && !guard.input_blocked) {
                const std::string name = display_name(remaining[0].id);
                on_progress(step_done, total_steps,
                            en ? (down ? ("Scrolling picker down: " + name) : ("Scrolling picker up: " + name))
                               : (down ? ("正在向下滚动查找：" + name) : ("正在向上滚动查找：" + name)));
            }

            for (int sc = 0; sc < kMaxScrollSteps && !found_during_sweep && !sweep_fatal_error; ++sc) {
                if (guard.CheckAbort() || guard.input_blocked) break;

                const int wheel_ticks = ComputeWheelTicksForStep(
                    layout, down, min_target_cat, max_target_cat, /*reverse_pass=*/(dir_pass > 0));
                const ScrollStepOutcome step = ScrollPickerVerified(
                    down, frame, cli_x, cli_y, layout, scroll_state, guard,
                    capture_frame, capture_settled, step_delay_ms, last_cap_err,
                    wheel_ticks,
                    /*allow_category_fallback=*/(dir_pass > 0));
                if (!step.ok) {
                    sweep_fatal_error = true;
                    break;
                }
                last_mad = step.mad;

                if (sc < 3 || !step.scrolled) {
                    char buf[192]{};
                    std::snprintf(buf, sizeof(buf),
                                  "AutoEquip scroll dir=%s step=%d ticks=%d strat=%s mad=%.2f moved=%d",
                                  down ? "down" : "up", sc + 1, wheel_ticks,
                                  ScrollStrategyToString(scroll_state.strategy),
                                  step.mad, step.scrolled ? 1 : 0);
                    trace(buf);
                }

                if (step.scrolled) {
                    consec_stalls = 0;
                    ++total_effective_scrolls;

                    // Update current dominant category and chromatic fractions after scroll.
                    const HellpodPickerLayout refreshed = DetectPickerLayout(frame, locked_col);
                    if (refreshed.open && refreshed.player_col == layout.player_col) {
                        layout.dominant_category = refreshed.dominant_category;
                        layout.red_frac = refreshed.red_frac;
                        layout.blue_frac = refreshed.blue_frac;
                        layout.green_frac = refreshed.green_frac;
                    }

                    IconMatchLocation sc_loc{};
                    std::vector<float> sc_scores;
                    const int sc_idx = LocateAnyTargetInFrameImpl(
                        frame, rem_ids, rec, db, layout.grid_roi, layout.top_slots_roi, hint_icon_size, sc_loc,
                        kPickerMinScore, &sc_scores, &run_edge_bank);
                    if (sc_scores.size() == last_best_scores.size()) {
                        for (size_t si = 0; si < sc_scores.size(); ++si) {
                            if (sc_scores[si] > last_best_scores[si]) last_best_scores[si] = sc_scores[si];
                        }
                    } else if (!sc_scores.empty()) {
                        last_best_scores = std::move(sc_scores);
                    }

                    if (dbg.enabled && !saved_scroll1_dbg) {
                        saved_scroll1_dbg = true;
                        dbg.Save(frame, "scroll_1", layout, hint_icon_size, scroll_state, step.mad,
                                 rem_ids, last_best_scores);
                    } else if (dbg.enabled && dir_pass == 1 && sc == 0 && !saved_scroll_rev_dbg) {
                        saved_scroll_rev_dbg = true;
                        dbg.Save(frame, "scroll_rev", layout, hint_icon_size, scroll_state, step.mad,
                                 rem_ids, last_best_scores);
                    }

                    if (sc_idx >= 0 && sc_loc.found) {
                        found_during_sweep = true;
                        if (!equip_matched_target(sc_idx, sc_loc)) {
                            sweep_fatal_error = true;
                        }
                        break;
                    }

                    if (ShouldEarlyStopCategoryOvershoot(layout, down, min_target_cat, max_target_cat)) {
                        char obuf[160]{};
                        std::snprintf(obuf, sizeof(obuf),
                                      "AutoEquip early-stop overshoot dir=%s dom=%d target=[%d..%d] rgb=(%.3f,%.3f,%.3f)",
                                      down ? "down" : "up", layout.dominant_category,
                                      min_target_cat, max_target_cat,
                                      layout.red_frac, layout.blue_frac, layout.green_frac);
                        trace(obuf);
                        break;
                    }
                } else {
                    if (dbg.enabled && !saved_scroll1_dbg) {
                        saved_scroll1_dbg = true;
                        dbg.Save(frame, "scroll_stall", layout, hint_icon_size, scroll_state, step.mad,
                                 rem_ids, last_best_scores);
                    }
                    if (step.exhausted_untested) {
                        break;
                    }
                    ++consec_stalls;
                    if (consec_stalls >= kConsecutiveStallLimit) {
                        if (dir_pass == 0 && total_effective_scrolls == 0 &&
                            scroll_state.strategy != ScrollStrategy::Untested) {
                            scroll_state.strategy = ScrollStrategy::Untested;
                            scroll_state.has_active_hover_pt = false;
                            scroll_state.hover_settled = false;
                        }
                        break;
                    }
                }
            }

            if (guard.Aborted() || guard.input_blocked) break;
        }

        if (guard.Aborted() || guard.input_blocked || sweep_fatal_error) break;
        if (found_during_sweep) continue;

        if (total_effective_scrolls == 0 && reopen_attempts < 4 && !DetectPickerLayout(frame, locked_col).open) {
            layout.open = false;
            trace("AutoEquip zero-scroll sweep detected closed picker -> reopening");
            continue;
        }

        // Full bidirectional sweep finished without locating remaining target(s) -> fail cleanly.
        if (dbg.enabled) {
            dbg.Save(frame, "miss", layout, hint_icon_size, scroll_state, last_mad, rem_ids, last_best_scores);
        }
        for (size_t mi = 0; mi < remaining.size(); ++mi) {
            const auto& missed = remaining[mi];
            ++res.failed_count;
            ++step_done;
            const float peak_rgb = (mi < last_best_scores.size()) ? last_best_scores[mi] : -1.0f;
            char mbuf[160]{};
            std::snprintf(mbuf, sizeof(mbuf), "AutoEquip not found after full sweep: %s (peak_rgb=%.3f, scrolls=%d)",
                          missed.id.c_str(), peak_rgb, total_effective_scrolls);
            trace(mbuf);
            if (on_progress) {
                const std::string name = display_name(missed.id);
                on_progress(step_done, total_steps, en ? ("Not found: " + name) : ("未找到：" + name));
            }
        }
        remaining.clear();
    }

    // Step 3: Build final bilingual summary message.
    if (guard.Aborted()) {
        res.cancelled = true;
        res.ok = false;
        res.message = FormatAbortMessage(guard.abort_reason, res, en);
        return res;
    }

    if (guard.input_blocked) {
        res.ok = false;
        res.message = en
            ? "Mouse/keyboard input injection was blocked by Windows (UIPI). If Helldivers 2 runs elevated, please run this tool as Administrator."
            : "模拟鼠标/键盘输入被系统权限策略 (UIPI) 拦截。若 Helldivers 2 以管理员权限运行，请同样以管理员身份启动本工具。";
        return res;
    }

    if (!remaining.empty()) {
        for (const auto& missed : remaining) {
            ++res.failed_count;
            ++step_done;
            if (on_progress) {
                const std::string name = display_name(missed.id);
                on_progress(step_done, total_steps, en ? ("Not found: " + name) : ("未找到：" + name));
            }
        }
        remaining.clear();
    }

    if (res.failed_count == 0 && (res.equipped_count + res.skipped_already_equipped) > 0) {
        res.ok = true;
        if (en) {
            res.message = "Auto-equip complete: " + std::to_string(res.equipped_count) + " equipped";
            if (res.skipped_already_equipped > 0) {
                res.message += ", " + std::to_string(res.skipped_already_equipped) + " already equipped";
            }
        } else {
            res.message = "自动装备完成：已装备 " + std::to_string(res.equipped_count) + " 项";
            if (res.skipped_already_equipped > 0) {
                res.message += "，跳过已装备 " + std::to_string(res.skipped_already_equipped) + " 项";
            }
        }
    } else if (res.equipped_count > 0 || res.skipped_already_equipped > 0) {
        res.ok = false;
        if (en) {
            res.message = "Auto-equip partially completed: " + std::to_string(res.equipped_count) +
                          " equipped, " + std::to_string(res.skipped_already_equipped) +
                          " skipped, " + std::to_string(res.failed_count) + " failed/not found";
        } else {
            res.message = "自动装备部分完成：已装备 " + std::to_string(res.equipped_count) +
                          " 项，跳过 " + std::to_string(res.skipped_already_equipped) +
                          " 项，失败/未找到 " + std::to_string(res.failed_count) + " 项";
        }
    } else {
        res.ok = false;
        res.message = en
            ? ("Auto-equip failed (" + std::to_string(res.failed_count) +
               " failed). Make sure you clicked a stratagem slot to open the picker list and own those stratagems.")
            : ("自动装备失败（" + std::to_string(res.failed_count) +
               " 项失败）。请确认已点击战备槽位打开战备选择列表，且已解锁目标战备。");
    }

    return res;
}

}  // namespace hd2
