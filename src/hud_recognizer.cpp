#include "hud_recognizer.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <numeric>

namespace hd2 {

namespace {

struct ArrowBlob {
    int x0 = 0;
    int y0 = 0;
    int x1 = 0;  // inclusive (working resolution)
    int y1 = 0;  // inclusive (working resolution)
    float cx = 0.0f;
    float cy = 0.0f;
    float w = 0.0f;
    float h = 0.0f;
    Direction dir = Direction::Up;
    float score = 0.0f;
    float ortho = 0.0f;
    float margin = 0.0f;
    float core_cmin = 0.0f;
};

template <size_t N>
void NormalizeZeroMeanUnitNorm(std::array<float, N>& v) {
    double sum = 0.0;
    for (float x : v) sum += x;
    const double mean = sum / static_cast<double>(N);
    double sq = 0.0;
    for (float& x : v) {
        x = static_cast<float>(x - mean);
        sq += static_cast<double>(x) * static_cast<double>(x);
    }
    const double norm = std::sqrt(sq);
    if (norm > 1e-6) {
        for (float& x : v) x = static_cast<float>(x / norm);
    }
}

template <size_t N>
float DotN(const std::array<float, N>& a, const std::array<float, N>& b) {
    float s = 0.0f;
    for (size_t i = 0; i < N; ++i) s += a[i] * b[i];
    return s;
}

float MedianOf(std::vector<float> vals) {
    if (vals.empty()) return 0.0f;
    const size_t mid = vals.size() / 2;
    std::nth_element(vals.begin(), vals.begin() + static_cast<ptrdiff_t>(mid), vals.end());
    float m = vals[mid];
    if ((vals.size() & 1u) == 0u) {
        const float m0 = *std::max_element(vals.begin(), vals.begin() + static_cast<ptrdiff_t>(mid));
        m = 0.5f * (m0 + m);
    }
    return m;
}

// Canonical Helldivers 2 block UP arrow silhouette in normalized [0, 1] x [0, 1] coordinates,
// measured directly from 4K HDR in-game captures (arrowhead 0..0.62, stem width ~0.46 at 0.62..1.00).
bool CanonicalUpArrowContains(float nx, float ny) {
    if (ny < 0.0f || ny > 1.0f || nx < 0.0f || nx > 1.0f) return false;
    const float dx = std::fabs(nx - 0.5f);
    if (ny <= 0.62f) {
        const float half_w = 0.50f * (ny / 0.62f);
        return dx <= half_w;
    }
    return dx <= 0.23f;
}

bool CanonicalArrowContains(Direction dir, float nx, float ny) {
    switch (dir) {
        case Direction::Up:    return CanonicalUpArrowContains(nx, ny);
        case Direction::Down:  return CanonicalUpArrowContains(1.0f - nx, 1.0f - ny);
        case Direction::Left:  return CanonicalUpArrowContains(1.0f - ny, nx);
        case Direction::Right: return CanonicalUpArrowContains(ny, 1.0f - nx);
    }
    return false;
}

constexpr float kShadowBoxLo = -0.06f;
constexpr float kShadowBoxHi = 1.19f;
constexpr float kShadowBoxSpan = kShadowBoxHi - kShadowBoxLo;
constexpr float kShadowShiftX = 0.13f;
constexpr float kShadowShiftY = 0.13f;

template <int N>
struct BilinearTable {
    int ix0[N];
    int ix1[N];
    float wx[N];
    int iy0[N];
    int iy1[N];
    float wy[N];
};

template <int N>
void BuildBilinearTable(int ww, int wh, float x0, float y0, float bw, float bh, BilinearTable<N>& t) {
    const float max_x = static_cast<float>(ww - 1) - 0.001f;
    const float max_y = static_cast<float>(wh - 1) - 0.001f;
    const float sx = bw * (1.0f / static_cast<float>(N));
    const float sy = bh * (1.0f / static_cast<float>(N));
    for (int i = 0; i < N; ++i) {
        const float fx = std::clamp(x0 + (static_cast<float>(i) + 0.5f) * sx - 0.5f, 0.0f, max_x);
        const int ix = static_cast<int>(fx);
        t.ix0[i] = ix;
        t.ix1[i] = (ix + 1 < ww) ? (ix + 1) : (ww - 1);
        t.wx[i] = fx - static_cast<float>(ix);

        const float fy = std::clamp(y0 + (static_cast<float>(i) + 0.5f) * sy - 0.5f, 0.0f, max_y);
        const int iy = static_cast<int>(fy);
        t.iy0[i] = iy;
        t.iy1[i] = (iy + 1 < wh) ? (iy + 1) : (wh - 1);
        t.wy[i] = fy - static_cast<float>(iy);
    }
}

template <int N>
float SamplePatchWithTable(const std::vector<float>& img, int ww, const BilinearTable<N>& t,
                           std::array<float, static_cast<size_t>(N * N)>& out) {
    float vmax = 0.0f;
    const float* base = img.data();
    for (int py = 0; py < N; ++py) {
        const float wy = t.wy[py];
        const float omy = 1.0f - wy;
        const float* r0 = base + static_cast<size_t>(t.iy0[py]) * static_cast<size_t>(ww);
        const float* r1 = base + static_cast<size_t>(t.iy1[py]) * static_cast<size_t>(ww);
        float* dst = out.data() + static_cast<size_t>(py * N);
        for (int px = 0; px < N; ++px) {
            const int ix0 = t.ix0[px];
            const int ix1 = t.ix1[px];
            const float wx = t.wx[px];
            const float top = r0[ix0] + (r0[ix1] - r0[ix0]) * wx;
            const float bot = r1[ix0] + (r1[ix1] - r1[ix0]) * wx;
            const float v = top * omy + bot * wy;
            dst[px] = v;
            if (v > vmax) vmax = v;
        }
    }
    return vmax;
}

}  // namespace

HudStratagemRecognizer::HudStratagemRecognizer() {
    BuildCanonicalTemplates();
}

void HudStratagemRecognizer::BuildCanonicalTemplates() {
    // Build UP template with 4x4 supersampling per 16x16 cell for smooth anti-aliased edges.
    std::array<float, kTplPixels> up{};
    for (int y = 0; y < kTplSize; ++y) {
        for (int x = 0; x < kTplSize; ++x) {
            int hits = 0;
            for (int sy = 0; sy < 4; ++sy) {
                for (int sx = 0; sx < 4; ++sx) {
                    const float nx = (static_cast<float>(x) + (sx + 0.5f) * 0.25f) / static_cast<float>(kTplSize);
                    const float ny = (static_cast<float>(y) + (sy + 0.5f) * 0.25f) / static_cast<float>(kTplSize);
                    if (CanonicalUpArrowContains(nx, ny)) ++hits;
                }
            }
            up[static_cast<size_t>(y * kTplSize + x)] = static_cast<float>(hits) / 16.0f;
        }
    }

    std::array<std::array<float, kTplPixels>, 4> raw_tpls{};
    auto rotate_and_store = [&](Direction dir) {
        const size_t d = static_cast<size_t>(dir);
        std::array<float, kTplPixels> tpl{};
        core_indices_[d].clear();
        bg_indices_[d].clear();
        for (int y = 0; y < kTplSize; ++y) {
            for (int x = 0; x < kTplSize; ++x) {
                int sx = x, sy = y;
                switch (dir) {
                    case Direction::Up:
                        sx = x;
                        sy = y;
                        break;
                    case Direction::Down:
                        sx = kTplSize - 1 - x;
                        sy = kTplSize - 1 - y;
                        break;
                    case Direction::Right:
                        // 90 deg CW: (x, y) comes from (y, N-1-x)
                        sx = y;
                        sy = kTplSize - 1 - x;
                        break;
                    case Direction::Left:
                        // 90 deg CCW: (x, y) comes from (N-1-y, x)
                        sx = kTplSize - 1 - y;
                        sy = x;
                        break;
                }
                const float val = up[static_cast<size_t>(sy * kTplSize + sx)];
                const int idx = y * kTplSize + x;
                tpl[static_cast<size_t>(idx)] = val;
                if (val >= 0.75f) core_indices_[d].push_back(idx);
                if (val <= 0.15f) bg_indices_[d].push_back(idx);
            }
        }
        raw_tpls[d] = tpl;
        NormalizeZeroMeanUnitNorm(tpl);
        arrow_templates_[d] = tpl;
    };

    rotate_and_store(Direction::Up);
    rotate_and_store(Direction::Down);
    rotate_and_store(Direction::Left);
    rotate_and_store(Direction::Right);

    // Subtract the 4-way isotropic center-mass average so Up/Down/Left/Right become cleanly orthogonal.
    for (int i = 0; i < kTplPixels; ++i) {
        mean_template_[i] = 0.25f * (raw_tpls[0][i] + raw_tpls[1][i] + raw_tpls[2][i] + raw_tpls[3][i]);
    }
    for (int d = 0; d < 4; ++d) {
        std::array<float, kTplPixels> diff{};
        for (int i = 0; i < kTplPixels; ++i) {
            diff[i] = raw_tpls[d][i] - mean_template_[i];
        }
        NormalizeZeroMeanUnitNorm(diff);
        ortho_templates_[d] = diff;
    }

    // Build 20x20 exposed drop-shadow templates (shifted +0.13 arrow-widths down-right, minus arrow interior).
    // Used exclusively as an HDR-whiteout fallback when sky/panel/arrow all clip to ~255 under Safe GDI capture.
    std::array<std::array<float, kShadowPixels>, 4> raw_sh{};
    for (int d = 0; d < 4; ++d) {
        const Direction dir = static_cast<Direction>(d);
        shadow_core_indices_[d].clear();
        shadow_bg_indices_[d].clear();
        std::array<float, kShadowPixels> st{};
        for (int y = 0; y < kShadowSize; ++y) {
            for (int x = 0; x < kShadowSize; ++x) {
                int hits = 0;
                for (int sy = 0; sy < 4; ++sy) {
                    for (int sx = 0; sx < 4; ++sx) {
                        const float nx = kShadowBoxLo +
                                         (static_cast<float>(x) + (sx + 0.5f) * 0.25f) *
                                             (kShadowBoxSpan / static_cast<float>(kShadowSize));
                        const float ny = kShadowBoxLo +
                                         (static_cast<float>(y) + (sy + 0.5f) * 0.25f) *
                                             (kShadowBoxSpan / static_cast<float>(kShadowSize));
                        if (CanonicalArrowContains(dir, nx - kShadowShiftX, ny - kShadowShiftY) &&
                            !CanonicalArrowContains(dir, nx, ny)) {
                            ++hits;
                        }
                    }
                }
                const float val = static_cast<float>(hits) / 16.0f;
                const int idx = y * kShadowSize + x;
                st[static_cast<size_t>(idx)] = val;
                if (val >= 0.45f) shadow_core_indices_[d].push_back(idx);
                if (val <= 0.05f) shadow_bg_indices_[d].push_back(idx);
            }
        }
        raw_sh[d] = st;
        NormalizeZeroMeanUnitNorm(st);
        shadow_templates_[d] = st;
    }
    for (int i = 0; i < kShadowPixels; ++i) {
        shadow_mean_template_[i] = 0.25f * (raw_sh[0][i] + raw_sh[1][i] + raw_sh[2][i] + raw_sh[3][i]);
    }
    for (int d = 0; d < 4; ++d) {
        std::array<float, kShadowPixels> diff{};
        for (int i = 0; i < kShadowPixels; ++i) {
            diff[i] = raw_sh[d][i] - shadow_mean_template_[i];
        }
        NormalizeZeroMeanUnitNorm(diff);
        shadow_ortho_templates_[d] = diff;
    }
}

bool HudStratagemRecognizer::BuildCurtainIconFeature16(const BgraImage& img,
                                                       float x0, float y0, float w, float h,
                                                       std::array<float, 16 * 16>& out_feat) {
    out_feat.fill(0.0f);
    if (img.Empty() || w < 8.0f || h < 8.0f) return false;

    // Inner 76% skips the outer colored frame completely so border color / flash doesn't skew glyph similarity.
    const float rx = x0 + w * 0.12f;
    const float ry = y0 + h * 0.12f;
    const float rw = std::max(1.0f, w * 0.76f);
    const float rh = std::max(1.0f, h * 0.76f);

    const int max_sx = img.width - 1;
    const int max_sy = img.height - 1;
    const float fmax_sx = static_cast<float>(max_sx);
    const float fmax_sy = static_cast<float>(max_sy);
    const float step_x = rw * (1.0f / 16.0f);
    const float step_y = rh * (1.0f / 16.0f);

    int ix0[16];
    int ix1[16];
    float wx[16];
    for (int i = 0; i < 16; ++i) {
        const float fx = std::clamp(rx + (static_cast<float>(i) + 0.5f) * step_x - 0.5f, 0.0f, fmax_sx);
        const int sx = static_cast<int>(fx);
        ix0[i] = sx * 4;
        ix1[i] = std::min(sx + 1, max_sx) * 4;
        wx[i] = fx - static_cast<float>(sx);
    }

    const uint8_t* base = img.bgra.data();
    const size_t stride = static_cast<size_t>(img.width) * 4u;

    float lum16[16 * 16]{};
    for (int dy = 0; dy < 16; ++dy) {
        const float fy = std::clamp(ry + (static_cast<float>(dy) + 0.5f) * step_y - 0.5f, 0.0f, fmax_sy);
        const int sy0 = static_cast<int>(fy);
        const int sy1 = std::min(sy0 + 1, max_sy);
        const float wy = fy - static_cast<float>(sy0);
        const float omy = 1.0f - wy;
        const uint8_t* r0 = base + static_cast<size_t>(sy0) * stride;
        const uint8_t* r1 = base + static_cast<size_t>(sy1) * stride;

        float row_sum = 0.0f;
        for (int dx = 0; dx < 16; ++dx) {
            const int o0 = ix0[dx];
            const int o1 = ix1[dx];
            const float fwx = wx[dx];
            const float omx = 1.0f - fwx;
            const float w00 = omx * omy;
            const float w10 = fwx * omy;
            const float w01 = omx * wy;
            const float w11 = fwx * wy;
            const float b = w00 * r0[o0 + 0] + w10 * r0[o1 + 0] + w01 * r1[o0 + 0] + w11 * r1[o1 + 0];
            const float g = w00 * r0[o0 + 1] + w10 * r0[o1 + 1] + w01 * r1[o0 + 1] + w11 * r1[o1 + 1];
            const float r = w00 * r0[o0 + 2] + w10 * r0[o1 + 2] + w01 * r1[o0 + 2] + w11 * r1[o1 + 2];
            const float lv = 0.299f * r + 0.587f * g + 0.114f * b;
            lum16[dy * 16 + dx] = lv;
            row_sum += lv;
        }
        const float rm = row_sum * (1.0f / 16.0f);
        float var = 0.0f;
        for (int dx = 0; dx < 16; ++dx) {
            const float d = lum16[dy * 16 + dx] - rm;
            var += d * d;
        }
        const float denom = std::sqrt(var * (1.0f / 16.0f)) + 12.0f;
        const float inv = 1.0f / denom;
        for (int dx = 0; dx < 16; ++dx) {
            // Attenuate bottom-right corner where count badges ('1', '5', '16') sit.
            const float mask_w = (dx >= 10 && dy >= 10) ? 0.15f : 1.0f;
            out_feat[static_cast<size_t>(dy * 16 + dx)] = (lum16[dy * 16 + dx] - rm) * inv * mask_w;
        }
    }
    double sum = 0.0;
    for (float v : out_feat) sum += v;
    const double mean = sum / 256.0;
    double sq = 0.0;
    for (float& v : out_feat) {
        v = static_cast<float>(v - mean);
        sq += static_cast<double>(v) * static_cast<double>(v);
    }
    const double norm = std::sqrt(sq);
    if (norm <= 1e-5) {
        out_feat.fill(0.0f);
        return false;
    }
    const float inv = static_cast<float>(1.0 / norm);
    for (float& v : out_feat) v *= inv;
    return true;
}

bool HudStratagemRecognizer::DetectDisruptorRedHeader(const BgraImage& roi,
                                                      int full_screen_w,
                                                      int full_screen_h) noexcept {
    if (roi.Empty() || full_screen_w < 320 || full_screen_h < 240) return false;
    // Top-left '[eye] STRATAGEMS' pill sits at x in [0.022..0.088]*W (clamped by H for ultrawide), y in [0.025..0.056]*H.
    const int eff_w = std::min(full_screen_w, static_cast<int>(std::lround(static_cast<float>(full_screen_h) * 1.90f)));
    const int x0 = std::clamp(static_cast<int>(eff_w * 0.022f), 0, roi.width - 1);
    const int x1 = std::clamp(static_cast<int>(eff_w * 0.088f), x0 + 1, roi.width);
    const int y0 = std::clamp(static_cast<int>(full_screen_h * 0.025f), 0, roi.height - 1);
    const int y1 = std::clamp(static_cast<int>(full_screen_h * 0.056f), y0 + 1, roi.height);
    if (x1 - x0 < 12 || y1 - y0 < 6) return false;

    const int step = (full_screen_h >= 1800) ? 2 : 1;
    int bright_crimson = 0;
    int dark_maroon = 0;
    int neutral_white = 0;
    int total = 0;

    const uint8_t* base = roi.bgra.data();
    const size_t stride = static_cast<size_t>(roi.width) * 4u;
    for (int y = y0; y < y1; y += step) {
        const uint8_t* row = base + static_cast<size_t>(y) * stride;
        for (int x = x0; x < x1; x += step) {
            const size_t o = static_cast<size_t>(x) * 4u;
            const int b = row[o + 0];
            const int g = row[o + 1];
            const int r = row[o + 2];
            ++total;
            if (r >= 175 && g <= 95 && b <= 95 && (r - g) >= 95 && (r - b) >= 95) {
                ++bright_crimson;
            } else if (r >= 35 && r <= 155 && g <= 78 && b <= 78 && (r - g) >= 16 && (r - b) >= 16) {
                ++dark_maroon;
            } else if (r >= 175 && g >= 175 && b >= 175 &&
                       (std::max({r, g, b}) - std::min({r, g, b})) < 35) {
                ++neutral_white;
            }
        }
    }
    if (total < 30) return false;
    const float crimson_f = static_cast<float>(bright_crimson) / static_cast<float>(total);
    const float maroon_f = static_cast<float>(dark_maroon) / static_cast<float>(total);
    const float white_f = static_cast<float>(neutral_white) / static_cast<float>(total);
    // High-contrast crimson eye+text strokes sitting on the dark maroon header pill with virtually no white text.
    // Tolerates bright semi-transparent fog lifting the maroon pill (maroon_f >= 0.02f) while white_f < 0.015f
    // strictly rejects all normal white-text 'STRATAGEMS' headers even on crimson-fog planets.
    return (white_f < 0.015f) && (crimson_f >= 0.045f && crimson_f <= 0.36f) && (maroon_f >= 0.020f);
}

bool HudStratagemRecognizer::ShouldTriggerAutoDisruptor(bool any_shifted_left,
                                                        bool red_header_detected,
                                                        int crisp_unknown_rows,
                                                        int color_conflict_rows,
                                                        int icon_code_conflict_rows,
                                                        int crisp_clean_exact_rows,
                                                        size_t cand_row_count) noexcept {
    if (any_shifted_left) return false;
    // Require <2 clean DB-verified rows (or explicit crimson Disruptor header) for pure unknown-code triggers
    // so bringing 2+ brand-new Day-0 Warbond stratagems alongside known mission stratagems never false-triggers Disruptor.
    return (crisp_unknown_rows >= 2 && (crisp_clean_exact_rows < 2 || red_header_detected)) ||
           (crisp_unknown_rows >= 1 && color_conflict_rows >= 1) ||
           (color_conflict_rows >= 2) ||
           (icon_code_conflict_rows >= 2) ||
           (icon_code_conflict_rows >= 1 &&
            (crisp_unknown_rows >= 1 || color_conflict_rows >= 1 || red_header_detected || cand_row_count == 1)) ||
           (red_header_detected && crisp_unknown_rows >= 1 && crisp_clean_exact_rows == 0);
}

bool HudStratagemRecognizer::ShouldAcceptDisruptorRow(size_t slot_count,
                                                      bool orig_all_valid,
                                                      bool orig_all_strong,
                                                      bool orig_any_shadow,
                                                      bool using_fallback_grid,
                                                      float orig_min_sc,
                                                      bool exact_unmodified_db_match) noexcept {
    // Never emit a live scrambled code containing fabricated Direction::Up placeholders (!orig_all_valid)
    // or weak/unverified arrow slots (!orig_all_strong).
    if (!orig_all_valid || !orig_all_strong) return false;
    if (exact_unmodified_db_match && slot_count >= 2) return true;
    if (slot_count < 3) return false;
    if (!using_fallback_grid && !orig_any_shadow && orig_min_sc >= 0.75f) return true;
    if (orig_any_shadow && orig_min_sc >= 0.62f) return true;
    return false;
}

BgraImage HudStratagemRecognizer::CropAndResizeIcon(const BgraImage& src, int x, int y, int w, int h, int dst_size) {
    BgraImage out;
    if (src.Empty() || w <= 0 || h <= 0 || dst_size <= 0) return out;

    out.width = dst_size;
    out.height = dst_size;
    out.bgra.resize(static_cast<size_t>(dst_size) * static_cast<size_t>(dst_size) * 4u);

    // Sample in the requested (x, y, w, h) coordinate space with edge-clamped source indices so
    // touching ROI borders preserves exact aspect ratio and spatial centering without stretching.
    int sx0_stack[128];
    int sx1_stack[128];
    float wx_stack[128];
    std::vector<int> sx0_heap;
    std::vector<int> sx1_heap;
    std::vector<float> wx_heap;
    int* sx0_tbl = sx0_stack;
    int* sx1_tbl = sx1_stack;
    float* wx_tbl = wx_stack;
    if (dst_size > 128) {
        sx0_heap.resize(static_cast<size_t>(dst_size));
        sx1_heap.resize(static_cast<size_t>(dst_size));
        wx_heap.resize(static_cast<size_t>(dst_size));
        sx0_tbl = sx0_heap.data();
        sx1_tbl = sx1_heap.data();
        wx_tbl = wx_heap.data();
    }

    const float scale_x = static_cast<float>(w) / static_cast<float>(dst_size);
    const float scale_y = static_cast<float>(h) / static_cast<float>(dst_size);
    const int max_sx = src.width - 1;
    const int max_sy = src.height - 1;
    const float fmax_sx = static_cast<float>(max_sx);
    const float fmax_sy = static_cast<float>(max_sy);

    for (int dx = 0; dx < dst_size; ++dx) {
        const float fx = std::clamp(
            static_cast<float>(x) + (static_cast<float>(dx) + 0.5f) * scale_x - 0.5f,
            0.0f, fmax_sx);
        const int sx0 = static_cast<int>(fx);
        const int sx1 = std::min(sx0 + 1, max_sx);
        sx0_tbl[dx] = sx0 * 4;
        sx1_tbl[dx] = sx1 * 4;
        wx_tbl[dx] = fx - static_cast<float>(sx0);
    }

    const uint8_t* src_base = src.bgra.data();
    const size_t src_stride = static_cast<size_t>(src.width) * 4u;
    uint8_t* dst_base = out.bgra.data();

    for (int dy = 0; dy < dst_size; ++dy) {
        const float fy = std::clamp(
            static_cast<float>(y) + (static_cast<float>(dy) + 0.5f) * scale_y - 0.5f,
            0.0f, fmax_sy);
        const int sy0 = static_cast<int>(fy);
        const int sy1 = std::min(sy0 + 1, max_sy);
        const float wy = fy - static_cast<float>(sy0);
        const float omy = 1.0f - wy;

        const uint8_t* r0 = src_base + static_cast<size_t>(sy0) * src_stride;
        const uint8_t* r1 = src_base + static_cast<size_t>(sy1) * src_stride;
        uint8_t* dst_row = dst_base + static_cast<size_t>(dy) * static_cast<size_t>(dst_size) * 4u;

        for (int dx = 0; dx < dst_size; ++dx) {
            const int o0 = sx0_tbl[dx];
            const int o1 = sx1_tbl[dx];
            const float wx = wx_tbl[dx];
            const float omx = 1.0f - wx;
            const float w00 = omx * omy;
            const float w10 = wx * omy;
            const float w01 = omx * wy;
            const float w11 = wx * wy;
            uint8_t* dp = dst_row + static_cast<size_t>(dx) * 4u;
            for (int c = 0; c < 3; ++c) {
                const float v = w00 * static_cast<float>(r0[o0 + c]) +
                                w10 * static_cast<float>(r0[o1 + c]) +
                                w01 * static_cast<float>(r1[o0 + c]) +
                                w11 * static_cast<float>(r1[o1 + c]);
                dp[c] = static_cast<uint8_t>(std::clamp(static_cast<int>(v + 0.5f), 0, 255));
            }
            dp[3] = 255;
        }
    }
    return out;
}

StratagemColor HudStratagemRecognizer::ClassifyIconBorderColor(const BgraImage& icon) {
    if (icon.Empty() || icon.width < 16 || icon.height < 16) return StratagemColor::Unknown;

    // Sample an inset inner border ring (skipping outer 1-2px anti-aliased edge pixels where
    // orange fire/sunset/sky glare bleeds in) across top + left + upper-right border edges,
    // avoiding the bottom-right white count badge.
    int red_votes = 0;
    int blue_votes = 0;
    int green_votes = 0;
    int yellow_votes = 0;

    const int inset = std::clamp(icon.width / 40, 1, 3);  // 2px at 96x96
    const int band = std::max(3, icon.width / 11);        // 8px at 96x96 -> ring [2, 9]
    const int inner = inset + band;
    const int y_end = icon.height - inset;
    const int x_end = icon.width - inset;
    const int half_h = icon.height / 2;

    for (int y = inset; y < y_end; ++y) {
        for (int x = inset; x < x_end; ++x) {
            const bool on_border = (y < inner) ||
                                   (x < inner) ||
                                   (x >= icon.width - inner && y < half_h);
            if (!on_border) continue;
            const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(icon.width) + static_cast<size_t>(x)) * 4u;
            const int b = icon.bgra[idx + 0];
            const int g = icon.bgra[idx + 1];
            const int r = icon.bgra[idx + 2];

            if (r > 155 && r - g > 45 && r - b > 55) ++red_votes;
            else if (b > 130 && b - r > 35 && g > 100) ++blue_votes;
            else if (g > 130 && g - r > 20 && g - b > 20) ++green_votes;
            else if (r > 155 && g > 140 && r - b > 35 && std::abs(r - g) < 45) ++yellow_votes;
        }
    }

    const int best = std::max({red_votes, blue_votes, green_votes, yellow_votes});
    if (best < 20) return StratagemColor::Unknown;
    if (best == red_votes) return StratagemColor::Red;
    if (best == blue_votes) return StratagemColor::Blue;
    if (best == green_votes) return StratagemColor::Green;
    return StratagemColor::Yellow;
}

HudStratagemRecognizer::PatchEval HudStratagemRecognizer::EvalPatchAt(
    const std::vector<float>& cmin_img,
    const std::vector<float>& lum_img,
    int ww, int wh,
    float x0, float y0,
    float bw, float bh) const {
    PatchEval out{};

    BilinearTable<kTplSize> tbl{};
    BuildBilinearTable<kTplSize>(ww, wh, x0, y0, bw, bh, tbl);

    std::array<float, kTplPixels> cmin_patch{};
    const float max_cmin = SamplePatchWithTable<kTplSize>(cmin_img, ww, tbl, cmin_patch);
    // Exact algebraic prune: core_cmin >= 105.0f is impossible if every pixel in the patch is < 105.0f.
    if (max_cmin < 105.0f) return out;

    struct ChanScore {
        bool valid = false;
        Direction dir = Direction::Up;
        float shape = 0.0f;
        float ortho = 0.0f;
        float margin = 0.0f;
        std::array<float, 4> shapes{};
    };

    auto score_channel = [&](const std::array<float, kTplPixels>& ch) -> ChanScore {
        ChanScore cs{};
        std::array<float, kTplPixels> tmp = ch;
        // 25th percentile inside the 16x16 box estimates the immediate panel background
        // (background occupies ~48% of an arrow's tight bounding box; immune to cliffs outside the box).
        constexpr size_t kQ25 = kTplPixels / 4;
        std::nth_element(tmp.begin(), tmp.begin() + kQ25, tmp.end());
        const float bg_est = tmp[kQ25];

        std::array<float, kTplPixels> p01{};
        float pmax = 0.0f;
        for (int i = 0; i < kTplPixels; ++i) {
            const float d = std::max(0.0f, ch[i] - bg_est);
            p01[i] = d;
            if (d > pmax) pmax = d;
        }
        if (pmax < 2.5f) return cs;

        const float inv_pmax = 1.0f / pmax;
        for (int i = 0; i < kTplPixels; ++i) p01[i] *= inv_pmax;

        std::array<float, kTplPixels> patch_shape = p01;
        NormalizeZeroMeanUnitNorm(patch_shape);

        std::array<float, kTplPixels> patch_res{};
        for (int i = 0; i < kTplPixels; ++i) {
            patch_res[i] = p01[i] - mean_template_[i];
        }
        NormalizeZeroMeanUnitNorm(patch_res);

        float best_ortho = -2.0f;
        float second_ortho = -2.0f;
        int best_d = 0;
        for (int d = 0; d < 4; ++d) {
            cs.shapes[d] = DotN(patch_shape, arrow_templates_[d]);
            const float o_sc = DotN(patch_res, ortho_templates_[d]);
            if (o_sc > best_ortho) {
                second_ortho = best_ortho;
                best_ortho = o_sc;
                best_d = d;
            } else if (o_sc > second_ortho) {
                second_ortho = o_sc;
            }
        }
        cs.valid = true;
        cs.dir = static_cast<Direction>(best_d);
        cs.shape = cs.shapes[best_d];
        cs.ortho = best_ortho;
        cs.margin = best_ortho - second_ortho;
        return cs;
    };

    const ChanScore rc = score_channel(cmin_patch);

    // Prefer cmin = min(R,G,B): white arrows peak in all 3 channels while colored bright skies
    // (yellow/blue/orange/green) stay much lower in at least one channel.
    // Exact lazy evaluation of lum_patch: rl can only ever win when !rc.valid, OR when
    // max_cmin >= 200.0f and (rc.shape + 0.5*rc.ortho) < 1.42f (since rl.shape + 0.5*rl.ortho <= 1.50f).
    std::array<float, kTplPixels> lum_patch{};
    bool lum_sampled = false;
    ChanScore chosen = rc;
    const bool need_lum_score = !rc.valid || (max_cmin >= 200.0f && (rc.shape + 0.5f * rc.ortho) < 1.42f);
    if (need_lum_score) {
        const float max_lum = SamplePatchWithTable<kTplSize>(lum_img, ww, tbl, lum_patch);
        lum_sampled = true;
        if (max_lum < 120.0f) return out;
        const ChanScore rl = score_channel(lum_patch);
        if (!rc.valid) {
            if (!rl.valid) return out;
            chosen = rl;
        } else if (rl.valid && (rl.shape + 0.5f * rl.ortho) > (rc.shape + 0.5f * rc.ortho) + 0.08f) {
            chosen = rl;
        }
    }
    if (!chosen.valid) return out;

    const size_t bd = static_cast<size_t>(chosen.dir);
    const auto& cm = core_indices_[bd];
    const auto& bm = bg_indices_[bd];
    if (cm.empty() || bm.empty()) return out;

    float core_cmin = 0.0f;
    for (int idx : cm) {
        core_cmin += cmin_patch[static_cast<size_t>(idx)];
    }
    core_cmin /= static_cast<float>(cm.size());
    if (core_cmin < 105.0f) return out;

    if (!lum_sampled) {
        const float max_lum = SamplePatchWithTable<kTplSize>(lum_img, ww, tbl, lum_patch);
        if (max_lum < 120.0f) return out;
    }

    float core_lum = 0.0f;
    for (int idx : cm) {
        core_lum += lum_patch[static_cast<size_t>(idx)];
    }
    core_lum /= static_cast<float>(cm.size());
    if (core_lum < 120.0f) return out;

    float bg_cmin = 0.0f, bg_lum = 0.0f;
    for (int idx : bm) {
        bg_cmin += cmin_patch[static_cast<size_t>(idx)];
        bg_lum += lum_patch[static_cast<size_t>(idx)];
    }
    bg_cmin /= static_cast<float>(bm.size());
    bg_lum /= static_cast<float>(bm.size());

    const float contrast = std::max(core_cmin - bg_cmin, core_lum - bg_lum);
    // Allow subtle contrast (down to 3.5 gray levels) ONLY on near-255 pure-white snow/sun skies
    // when the arrow silhouette correlation is razor-clean.
    const float min_contrast =
        (core_cmin >= 244.0f && chosen.shape >= 0.78f && chosen.margin >= 0.32f) ? 3.5f : 6.0f;
    if (contrast < min_contrast) return out;

    out.valid = true;
    out.dir = chosen.dir;
    out.shape_score = chosen.shape;
    out.ortho_score = chosen.ortho;
    out.ortho_margin = chosen.margin;
    out.dir_scores = chosen.shapes;
    out.contrast = contrast;
    out.core_cmin = core_cmin;
    return out;
}

HudStratagemRecognizer::PatchEval HudStratagemRecognizer::ScoreSlotWithJitter(
    const std::vector<float>& cmin_img,
    const std::vector<float>& lum_img,
    int ww, int wh,
    float cx, float cy,
    float aw, float ah) const {
    PatchEval best{};
    float best_obj = -1e9f;

    // Scale coarse/fine jitter offsets proportionally to arrow dimensions (~+-1.2px / +-0.5px at 14.5px).
    const float coarse_x = std::clamp(aw * 0.083f, 0.7f, 3.0f);
    const float coarse_y = std::clamp(ah * 0.083f, 0.7f, 3.0f);
    const float fine_x = std::clamp(aw * 0.035f, 0.35f, 1.2f);
    const float fine_y = std::clamp(ah * 0.035f, 0.35f, 1.2f);
    const float pad_x = coarse_x + fine_x + 0.15f;
    const float pad_y = coarse_y + fine_y + 0.15f;

    // Exact bounding-box precheck over all coarse+fine jitter offsets.
    // Immediately prunes dark/empty rows and completely flat regions before any 16x16 sampling.
    const int bx0 = std::clamp(static_cast<int>(std::floor(cx - aw * 0.5f - pad_x)), 0, ww - 1);
    const int by0 = std::clamp(static_cast<int>(std::floor(cy - ah * 0.5f - pad_y)), 0, wh - 1);
    const int bx1 = std::clamp(static_cast<int>(std::ceil(cx + aw * 0.5f + pad_x)), bx0, ww - 1);
    const int by1 = std::clamp(static_cast<int>(std::ceil(cy + ah * 0.5f + pad_y)), by0, wh - 1);
    float box_min_cm = 255.0f;
    float box_max_cm = 0.0f;
    const float* cm_base = cmin_img.data();
    for (int y = by0; y <= by1; ++y) {
        const float* row = cm_base + static_cast<size_t>(y) * static_cast<size_t>(ww);
        for (int x = bx0; x <= bx1; ++x) {
            const float v = row[x];
            if (v < box_min_cm) box_min_cm = v;
            if (v > box_max_cm) box_max_cm = v;
        }
    }
    if (box_max_cm < 105.0f) return best;
    if ((box_max_cm - box_min_cm) < 3.5f) {
        float box_min_lm = 255.0f;
        float box_max_lm = 0.0f;
        const float* lm_base = lum_img.data();
        for (int y = by0; y <= by1; ++y) {
            const float* row = lm_base + static_cast<size_t>(y) * static_cast<size_t>(ww);
            for (int x = bx0; x <= bx1; ++x) {
                const float v = row[x];
                if (v < box_min_lm) box_min_lm = v;
                if (v > box_max_lm) box_max_lm = v;
            }
        }
        if (box_max_lm < 120.0f || (box_max_lm - box_min_lm) < 3.5f) return best;
    }

    auto eval_at = [&](float test_cx, float test_cy) {
        const float x0 = test_cx - aw * 0.5f;
        const float y0 = test_cy - ah * 0.5f;
        if (x0 < 1.0f || y0 < 1.0f || x0 + aw >= static_cast<float>(ww - 1) || y0 + ah >= static_cast<float>(wh - 1)) {
            return;
        }
        PatchEval ev = EvalPatchAt(cmin_img, lum_img, ww, wh, x0, y0, aw, ah);
        if (!ev.valid) return;
        const float obj = ev.shape_score + 0.5f * ev.ortho_score;
        if (obj > best_obj) {
            best_obj = obj;
            ev.cx = test_cx;
            ev.cy = test_cy;
            best = ev;
        }
    };

    // Probe grid center first: unmistakable centered arrows exit immediately without 16 redundant jitter evaluations.
    eval_at(cx, cy);
    if (best.valid && best.shape_score >= 0.90f && best.ortho_score >= 0.65f &&
        best.ortho_margin >= 0.55f && best.contrast >= 18.0f) {
        return best;
    }

    // Coarse 3x3 search (skipping already-evaluated center)
    const float coarse_dx[3] = {-coarse_x, 0.0f, coarse_x};
    const float coarse_dy[3] = {-coarse_y, 0.0f, coarse_y};
    for (float dy : coarse_dy) {
        for (float dx : coarse_dx) {
            if (dx == 0.0f && dy == 0.0f) continue;
            eval_at(cx + dx, cy + dy);
        }
    }

    // Fine refinement around the coarse winner (skip when coarse already locked a razor-sharp arrow)
    if (best.valid && best.shape_score >= 0.55f &&
        !(best.shape_score >= 0.91f && best.ortho_margin >= 0.55f && best.contrast >= 18.0f)) {
        const float base_cx = best.cx;
        const float base_cy = best.cy;
        const float fine_dx[3] = {-fine_x, 0.0f, fine_x};
        const float fine_dy[3] = {-fine_y, 0.0f, fine_y};
        for (float dy : fine_dy) {
            for (float dx : fine_dx) {
                if (dx == 0.0f && dy == 0.0f) continue;
                eval_at(base_cx + dx, base_cy + dy);
            }
        }
    }
    return best;
}

HudStratagemRecognizer::PatchEval HudStratagemRecognizer::EvalShadowPatchAt(
    const std::vector<float>& lum_img,
    int ww, int wh,
    float x0, float y0,
    float bw, float bh) const {
    PatchEval out{};

    const float sx0 = x0 + kShadowBoxLo * bw;
    const float sy0 = y0 + kShadowBoxLo * bh;
    const float sbw = kShadowBoxSpan * bw;
    const float sbh = kShadowBoxSpan * bh;
    if (sx0 < 0.0f || sy0 < 0.0f || sx0 + sbw >= static_cast<float>(ww) || sy0 + sbh >= static_cast<float>(wh)) {
        return out;
    }

    BilinearTable<kShadowSize> tbl{};
    BuildBilinearTable<kShadowSize>(ww, wh, sx0, sy0, sbw, sbh, tbl);

    std::array<float, kShadowPixels> patch{};
    const float max_lum = SamplePatchWithTable<kShadowSize>(lum_img, ww, tbl, patch);
    if (max_lum < 220.0f) return out;

    // 75th percentile estimates the blown-out white sky/arrow plateau (leaving the ~15-20% dark drop shadow below it).
    std::array<float, kShadowPixels> tmp = patch;
    constexpr size_t kQ75 = (kShadowPixels * 3) / 4;
    std::nth_element(tmp.begin(), tmp.begin() + kQ75, tmp.end());
    const float bg_hi = tmp[kQ75];
    if (bg_hi < 215.0f) return out;

    std::array<float, kShadowPixels> dark{};
    float dmax = 0.0f;
    for (int i = 0; i < kShadowPixels; ++i) {
        const float d = std::max(0.0f, bg_hi - patch[i]);
        dark[i] = d;
        if (d > dmax) dmax = d;
    }
    if (dmax < 10.0f) return out;

    const float inv_dmax = 1.0f / dmax;
    for (int i = 0; i < kShadowPixels; ++i) dark[i] *= inv_dmax;

    std::array<float, kShadowPixels> patch_shape = dark;
    NormalizeZeroMeanUnitNorm(patch_shape);

    std::array<float, kShadowPixels> patch_res{};
    for (int i = 0; i < kShadowPixels; ++i) {
        patch_res[i] = dark[i] - shadow_mean_template_[i];
    }
    NormalizeZeroMeanUnitNorm(patch_res);

    float best_ortho = -2.0f;
    float second_ortho = -2.0f;
    int best_d = 0;
    std::array<float, 4> shapes{};
    for (int d = 0; d < 4; ++d) {
        shapes[d] = DotN(patch_shape, shadow_templates_[d]);
        const float o_sc = DotN(patch_res, shadow_ortho_templates_[d]);
        if (o_sc > best_ortho) {
            second_ortho = best_ortho;
            best_ortho = o_sc;
            best_d = d;
        } else if (o_sc > second_ortho) {
            second_ortho = o_sc;
        }
    }

    const size_t bd = static_cast<size_t>(best_d);
    const auto& cm = shadow_core_indices_[bd];
    const auto& bm = shadow_bg_indices_[bd];
    if (cm.empty() || bm.empty()) return out;

    float sh_core = 0.0f;
    for (int idx : cm) sh_core += patch[static_cast<size_t>(idx)];
    sh_core /= static_cast<float>(cm.size());

    float sh_bg = 0.0f;
    for (int idx : bm) sh_bg += patch[static_cast<size_t>(idx)];
    sh_bg /= static_cast<float>(bm.size());

    const float sh_depth = sh_bg - sh_core;
    if (sh_bg < 218.0f || sh_depth < 6.5f) return out;

    out.valid = true;
    out.from_shadow = true;
    out.dir = static_cast<Direction>(best_d);
    out.shape_score = shapes[bd];
    out.ortho_score = best_ortho;
    out.ortho_margin = best_ortho - second_ortho;
    out.dir_scores = shapes;
    out.contrast = sh_depth;
    out.core_cmin = sh_bg;
    return out;
}

HudStratagemRecognizer::PatchEval HudStratagemRecognizer::ScoreShadowSlotWithJitter(
    const std::vector<float>& lum_img,
    int ww, int wh,
    float cx, float cy,
    float aw, float ah) const {
    PatchEval best{};
    float best_obj = -1e9f;

    const float coarse_x = std::clamp(aw * 0.083f, 0.7f, 3.0f);
    const float coarse_y = std::clamp(ah * 0.083f, 0.7f, 3.0f);
    const float fine_x = std::clamp(aw * 0.035f, 0.35f, 1.2f);
    const float fine_y = std::clamp(ah * 0.035f, 0.35f, 1.2f);
    const float pad_x = coarse_x + fine_x + 0.15f;
    const float pad_y = coarse_y + fine_y + 0.15f;

    // Fast O(1) bbox precheck: immediately skip dark/normal slots and uniform empty white sky!
    const int bx0 = std::clamp(static_cast<int>(std::floor(cx - aw * 0.60f - pad_x)), 0, ww - 1);
    const int by0 = std::clamp(static_cast<int>(std::floor(cy - ah * 0.60f - pad_y)), 0, wh - 1);
    const int bx1 = std::clamp(static_cast<int>(std::ceil(cx + aw * 0.72f + pad_x)), bx0, ww - 1);
    const int by1 = std::clamp(static_cast<int>(std::ceil(cy + ah * 0.72f + pad_y)), by0, wh - 1);
    float box_min = 255.0f;
    float box_max = 0.0f;
    const float* lm_base = lum_img.data();
    for (int y = by0; y <= by1; ++y) {
        const float* row = lm_base + static_cast<size_t>(y) * static_cast<size_t>(ww);
        for (int x = bx0; x <= bx1; ++x) {
            const float v = row[x];
            if (v < box_min) box_min = v;
            if (v > box_max) box_max = v;
        }
    }
    if (box_max < 220.0f || (box_max - box_min) < 10.0f) return best;

    auto eval_at = [&](float test_cx, float test_cy) {
        const float x0 = test_cx - aw * 0.5f;
        const float y0 = test_cy - ah * 0.5f;
        PatchEval ev = EvalShadowPatchAt(lum_img, ww, wh, x0, y0, aw, ah);
        if (!ev.valid) return;
        const float obj = ev.shape_score + 0.5f * ev.ortho_score;
        if (obj > best_obj) {
            best_obj = obj;
            ev.cx = test_cx;
            ev.cy = test_cy;
            best = ev;
        }
    };

    eval_at(cx, cy);
    if (best.valid && best.shape_score >= 0.78f && best.ortho_score >= 0.65f &&
        best.ortho_margin >= 0.55f && best.contrast >= 14.0f) {
        return best;
    }

    const float coarse_dx[3] = {-coarse_x, 0.0f, coarse_x};
    const float coarse_dy[3] = {-coarse_y, 0.0f, coarse_y};
    for (float dy : coarse_dy) {
        for (float dx : coarse_dx) {
            if (dx == 0.0f && dy == 0.0f) continue;
            eval_at(cx + dx, cy + dy);
        }
    }

    if (best.valid && best.shape_score >= 0.48f &&
        !(best.shape_score >= 0.80f && best.ortho_margin >= 0.55f && best.contrast >= 14.0f)) {
        const float base_cx = best.cx;
        const float base_cy = best.cy;
        const float fine_dx[3] = {-fine_x, 0.0f, fine_x};
        const float fine_dy[3] = {-fine_y, 0.0f, fine_y};
        for (float dy : fine_dy) {
            for (float dx : fine_dx) {
                if (dx == 0.0f && dy == 0.0f) continue;
                eval_at(base_cx + dx, base_cy + dy);
            }
        }
    }
    return best;
}

HudRecognitionResult HudStratagemRecognizer::Recognize(
    const BgraImage& roi,
    int full_screen_w,
    int full_screen_h,
    const StratagemDatabase& db,
    bool force_disruptor_mode,
    const std::vector<HudIconCandidate>* icon_candidates) const {
    HudRecognitionResult res{};
    if (roi.Empty() || full_screen_w < 320 || full_screen_h < 240) return res;

    const auto t0 = std::chrono::steady_clock::now();
    res.red_header_detected = DetectDisruptorRedHeader(roi, full_screen_w, full_screen_h);

    // Downsample 2x (via 2x2 box average) on 4K/high-DPI captures so working arrow glyphs stay ~14-18px.
    const int ds = (full_screen_h >= 1800) ? 2 : 1;
    const int ww = roi.width / ds;
    const int wh = roi.height / ds;
    if (ww < 40 || wh < 40) return res;

    const int eff_screen_w = full_screen_w / ds;
    const int eff_screen_h = full_screen_h / ds;

    // Limit arrow search to the HUD text/arrow column band (skips left icon column & far-right scenery).
    // Bound scan_x0 by eff_screen_h too so 21:9 / 32:9 ultrawide monitors never skip column 0.
    // Derive scan_x1 / scan_y1 from actual ROI ww / wh (capped safely only for full-frame inputs) so
    // wider ROIs for 4:3, 16:10, or HUD Scale up to 1.50x are never needlessly clipped.
    const int scan_x0 = std::clamp(
        static_cast<int>(std::min(eff_screen_w * 0.040f, eff_screen_h * 0.072f)),
        0, ww - 1);
    const int max_hud_x1 = std::min(
        static_cast<int>(eff_screen_w * 0.50f),
        std::max(static_cast<int>(eff_screen_w * 0.42f), static_cast<int>(eff_screen_h * 0.72f)));
    const int scan_x1 = std::clamp(std::min(ww, max_hud_x1), scan_x0 + 1, ww);
    const int scan_y0 = std::clamp(static_cast<int>(eff_screen_h * 0.040f), 0, wh - 1);
    const int max_hud_y1 = static_cast<int>(eff_screen_h * 0.92f);
    const int scan_y1 = std::clamp(std::min(wh, max_hud_y1), scan_y0 + 1, wh);

    const int r_bg = std::max(10, static_cast<int>(eff_screen_h * 0.015f));
    const int pad_x0 = std::max(0, scan_x0 - r_bg);
    const int pad_x1 = std::min(ww, scan_x1 + r_bg);
    const int pad_y0 = std::max(0, scan_y0 - r_bg);
    const int pad_y1 = std::min(wh, scan_y1 + r_bg);

    const size_t grid_n = static_cast<size_t>(ww) * static_cast<size_t>(wh);
    if (scratch_cmin_.size() != grid_n) {
        scratch_cmin_.assign(grid_n, 0.0f);
        scratch_lum_.assign(grid_n, 0.0f);
        scratch_mask_.assign(grid_n, 0);
        scratch_visited_.assign(grid_n, 0);
    } else {
        for (int y = scan_y0; y < scan_y1; ++y) {
            const size_t row_off = static_cast<size_t>(y) * static_cast<size_t>(ww) + static_cast<size_t>(scan_x0);
            const size_t row_len = static_cast<size_t>(scan_x1 - scan_x0);
            std::fill_n(scratch_mask_.data() + row_off, row_len, static_cast<uint8_t>(0));
            std::fill_n(scratch_visited_.data() + row_off, row_len, static_cast<uint8_t>(0));
        }
    }
    auto& cmin_img = scratch_cmin_;
    auto& lum_img = scratch_lum_;
    std::array<int, 256> lum_hist{};
    int scan_pixels = 0;
    int64_t lum_sum = 0;

    const uint8_t* roi_ptr = roi.bgra.data();
    const size_t roi_stride = static_cast<size_t>(roi.width) * 4u;
    for (int y = pad_y0; y < pad_y1; ++y) {
        const bool in_y = (y >= scan_y0 && y < scan_y1);
        float* lum_row = lum_img.data() + static_cast<size_t>(y) * static_cast<size_t>(ww);
        float* cm_row = cmin_img.data() + static_cast<size_t>(y) * static_cast<size_t>(ww);
        if (ds == 2) {
            const uint8_t* s0 = roi_ptr + static_cast<size_t>(y * 2) * roi_stride;
            const uint8_t* s1 = s0 + roi_stride;
            for (int x = 0; x < pad_x1; ++x) {
                const size_t o = static_cast<size_t>(x * 2) * 4u;
                const float b = 0.25f * static_cast<float>(s0[o + 0] + s0[o + 4] + s1[o + 0] + s1[o + 4]);
                const float g = 0.25f * static_cast<float>(s0[o + 1] + s0[o + 5] + s1[o + 1] + s1[o + 5]);
                const float r = 0.25f * static_cast<float>(s0[o + 2] + s0[o + 6] + s1[o + 2] + s1[o + 6]);
                const float yv = 0.299f * r + 0.587f * g + 0.114f * b;
                const float cm = std::min(r, std::min(g, b));
                lum_row[x] = yv;
                cm_row[x] = cm;
                if (in_y && x >= scan_x0 && x < scan_x1) {
                    const int yi = std::clamp(static_cast<int>(yv + 0.5f), 0, 255);
                    ++lum_hist[static_cast<size_t>(yi)];
                    lum_sum += yi;
                    ++scan_pixels;
                }
            }
        } else {
            const uint8_t* s0 = roi_ptr + static_cast<size_t>(y) * roi_stride;
            for (int x = 0; x < pad_x1; ++x) {
                const size_t o = static_cast<size_t>(x) * 4u;
                const float b = static_cast<float>(s0[o + 0]);
                const float g = static_cast<float>(s0[o + 1]);
                const float r = static_cast<float>(s0[o + 2]);
                const float yv = 0.299f * r + 0.587f * g + 0.114f * b;
                const float cm = std::min(r, std::min(g, b));
                lum_row[x] = yv;
                cm_row[x] = cm;
                if (in_y && x >= scan_x0 && x < scan_x1) {
                    const int yi = std::clamp(static_cast<int>(yv + 0.5f), 0, 255);
                    ++lum_hist[static_cast<size_t>(yi)];
                    lum_sum += yi;
                    ++scan_pixels;
                }
            }
        }
    }

    // Integral image of 4*cmin (exact uint32_t for 2x2 box averages, zero precision loss, half the bandwidth of double).
    const int pw = pad_x1 - pad_x0;
    const int ph = pad_y1 - pad_y0;
    const int ii_w = pw + 1;
    const size_t ii_n = static_cast<size_t>(ph + 1) * static_cast<size_t>(ii_w);
    if (scratch_ii_.size() < ii_n) scratch_ii_.resize(ii_n, 0u);
    auto& ii_cmin = scratch_ii_;
    std::fill_n(ii_cmin.data(), static_cast<size_t>(ii_w), 0u);
    for (int y = 0; y < ph; ++y) {
        uint32_t row_acc = 0u;
        const float* src_row = cmin_img.data() + static_cast<size_t>(pad_y0 + y) * static_cast<size_t>(ww) + static_cast<size_t>(pad_x0);
        const uint32_t* prev_ii = ii_cmin.data() + static_cast<size_t>(y) * static_cast<size_t>(ii_w);
        uint32_t* cur_ii = ii_cmin.data() + static_cast<size_t>(y + 1) * static_cast<size_t>(ii_w);
        cur_ii[0] = 0u;
        for (int x = 0; x < pw; ++x) {
            row_acc += static_cast<uint32_t>(src_row[x] * 4.0f + 0.5f);
            cur_ii[x + 1] = prev_ii[x + 1] + row_acc;
        }
    }

    // Adaptive local-contrast seed mask on cmin (immune to blown-out yellow/blue/orange/white skies).
    auto& mask = scratch_mask_;
    int mask_pixels = 0;
    const int full_w_box = 2 * r_bg + 1;
    const int fast_x_start = std::clamp(pad_x0 + r_bg, scan_x0, scan_x1);
    const int fast_x_end = std::clamp(pad_x1 - r_bg, fast_x_start, scan_x1);
    for (int y = scan_y0; y < scan_y1; ++y) {
        const int by0 = std::max(pad_y0, y - r_bg) - pad_y0;
        const int by1 = std::min(pad_y1 - 1, y + r_bg) - pad_y0 + 1;
        const uint32_t* r0 = ii_cmin.data() + static_cast<size_t>(by0) * static_cast<size_t>(ii_w);
        const uint32_t* r1 = ii_cmin.data() + static_cast<size_t>(by1) * static_cast<size_t>(ii_w);
        const int h_box = by1 - by0;
        const float inv_full_area = 0.25f / static_cast<float>(h_box * full_w_box);
        const float* cm_row = cmin_img.data() + static_cast<size_t>(y) * static_cast<size_t>(ww);
        const float* lum_row = lum_img.data() + static_cast<size_t>(y) * static_cast<size_t>(ww);
        uint8_t* mask_row = mask.data() + static_cast<size_t>(y) * static_cast<size_t>(ww);

        auto eval_edge_x = [&](int x) {
            const float cm = cm_row[x];
            if (cm < 100.0f) return;
            const float yv = lum_row[x];
            if (yv < 115.0f) return;
            const int bx0 = std::max(pad_x0, x - r_bg) - pad_x0;
            const int bx1 = std::min(pad_x1 - 1, x + r_bg) - pad_x0 + 1;
            const uint32_t sum4 = r1[bx1] - r0[bx1] - r1[bx0] + r0[bx0];
            const float bg_cmin = static_cast<float>(sum4) * (0.25f / static_cast<float>(h_box * (bx1 - bx0)));
            const float thresh = std::clamp(0.28f * (255.0f - bg_cmin), 2.2f, 32.0f);
            if (cm - bg_cmin >= thresh) {
                mask_row[x] = 1;
                ++mask_pixels;
            }
        };

        for (int x = scan_x0; x < fast_x_start; ++x) eval_edge_x(x);
        for (int x = fast_x_start; x < fast_x_end; ++x) {
            const float cm = cm_row[x];
            if (cm < 100.0f) continue;
            const float yv = lum_row[x];
            if (yv < 115.0f) continue;
            const int bx0 = x - r_bg - pad_x0;
            const int bx1 = bx0 + full_w_box;
            const uint32_t sum4 = r1[bx1] - r0[bx1] - r1[bx0] + r0[bx0];
            const float bg_cmin = static_cast<float>(sum4) * inv_full_area;
            const float thresh = std::clamp(0.28f * (255.0f - bg_cmin), 2.2f, 32.0f);
            if (cm - bg_cmin >= thresh) {
                mask_row[x] = 1;
                ++mask_pixels;
            }
        }
        for (int x = fast_x_end; x < scan_x1; ++x) eval_edge_x(x);
    }

    res.scan_pixels = scan_pixels;
    res.mask_pixels = mask_pixels;
    if (scan_pixels > 0) {
        res.mean_lum = static_cast<float>(lum_sum) / static_cast<float>(scan_pixels);
        auto pct_lum = [&](double frac) -> int {
            const int target = static_cast<int>(std::ceil(static_cast<double>(scan_pixels) * frac));
            int acc = 0;
            for (int v = 0; v < 256; ++v) {
                acc += lum_hist[static_cast<size_t>(v)];
                if (acc >= target) return v;
            }
            return 255;
        };
        res.p50_lum = pct_lum(0.50);
        res.p90_lum = pct_lum(0.90);
        res.p99_lum = pct_lum(0.99);
    }

    // Stage 1: 4-connected components + continuous local-box cmin/lum NCC classification.
    // Supports HUD Scale 0.50x through 1.50x across 720p..4K+ and ultrawide aspect ratios.
    const int min_arrow_px = std::max(6, static_cast<int>(std::round(eff_screen_h * 0.0062f)));
    const int max_arrow_px = std::max(24, static_cast<int>(std::round(eff_screen_h * 0.0420f)));
    const int max_blob_area = max_arrow_px * max_arrow_px * 3;

    auto& visited = scratch_visited_;
    auto& q = scratch_q_;
    if (q.capacity() < 1024) q.reserve(1024);
    std::vector<ArrowBlob> blobs;

    for (int y = scan_y0; y < scan_y1; ++y) {
        const size_t row_off = static_cast<size_t>(y) * static_cast<size_t>(ww);
        for (int x = scan_x0; x < scan_x1; ++x) {
            const size_t start = row_off + static_cast<size_t>(x);
            if (!mask[start] || visited[start]) continue;

            visited[start] = 1;
            q.clear();
            q.push_back((static_cast<uint32_t>(y) << 16) | static_cast<uint32_t>(x));

            int bx0 = x, bx1 = x, by0 = y, by1 = y;
            int area = 0;
            size_t head = 0;
            // Always finish marking the entire connected component visited so huge regions never fracture.
            while (head < q.size()) {
                const uint32_t cur = q[head++];
                const int cx = static_cast<int>(cur & 0xFFFFu);
                const int cy = static_cast<int>(cur >> 16);
                ++area;
                if (cx < bx0) bx0 = cx;
                if (cx > bx1) bx1 = cx;
                if (cy < by0) by0 = cy;
                if (cy > by1) by1 = cy;

                const size_t cur_idx = static_cast<size_t>(cy) * static_cast<size_t>(ww) + static_cast<size_t>(cx);
                if (cx + 1 < scan_x1 && mask[cur_idx + 1] && !visited[cur_idx + 1]) {
                    visited[cur_idx + 1] = 1;
                    q.push_back((static_cast<uint32_t>(cy) << 16) | static_cast<uint32_t>(cx + 1));
                }
                if (cx - 1 >= scan_x0 && mask[cur_idx - 1] && !visited[cur_idx - 1]) {
                    visited[cur_idx - 1] = 1;
                    q.push_back((static_cast<uint32_t>(cy) << 16) | static_cast<uint32_t>(cx - 1));
                }
                if (cy + 1 < scan_y1 && mask[cur_idx + static_cast<size_t>(ww)] && !visited[cur_idx + static_cast<size_t>(ww)]) {
                    visited[cur_idx + static_cast<size_t>(ww)] = 1;
                    q.push_back((static_cast<uint32_t>(cy + 1) << 16) | static_cast<uint32_t>(cx));
                }
                if (cy - 1 >= scan_y0 && mask[cur_idx - static_cast<size_t>(ww)] && !visited[cur_idx - static_cast<size_t>(ww)]) {
                    visited[cur_idx - static_cast<size_t>(ww)] = 1;
                    q.push_back((static_cast<uint32_t>(cy - 1) << 16) | static_cast<uint32_t>(cx));
                }
            }

            if (area > max_blob_area) continue;
            const int bw = bx1 - bx0 + 1;
            const int bh = by1 - by0 + 1;
            if (bw < min_arrow_px || bh < min_arrow_px || bw > max_arrow_px || bh > max_arrow_px) continue;

            const float aspect = static_cast<float>(bw) / static_cast<float>(bh);
            if (aspect < 0.65f || aspect > 1.50f) continue;

            const float fill = static_cast<float>(area) / static_cast<float>(bw * bh);
            if (fill < 0.28f || fill > 0.80f) continue;

            const PatchEval ev = EvalPatchAt(cmin_img, lum_img, ww, wh,
                                             static_cast<float>(bx0), static_cast<float>(by0),
                                             static_cast<float>(bw), static_cast<float>(bh));
            if (ev.valid && ev.shape_score >= 0.70f && ev.ortho_score >= 0.25f && ev.ortho_margin >= 0.22f) {
                ArrowBlob ab{};
                ab.x0 = bx0;
                ab.y0 = by0;
                ab.x1 = bx1;
                ab.y1 = by1;
                ab.w = static_cast<float>(bw);
                ab.h = static_cast<float>(bh);
                ab.cx = static_cast<float>(bx0 + bx1 + 1) * 0.5f;
                ab.cy = static_cast<float>(by0 + by1 + 1) * 0.5f;
                ab.dir = ev.dir;
                ab.score = ev.shape_score;
                ab.ortho = ev.ortho_score;
                ab.margin = ev.ortho_margin;
                ab.core_cmin = ev.core_cmin;
                blobs.push_back(ab);
            }
        }
    }

    // Helper to group Stage-1 confirmed arrow blobs into horizontal rows.
    struct ArrowRow {
        std::vector<ArrowBlob> arrows;
        float mean_cy = 0.0f;
        float mean_h = 0.0f;
    };
    std::vector<ArrowRow> rows;
    std::vector<ArrowRow*> good_rows;

    auto group_blobs_into_rows = [&]() {
        rows.clear();
        good_rows.clear();
        std::sort(blobs.begin(), blobs.end(), [](const ArrowBlob& a, const ArrowBlob& b) {
            return a.cy < b.cy;
        });
        for (const auto& b : blobs) {
            bool placed = false;
            for (auto& row : rows) {
                if (std::fabs(b.cy - row.mean_cy) <= row.mean_h * 0.65f &&
                    std::fabs(b.h - row.mean_h) <= row.mean_h * 0.45f) {
                    const float n = static_cast<float>(row.arrows.size());
                    row.mean_cy = (row.mean_cy * n + b.cy) / (n + 1.0f);
                    row.mean_h = (row.mean_h * n + b.h) / (n + 1.0f);
                    row.arrows.push_back(b);
                    placed = true;
                    break;
                }
            }
            if (!placed) {
                ArrowRow nr;
                nr.mean_cy = b.cy;
                nr.mean_h = b.h;
                nr.arrows.push_back(b);
                rows.push_back(std::move(nr));
            }
        }
        for (auto& row : rows) {
            if (row.arrows.size() < 2) continue;
            std::sort(row.arrows.begin(), row.arrows.end(), [](const ArrowBlob& a, const ArrowBlob& b) {
                return a.cx < b.cx;
            });

            const float side = std::max(1.0f, row.mean_h);
            // Deduplicate overlapping detections on the same arrow slot.
            std::vector<ArrowBlob> dedup;
            dedup.reserve(row.arrows.size());
            for (const auto& b : row.arrows) {
                if (!dedup.empty() && (b.cx - dedup.back().cx) < 0.80f * side) {
                    if (b.score > dedup.back().score) dedup.back() = b;
                } else {
                    dedup.push_back(b);
                }
            }
            if (dedup.size() < 2) {
                row.arrows = std::move(dedup);
                continue;
            }

            // Enforce plausible horizontal neighbor spacing (<= 4.6 * side allows up to 2 occluded slots
            // while isolating stray scenery blobs far away so they cannot hijack col0_cx or anchor_y).
            size_t best_start = 0;
            size_t best_len = 0;
            float best_score_sum = -1.0f;
            size_t seg_start = 0;
            while (seg_start < dedup.size()) {
                size_t seg_end = seg_start + 1;
                while (seg_end < dedup.size() &&
                       (dedup[seg_end].cx - dedup[seg_end - 1].cx) <= 4.6f * side) {
                    ++seg_end;
                }
                const size_t seg_len = seg_end - seg_start;
                bool valid_seg = (seg_len >= 2);
                if (seg_len == 2) {
                    const float dx = dedup[seg_start + 1].cx - dedup[seg_start].cx;
                    if (dx < 0.95f * side || dx > 3.5f * side) valid_seg = false;
                }
                if (valid_seg) {
                    float score_sum = 0.0f;
                    for (size_t i = seg_start; i < seg_end; ++i) score_sum += dedup[i].score;
                    if (seg_len > best_len || (seg_len == best_len && score_sum > best_score_sum)) {
                        best_start = seg_start;
                        best_len = seg_len;
                        best_score_sum = score_sum;
                    }
                }
                seg_start = seg_end;
            }

            if (best_len >= 2) {
                row.arrows.assign(dedup.begin() + static_cast<ptrdiff_t>(best_start),
                                  dedup.begin() + static_cast<ptrdiff_t>(best_start + best_len));
                float sum_cy = 0.0f;
                float sum_h = 0.0f;
                for (const auto& a : row.arrows) {
                    sum_cy += a.cy;
                    sum_h += a.h;
                }
                const float inv_n = 1.0f / static_cast<float>(row.arrows.size());
                row.mean_cy = sum_cy * inv_n;
                row.mean_h = sum_h * inv_n;
                good_rows.push_back(&row);
            } else {
                row.arrows.clear();
            }
        }
    };

    group_blobs_into_rows();

    // Stage 1B (Whiteout Dark-Shadow Fallback): ONLY activated on HDR-clipped bright gray/white skies
    // when normal positive-contrast Stage 1 found fewer than 2 rows. Zero cost / zero impact on normal scenes!
    if (res.p90_lum >= 225 && good_rows.size() < 2) {
        const int scan_h = scan_y1 - scan_y0;
        const int scan_w = scan_x1 - scan_x0;
        if (scratch_shadow_mask_.size() != static_cast<size_t>(scan_w) * static_cast<size_t>(scan_h)) {
            scratch_shadow_mask_.assign(static_cast<size_t>(scan_w) * static_cast<size_t>(scan_h), 0);
        } else {
            std::fill(scratch_shadow_mask_.begin(), scratch_shadow_mask_.end(), static_cast<uint8_t>(0));
        }

        std::vector<int> row_cnt(static_cast<size_t>(scan_h), 0);
        for (int y = scan_y0; y < scan_y1; ++y) {
            const int by0 = std::max(pad_y0, y - r_bg) - pad_y0;
            const int by1 = std::min(pad_y1 - 1, y + r_bg) - pad_y0 + 1;
            const uint32_t* r0 = ii_cmin.data() + static_cast<size_t>(by0) * static_cast<size_t>(ii_w);
            const uint32_t* r1 = ii_cmin.data() + static_cast<size_t>(by1) * static_cast<size_t>(ii_w);
            const int h_box = by1 - by0;
            const float inv_full_area = 0.25f / static_cast<float>(h_box * full_w_box);
            const float* lum_row = lum_img.data() + static_cast<size_t>(y) * static_cast<size_t>(ww);
            uint8_t* sm_row = scratch_shadow_mask_.data() + static_cast<size_t>(y - scan_y0) * static_cast<size_t>(scan_w);
            int cnt = 0;
            for (int x = scan_x0; x < scan_x1; ++x) {
                float bg_cmin = 0.0f;
                if (x >= fast_x_start && x < fast_x_end) {
                    const int bx0 = x - r_bg - pad_x0;
                    const int bx1 = bx0 + full_w_box;
                    const uint32_t sum4 = r1[bx1] - r0[bx1] - r1[bx0] + r0[bx0];
                    bg_cmin = static_cast<float>(sum4) * inv_full_area;
                } else {
                    const int bx0 = std::max(pad_x0, x - r_bg) - pad_x0;
                    const int bx1 = std::min(pad_x1 - 1, x + r_bg) - pad_x0 + 1;
                    const uint32_t sum4 = r1[bx1] - r0[bx1] - r1[bx0] + r0[bx0];
                    bg_cmin = static_cast<float>(sum4) * (0.25f / static_cast<float>(h_box * (bx1 - bx0)));
                }
                if (bg_cmin >= 215.0f && (bg_cmin - lum_row[x]) >= 9.0f) {
                    sm_row[x - scan_x0] = 1;
                    ++cnt;
                }
            }
            row_cnt[static_cast<size_t>(y - scan_y0)] = cnt;
        }

        std::vector<int> col_cnt(static_cast<size_t>(scan_w), 0);
        const size_t before_sh_blobs = blobs.size();
        int dy = 0;
        while (dy < scan_h) {
            if (row_cnt[static_cast<size_t>(dy)] < 3) {
                ++dy;
                continue;
            }
            const int b0 = dy;
            while (dy < scan_h && row_cnt[static_cast<size_t>(dy)] >= 3) ++dy;
            const int b1 = dy - 1;
            const int bh = b1 - b0 + 1;
            if (bh < min_arrow_px - 2 || bh > max_arrow_px + std::max(6, max_arrow_px / 4)) continue;

            const float cy_est = static_cast<float>(scan_y0) + 0.5f * static_cast<float>(b0 + b1 + 1) -
                                 std::max(1.0f, static_cast<float>(bh) * 0.065f);
            const float aw_est = std::clamp(static_cast<float>(bh) * 0.94f,
                                            static_cast<float>(min_arrow_px),
                                            static_cast<float>(max_arrow_px));
            const int max_sh_gap = std::max(3, static_cast<int>(std::round(aw_est * 0.22f)));
            const int min_rw = std::max(3, static_cast<int>(std::round(aw_est * 0.25f)));
            const int max_rw = max_arrow_px + std::max(8, max_arrow_px / 3);

            std::fill(col_cnt.begin(), col_cnt.end(), 0);
            for (int ry = b0; ry <= b1; ++ry) {
                const uint8_t* sm_row = scratch_shadow_mask_.data() + static_cast<size_t>(ry) * static_cast<size_t>(scan_w);
                for (int rx = 0; rx < scan_w; ++rx) {
                    col_cnt[static_cast<size_t>(rx)] += sm_row[rx];
                }
            }

            // Walk horizontal shadow runs (merging scaled internal gaps) and test shadow templates.
            int rx = 0;
            while (rx < scan_w) {
                if (col_cnt[static_cast<size_t>(rx)] == 0) {
                    ++rx;
                    continue;
                }
                const int rx0 = rx;
                int rx1 = rx;
                int gap = 0;
                while (rx < scan_w) {
                    if (col_cnt[static_cast<size_t>(rx)] > 0) {
                        rx1 = rx;
                        gap = 0;
                    } else {
                        ++gap;
                        if (gap > max_sh_gap) break;
                    }
                    ++rx;
                }
                const int rw = rx1 - rx0 + 1;
                if (rw < min_rw || rw > max_rw) continue;

                const float cx_a = static_cast<float>(scan_x0 + rx1) - 0.58f * aw_est;
                PatchEval best_ev = ScoreShadowSlotWithJitter(lum_img, ww, wh, cx_a, cy_est, aw_est, aw_est);
                if (rw >= static_cast<int>(0.65f * aw_est)) {
                    const float cx_b = static_cast<float>(scan_x0) + 0.5f * static_cast<float>(rx0 + rx1 + 1) - 0.08f * aw_est;
                    if (std::fabs(cx_b - cx_a) > std::max(1.0f, aw_est * 0.10f)) {
                        const PatchEval ev_b = ScoreShadowSlotWithJitter(lum_img, ww, wh, cx_b, cy_est, aw_est, aw_est);
                        if (ev_b.valid &&
                            (!best_ev.valid ||
                             (ev_b.shape_score + 0.5f * ev_b.ortho_score) > (best_ev.shape_score + 0.5f * best_ev.ortho_score))) {
                            best_ev = ev_b;
                        }
                    }
                }

                if (best_ev.valid && best_ev.shape_score >= 0.58f && best_ev.ortho_score >= 0.36f &&
                    best_ev.ortho_margin >= 0.28f && best_ev.contrast >= 8.0f) {
                    bool dup = false;
                    for (auto& existing : blobs) {
                        if (std::fabs(existing.cx - best_ev.cx) < 0.72f * aw_est &&
                            std::fabs(existing.cy - best_ev.cy) < 0.72f * aw_est) {
                            dup = true;
                            break;
                        }
                    }
                    if (!dup) {
                        ArrowBlob ab{};
                        ab.w = aw_est;
                        ab.h = aw_est;
                        ab.cx = best_ev.cx;
                        ab.cy = best_ev.cy;
                        ab.x0 = std::clamp(static_cast<int>(std::lround(best_ev.cx - aw_est * 0.5f)), 0, ww - 1);
                        ab.y0 = std::clamp(static_cast<int>(std::lround(best_ev.cy - aw_est * 0.5f)), 0, wh - 1);
                        ab.x1 = std::clamp(static_cast<int>(std::lround(best_ev.cx + aw_est * 0.5f)) - 1, ab.x0, ww - 1);
                        ab.y1 = std::clamp(static_cast<int>(std::lround(best_ev.cy + aw_est * 0.5f)) - 1, ab.y0, wh - 1);
                        ab.dir = best_ev.dir;
                        ab.score = best_ev.shape_score;
                        ab.ortho = best_ev.ortho_score;
                        ab.margin = best_ev.ortho_margin;
                        ab.core_cmin = best_ev.core_cmin;
                        blobs.push_back(ab);
                    }
                }
            }
        }

        if (blobs.size() > before_sh_blobs) {
            group_blobs_into_rows();
        }
    }

    res.detected_arrow_blobs = static_cast<int>(blobs.size());
    res.debug_blobs.reserve(blobs.size());
    for (const auto& b : blobs) {
        res.debug_blobs.push_back({
            b.x0 * ds,
            b.y0 * ds,
            (b.x1 + 1) * ds - 1,
            (b.y1 + 1) * ds - 1,
            b.dir,
            b.score,
            b.margin,
        });
    }
    res.candidate_rows = static_cast<int>(rows.size());

    // Stage 2: Estimate HD2's strict 2D arrow grid (arrow size, pitch_x, col0_cx, pitch_y)
    // and decode every slot directly via threshold-free continuous NCC (+ whiteout shadow fallback).
    bool using_fallback_grid = false;
    float med_side = 0.0f;
    float pitch_x = 0.0f;
    float pitch_y = 0.0f;
    float col0_cx = 0.0f;
    bool global_col0_left_verified = false;
    float ref_core_cmin = 220.0f;
    std::vector<float> cand_cys;

    auto eval_slot_strong = [&](float cx, float cy, bool fallback_mode, PatchEval& out_ev) -> bool {
        out_ev = ScoreSlotWithJitter(cmin_img, lum_img, ww, wh, cx, cy, med_side, med_side);
        const float min_sh = fallback_mode ? 0.76f : 0.72f;
        const float min_or = fallback_mode ? 0.34f : 0.30f;
        const float min_mg = fallback_mode ? 0.28f : 0.25f;
        // Relax ref_core_cmin * 0.80 gate for unmistakably crisp arrows so lower rows over dark terrain
        // are not rejected when upper rows sit over a 255 sky.
        const bool cmin_ok = (out_ev.core_cmin >= ref_core_cmin * 0.80f) ||
                             (out_ev.shape_score >= 0.90f && out_ev.contrast >= 18.0f);
        const bool pos_strong = out_ev.valid &&
                                out_ev.shape_score >= min_sh &&
                                out_ev.ortho_score >= min_or &&
                                out_ev.ortho_margin >= min_mg &&
                                cmin_ok;
        if (pos_strong) return true;

        // Whiteout dark-shadow fallback: ONLY triggers on blown-out >=220 bright slots where positive failed.
        const PatchEval sh = ScoreShadowSlotWithJitter(lum_img, ww, wh, cx, cy, med_side, med_side);
        if (sh.valid) {
            const float sh_min_shape = fallback_mode ? 0.56f : 0.50f;
            const float sh_min_ortho = fallback_mode ? 0.38f : 0.32f;
            const float sh_min_margin = fallback_mode ? 0.28f : 0.24f;
            const bool sh_strong = (sh.shape_score >= sh_min_shape &&
                                    sh.ortho_score >= sh_min_ortho &&
                                    sh.ortho_margin >= sh_min_margin &&
                                    sh.contrast >= 7.5f);
            if (sh_strong) {
                out_ev = sh;
                return true;
            }
            if (!out_ev.valid || (sh.shape_score > out_ev.shape_score + 0.08f && sh.ortho_margin > out_ev.ortho_margin)) {
                out_ev = sh;
            }
        }
        return false;
    };

    const uint64_t now_ms = GetTickCount64();
    // HUD grid geometry (pitch_x, pitch_y, col0_cx, anchor_y) stays invariant across a mission as long as
    // resolution & hud_scale do not change (kept up to 10 minutes; ResetGridHint() clears on mission/scale change).
    // Only lighting-dependent ref_core_cmin uses a short 15s TTL.
    const bool grid_geom_fresh = last_grid_.valid &&
                                 (now_ms >= last_grid_.tick_ms) &&
                                 ((now_ms - last_grid_.tick_ms) <= 600000ULL);
    const bool ref_cmin_fresh = last_grid_.valid &&
                                (now_ms >= last_grid_.tick_ms) &&
                                ((now_ms - last_grid_.tick_ms) <= 15000ULL);
    const bool has_same_res_grid = grid_geom_fresh &&
                                   last_grid_.eff_w == eff_screen_w &&
                                   last_grid_.eff_h == eff_screen_h;

    if (!good_rows.empty()) {
        std::vector<float> all_w, all_h, all_core, dxs, left_cxs, row_cys;
        for (const auto* r : good_rows) {
            row_cys.push_back(r->mean_cy);
            for (const auto& a : r->arrows) {
                all_w.push_back(a.w);
                all_h.push_back(a.h);
                all_core.push_back(a.core_cmin);
            }
            if (r->arrows.size() >= 3) {
                left_cxs.push_back(r->arrows[0].cx);
            }
        }
        if (left_cxs.empty()) {
            for (const auto* r : good_rows) left_cxs.push_back(r->arrows[0].cx);
        }

        med_side = 0.5f * (MedianOf(all_w) + MedianOf(all_h));
        ref_core_cmin = MedianOf(all_core);

        for (const auto* r : good_rows) {
            for (size_t i = 0; i + 1 < r->arrows.size(); ++i) {
                const float dx = r->arrows[i + 1].cx - r->arrows[i].cx;
                if (dx >= 1.15f * med_side && dx <= 1.85f * med_side) {
                    dxs.push_back(dx);
                }
            }
        }
        if (!dxs.empty()) {
            pitch_x = MedianOf(dxs);
        } else if (has_same_res_grid &&
                   last_grid_.pitch_x >= 1.15f * med_side && last_grid_.pitch_x <= 1.85f * med_side) {
            pitch_x = last_grid_.pitch_x;
        } else {
            pitch_x = med_side * 1.44f;
        }

        // Cluster leftmost arrow X coordinates to ignore stray outliers while snapping to true column 0.
        // Tighten tolerance so staggered mid-slide rows never average into an unmatchable midpoint.
        std::sort(left_cxs.begin(), left_cxs.end());
        std::vector<std::vector<float>> x_clusters;
        const float cluster_tol = std::min(pitch_x * 0.25f, med_side * 0.35f);
        for (float x : left_cxs) {
            if (!x_clusters.empty() && std::fabs(x - MedianOf(x_clusters.back())) <= cluster_tol) {
                x_clusters.back().push_back(x);
            } else {
                x_clusters.push_back({x});
            }
        }
        size_t max_cl_size = 0;
        for (const auto& cl : x_clusters) max_cl_size = std::max(max_cl_size, cl.size());
        if (max_cl_size == 1) {
            const ArrowRow* best_r = good_rows[0];
            for (const auto* r : good_rows) {
                if (r->arrows.size() > best_r->arrows.size()) best_r = r;
            }
            col0_cx = best_r->arrows[0].cx;
        } else {
            const size_t min_consensus = std::max<size_t>(2, (max_cl_size + 1) / 2);
            const std::vector<float>* chosen_cluster = &x_clusters[0];
            for (const auto& cl : x_clusters) {
                if (cl.size() >= min_consensus) {
                    chosen_cluster = &cl;
                    break;
                }
            }
            col0_cx = MedianOf(*chosen_cluster);
        }

        // Leftward col0 verification: walk all the way to x=1.0 (beyond scan_x0) so mid-slide arrows
        // are recovered intact, and verify the column left of col0_cx is truly empty.
        std::sort(row_cys.begin(), row_cys.end());
        std::vector<float> probe_cys;
        for (const auto* r : good_rows) {
            const float rel = (r->arrows[0].cx - col0_cx) / pitch_x;
            const float rr = std::round(rel);
            if (rr >= 0.0f && std::fabs(rel - rr) <= 0.22f) {
                probe_cys.push_back(r->mean_cy);
            }
        }
        if (probe_cys.empty()) probe_cys = row_cys;
        global_col0_left_verified = false;
        for (int step = 0; step < 6; ++step) {
            const float prev_cx = col0_cx - pitch_x;
            if (prev_cx - med_side * 0.5f < 1.0f) {
                global_col0_left_verified = false;
                break;
            }
            int hits_left = 0;
            for (float cy : probe_cys) {
                PatchEval ev{};
                if (eval_slot_strong(prev_cx, cy, false, ev)) {
                    ++hits_left;
                }
            }
            if (hits_left >= std::max(1, static_cast<int>((probe_cys.size() + 1) / 2))) {
                col0_cx = prev_cx;
            } else {
                global_col0_left_verified = true;
                break;
            }
        }

        // Estimate vertical row pitch_y across all consecutive detected rows (handling cooldown gaps of 2x/3x).
        std::vector<float> dys;
        for (size_t i = 0; i + 1 < row_cys.size(); ++i) {
            const float dy_row = row_cys[i + 1] - row_cys[i];
            const int mult = std::max(1, static_cast<int>(std::lround(dy_row / (med_side * 3.35f))));
            const float est = dy_row / static_cast<float>(mult);
            if (est >= 2.7f * med_side && est <= 4.1f * med_side) {
                dys.push_back(est);
            }
        }
        if (!dys.empty()) {
            pitch_y = MedianOf(dys);
        } else if (has_same_res_grid &&
                   last_grid_.pitch_y >= 2.7f * med_side && last_grid_.pitch_y <= 4.1f * med_side) {
            pitch_y = last_grid_.pitch_y;
        } else {
            pitch_y = med_side * 3.35f;
        }

        // Pick anchor_y via vertical phase consensus, preferring rows with >=3 blobs so a stray 2-blob row
        // cannot hijack the vertical grid phase.
        std::vector<const ArrowRow*> anchor_pool;
        for (const auto* r : good_rows) {
            if (r->arrows.size() >= 3) anchor_pool.push_back(r);
        }
        if (anchor_pool.empty()) anchor_pool.assign(good_rows.begin(), good_rows.end());

        float anchor_y = anchor_pool.front()->mean_cy;
        int best_align_score = -1;
        size_t best_anchor_arrows = 0;
        for (const auto* cand : anchor_pool) {
            int align_score = 0;
            for (const auto* other : good_rows) {
                const float rel = (other->mean_cy - cand->mean_cy) / pitch_y;
                const float err = std::fabs(rel - std::round(rel));
                if (err <= 0.25f) {
                    align_score += static_cast<int>(other->arrows.size());
                }
            }
            if (align_score > best_align_score ||
                (align_score == best_align_score && cand->arrows.size() > best_anchor_arrows) ||
                (align_score == best_align_score && cand->arrows.size() == best_anchor_arrows &&
                 cand->mean_cy < anchor_y)) {
                best_align_score = align_score;
                best_anchor_arrows = cand->arrows.size();
                anchor_y = cand->mean_cy;
            }
        }

        // Build candidate row Ys: keep all detected rows + probe any missed grid rows above/between/below.
        cand_cys = row_cys;
        for (int k = -8; k <= 12; ++k) {
            const float cy = anchor_y + static_cast<float>(k) * pitch_y;
            if (cy < static_cast<float>(scan_y0) + med_side || cy > static_cast<float>(scan_y1) - med_side) {
                continue;
            }
            bool exists = false;
            for (float ey : cand_cys) {
                if (std::fabs(cy - ey) <= pitch_y * 0.40f) {
                    exists = true;
                    break;
                }
            }
            if (!exists) cand_cys.push_back(cy);
        }
        std::sort(cand_cys.begin(), cand_cys.end());
    } else if (has_same_res_grid) {
        // Extreme whiteout fallback: probe the previously verified same-resolution HUD grid directly.
        using_fallback_grid = true;
        med_side = last_grid_.med_side;
        pitch_x = last_grid_.pitch_x;
        pitch_y = last_grid_.pitch_y;
        col0_cx = last_grid_.col0_cx;
        global_col0_left_verified = true;
        ref_core_cmin = ref_cmin_fresh ? last_grid_.ref_core_cmin : 220.0f;
        for (int k = -8; k <= 12; ++k) {
            const float cy = last_grid_.anchor_y + static_cast<float>(k) * pitch_y;
            if (cy < static_cast<float>(scan_y0) + med_side || cy > static_cast<float>(scan_y1) - med_side) {
                continue;
            }
            cand_cys.push_back(cy);
        }
    } else {
        res.elapsed_ms = std::chrono::duration<double, std::milli>(
                             std::chrono::steady_clock::now() - t0).count();
        res.ok = false;
        return res;
    }

    // Decode every candidate row slot-by-slot using continuous local NCC (+ whiteout shadow fallback) + DB matching.
    // Pass 1 collects intact raw_slots BEFORE any DB-prefix trailing trim so Cognitive Disruptor detection sees
    // the unmodified arrows; Pass 2 decides disruptor_detected and finalizes every row cleanly.
    struct SlotRes {
        PatchEval ev;
        bool strong = false;
    };
    struct CandidateRow {
        float refined_cy = 0.0f;
        std::vector<SlotRes> raw_slots;  // Intact observed slots prior to optional non-disruptor trim/extension
        SlotRes trailing_weak{};
        bool has_trailing_weak = false;
        BgraImage icon;
        StratagemColor obs_color = StratagemColor::Unknown;
        BidirectionalMatch bm{};
        bool extended_with_trailing_weak = false;
        std::vector<Direction> orig_raw_code;
        float orig_min_sc = 0.0f;
        bool orig_all_valid = false;
        bool orig_all_strong = false;
        bool orig_any_shadow = false;
        bool row_left_verified = true;
        bool icon_clipped = false;
        bool shifted_left = false;
        bool has_interior_blank_gap = false;
        int icon_feat_count = 0;
        std::array<std::array<float, 16 * 16>, 5> icon_feats{};
    };

    auto build_icon_shift_feats = [](const BgraImage& ic,
                                     std::array<std::array<float, 16 * 16>, 5>& out_feats) -> int {
        if (ic.Empty() || ic.width < 24 || ic.height < 24) return 0;
        int cnt = 0;
        const float fw = static_cast<float>(ic.width);
        const float fh = static_cast<float>(ic.height);
        if (BuildCurtainIconFeature16(ic, 0.0f, 0.0f, fw, fh, out_feats[static_cast<size_t>(cnt)])) {
            ++cnt;
        }
        const float sw = fw * 0.96f;
        const float sh = fh * 0.96f;
        const float cx0 = (fw - sw) * 0.5f;
        const float cy0 = (fh - sh) * 0.5f;
        const float dx = fw * 0.04f;
        const float dy = fh * 0.04f;
        const float offsets[4][2] = {{-dx, 0.0f}, {dx, 0.0f}, {0.0f, -dy}, {0.0f, dy}};
        for (const auto& off : offsets) {
            if (cnt < 5 &&
                BuildCurtainIconFeature16(ic, cx0 + off[0], cy0 + off[1], sw, sh,
                                          out_feats[static_cast<size_t>(cnt)])) {
                ++cnt;
            }
        }
        return cnt;
    };

    auto build_obs_vec = [](const std::vector<SlotRes>& src, size_t count) {
        std::vector<HudSlotObservation> obs;
        obs.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            HudSlotObservation o{};
            o.valid = src[i].ev.valid;
            o.strong = src[i].strong;
            o.crisp = src[i].strong && !src[i].ev.from_shadow &&
                      src[i].ev.shape_score >= 0.84f && src[i].ev.ortho_margin >= 0.42f;
            o.best_dir = src[i].ev.dir;
            o.dir_scores = src[i].ev.dir_scores;
            obs.push_back(o);
        }
        return obs;
    };

    std::vector<CandidateRow> cand_rows;
    cand_rows.reserve(cand_cys.size());
    int crisp_unknown_rows = 0;
    int color_conflict_rows = 0;
    int icon_code_conflict_rows = 0;
    int crisp_clean_exact_rows = 0;

    for (float cy : cand_cys) {
        const ArrowRow* matched_row = nullptr;
        float best_dy = pitch_y * 0.35f;
        for (const auto* r : good_rows) {
            const float dy = std::fabs(cy - r->mean_cy);
            if (dy <= best_dy) {
                best_dy = dy;
                matched_row = r;
            }
        }

        float row_col0_cx = col0_cx;
        bool row_left_verified = global_col0_left_verified;
        if (matched_row && !matched_row->arrows.empty()) {
            const float r0_cx = matched_row->arrows[0].cx;
            const float col_delta = (r0_cx - col0_cx) / pitch_x;
            const float col_round = std::round(col_delta);
            const bool in_phase = (std::fabs(r0_cx - col0_cx) <= 1.8f) ||
                                  (col_round >= 0.0f && std::fabs(col_delta - col_round) <= 0.22f);
            if (!in_phase) {
                row_col0_cx = r0_cx;
                row_left_verified = false;
                for (int step = 0; step < 6; ++step) {
                    const float prev_cx = row_col0_cx - pitch_x;
                    if (prev_cx - med_side * 0.5f < 1.0f) {
                        row_left_verified = false;
                        break;
                    }
                    PatchEval ev{};
                    if (eval_slot_strong(prev_cx, cy, false, ev) &&
                        ev.shape_score >= 0.78f && ev.ortho_margin >= 0.30f) {
                        row_col0_cx = prev_cx;
                    } else {
                        row_left_verified = true;
                        break;
                    }
                }
            }
        }

        std::vector<SlotRes> raw_slots;
        int consecutive_misses = 0;

        for (int k = 0; k < 12; ++k) {
            const float cx = row_col0_cx + static_cast<float>(k) * pitch_x;
            if (cx + med_side * 0.6f >= static_cast<float>(scan_x1)) break;

            PatchEval ev{};
            const bool is_strong = eval_slot_strong(cx, cy, using_fallback_grid, ev);
            if (is_strong) {
                raw_slots.push_back({ev, true});
                consecutive_misses = 0;
            } else {
                raw_slots.push_back({ev, false});
                ++consecutive_misses;
                if (consecutive_misses >= 2 && k >= 2) break;
            }
        }

        // Preserve the immediately-following valid weak slot (if any) in case an occluded last arrow
        // (e.g. ping crosshair or cloud edge) dipped slightly below the strong threshold.
        SlotRes trailing_weak{};
        bool has_trailing_weak = false;
        while (!raw_slots.empty() && !raw_slots.back().strong) {
            trailing_weak = raw_slots.back();
            has_trailing_weak = trailing_weak.ev.valid && trailing_weak.ev.shape_score >= 0.48f;
            raw_slots.pop_back();
        }
        int strong_count = 0;
        bool has_interior_blank_gap = false;
        bool seen_strong_before = false;
        float strong_min_sh = 1.0f;
        for (size_t si = 0; si < raw_slots.size(); ++si) {
            const auto& s = raw_slots[si];
            if (s.strong) {
                ++strong_count;
                seen_strong_before = true;
                if (s.ev.valid) strong_min_sh = std::min(strong_min_sh, s.ev.shape_score);
            } else if (seen_strong_before && si + 1 < raw_slots.size() &&
                       (!s.ev.valid || s.ev.shape_score < 0.42f)) {
                has_interior_blank_gap = true;
            }
        }
        // Only flag mid-wipe blank gap when surrounding arrows are unmistakably crisp (not blurred/occluded).
        if (strong_min_sh < 0.78f || strong_count < 2) {
            has_interior_blank_gap = false;
        }
        const int min_strong = using_fallback_grid ? 3 : 2;
        if (raw_slots.size() < 2 || strong_count < min_strong) continue;
        if (raw_slots.size() == 2 && (using_fallback_grid || strong_count < 2)) continue;

        // Compute refined row Y from strong slots for pixel-accurate icon cropping.
        float sum_cy = 0.0f;
        for (const auto& s : raw_slots) {
            if (s.strong) sum_cy += s.ev.cy;
        }
        const float refined_cy = sum_cy / static_cast<float>(strong_count);

        // Crop live stratagem icon to the left of column 0 using verified HD2 proportions:
        // icon_side ~ 2.82 * arrow_h, icon_right ~ first_arrow_x0 - 1.62 * arrow_h, icon_bottom ~ arrow_y1 + 0.14 * arrow_h.
        const float ha = med_side * static_cast<float>(ds);
        const float first_arrow_x0 = (row_col0_cx - med_side * 0.5f) * static_cast<float>(ds);
        const float arrow_y1 = (refined_cy + med_side * 0.5f) * static_cast<float>(ds);
        const int icon_side = std::max(24, static_cast<int>(std::lround(ha * 2.82f)));
        const int icon_x1 = static_cast<int>(std::lround(first_arrow_x0 - ha * 1.62f));
        const int icon_y1 = static_cast<int>(std::lround(arrow_y1 + ha * 0.14f));
        const int icon_x0 = icon_x1 - icon_side;
        const int icon_y0 = icon_y1 - icon_side;

        const bool icon_clipped = (icon_x0 < 2);
        const bool shifted_left =
            icon_clipped ||
            (!using_fallback_grid && has_same_res_grid && row_col0_cx < last_grid_.col0_cx - pitch_x * 0.65f);

        BgraImage icon{};
        StratagemColor obs_color = StratagemColor::Unknown;
        if (!icon_clipped) {
            icon = CropAndResizeIcon(roi, icon_x0, icon_y0, icon_side, icon_side, 96);
            obs_color = ClassifyIconBorderColor(icon);
        }

        float orig_min_sc = 1.0f;
        float orig_min_margin = 10.0f;
        bool orig_all_valid = true;
        bool orig_all_strong = true;
        bool orig_any_shadow = false;
        std::vector<Direction> orig_raw_code;
        std::vector<float> orig_scores;
        orig_raw_code.reserve(raw_slots.size());
        orig_scores.reserve(raw_slots.size());
        for (const auto& s : raw_slots) {
            if (!s.strong) orig_all_strong = false;
            if (s.ev.from_shadow) orig_any_shadow = true;
            if (s.ev.valid) {
                orig_raw_code.push_back(s.ev.dir);
                orig_scores.push_back(s.ev.shape_score);
                if (s.ev.shape_score < orig_min_sc) orig_min_sc = s.ev.shape_score;
                if (s.ev.ortho_margin < orig_min_margin) orig_min_margin = s.ev.ortho_margin;
            } else {
                orig_all_valid = false;
                orig_raw_code.push_back(Direction::Up);
                orig_scores.push_back(0.0f);
                orig_min_sc = 0.0f;
                orig_min_margin = 0.0f;
            }
        }

        BidirectionalMatch bm{};
        bool extended_with_trailing_weak = false;
        if (raw_slots.size() >= 3) {
            bm = db.MatchHudSlots(build_obs_vec(raw_slots, raw_slots.size()), obs_color);
        }

        // If trimming a weak trailing slot missed an exact DB entry, test restoring that trailing slot.
        if ((!bm.matched || bm.fuzzy_repaired) && has_trailing_weak) {
            std::vector<SlotRes> ext = raw_slots;
            ext.push_back(trailing_weak);
            const BidirectionalMatch bm_ext = db.MatchHudSlots(build_obs_vec(ext, ext.size()), obs_color);
            if (bm_ext.matched && !bm_ext.fuzzy_repaired) {
                bm = bm_ext;
                extended_with_trailing_weak = true;
            }
        }

        // Allow 2-arrow codes ONLY on exact high-confidence DB match (preserve >=3 for fuzzy/unknown).
        if (raw_slots.size() == 2 && !bm.matched) {
            if (!using_fallback_grid && !orig_any_shadow && orig_all_strong &&
                orig_min_sc >= 0.80f && orig_min_margin >= 0.35f) {
                const BidirectionalMatch bm2 = db.MatchHudSequence(orig_raw_code, orig_scores, obs_color, -1.0f);
                if (bm2.matched && !bm2.fuzzy_repaired) {
                    bm = bm2;
                }
            }
            if (!bm.matched || bm.fuzzy_repaired) continue;
        }

        int icon_feat_count = 0;
        std::array<std::array<float, 16 * 16>, 5> icon_feats{};
        bool icon_code_conflict = false;
        if (icon_candidates && !icon_candidates->empty() && !icon_clipped && !icon.Empty()) {
            icon_feat_count = build_icon_shift_feats(icon, icon_feats);
            if (icon_feat_count > 0 && !using_fallback_grid && !orig_any_shadow &&
                orig_all_strong && orig_min_sc >= 0.78f && obs_color != StratagemColor::Unknown) {
                float best_isim = -1.0f;
                float second_isim = -1.0f;
                int best_ci = -1;
                for (size_t ci = 0; ci < icon_candidates->size(); ++ci) {
                    const auto& ic = (*icon_candidates)[ci];
                    if (ic.feat_count <= 0) continue;
                    if (ic.color != StratagemColor::Unknown && ic.color != obs_color) continue;
                    float sim = -1.0f;
                    for (int rf = 0; rf < icon_feat_count; ++rf) {
                        for (int cf = 0; cf < ic.feat_count; ++cf) {
                            const float sc = DotN(icon_feats[static_cast<size_t>(rf)],
                                                  ic.feats[static_cast<size_t>(cf)]);
                            if (sc > sim) sim = sc;
                        }
                    }
                    if (sim > best_isim) {
                        second_isim = best_isim;
                        best_isim = sim;
                        best_ci = static_cast<int>(ci);
                    } else if (sim > second_isim) {
                        second_isim = sim;
                    }
                }
                if (best_ci >= 0) {
                    const auto& best_cand = (*icon_candidates)[static_cast<size_t>(best_ci)];
                    const float margin = (second_isim > -0.5f) ? (best_isim - second_isim) : 1.0f;
                    const bool high_conf_icon =
                        (best_cand.is_mission_known && best_isim >= 0.52f && margin >= 0.08f) ||
                        (best_isim >= 0.64f && margin >= 0.10f);
                    if (high_conf_icon && !best_cand.canonical_code.empty() &&
                        orig_raw_code != best_cand.canonical_code) {
                        icon_code_conflict = true;
                        ++icon_code_conflict_rows;
                    }
                }
            }
        }

        if (bm.matched && bm.entry) {
            if (obs_color != StratagemColor::Unknown &&
                bm.entry->color != StratagemColor::Unknown &&
                obs_color != bm.entry->color &&
                res.p90_lum < 235) {
                ++color_conflict_rows;
            }
            if (!bm.fuzzy_repaired && !extended_with_trailing_weak && !icon_code_conflict &&
                orig_all_strong && !orig_any_shadow && orig_min_sc >= 0.78f &&
                obs_color != StratagemColor::Unknown &&
                bm.entry->color != StratagemColor::Unknown &&
                obs_color == bm.entry->color) {
                ++crisp_clean_exact_rows;
            }
        } else if (!using_fallback_grid && !orig_any_shadow && orig_all_strong && orig_min_sc >= 0.78f) {
            ++crisp_unknown_rows;
        }

        CandidateRow cr{};
        cr.refined_cy = refined_cy;
        cr.raw_slots = std::move(raw_slots);
        cr.trailing_weak = trailing_weak;
        cr.has_trailing_weak = has_trailing_weak;
        cr.icon = std::move(icon);
        cr.obs_color = obs_color;
        cr.bm = bm;
        cr.extended_with_trailing_weak = extended_with_trailing_weak;
        cr.orig_raw_code = std::move(orig_raw_code);
        cr.orig_min_sc = orig_min_sc;
        cr.orig_all_valid = orig_all_valid;
        cr.orig_all_strong = orig_all_strong;
        cr.orig_any_shadow = orig_any_shadow;
        cr.row_left_verified = row_left_verified;
        cr.icon_clipped = icon_clipped;
        cr.shifted_left = shifted_left;
        cr.has_interior_blank_gap = has_interior_blank_gap;
        cr.icon_feat_count = icon_feat_count;
        cr.icon_feats = icon_feats;
        cand_rows.push_back(std::move(cr));
    }

    res.crisp_unknown_rows = crisp_unknown_rows;
    res.color_conflict_rows = color_conflict_rows;
    res.icon_code_conflict_rows = icon_code_conflict_rows;
    res.crisp_clean_exact_rows = crisp_clean_exact_rows;

    bool any_unverified_left = false;
    bool any_shifted_left = false;
    bool all_rows_db_matched = !cand_rows.empty();
    for (const auto& cr : cand_rows) {
        if (!cr.row_left_verified) any_unverified_left = true;
        if (cr.shifted_left) any_shifted_left = true;
        if (!cr.bm.matched) all_rows_db_matched = false;
    }

    if (any_unverified_left) {
        res.hud_sliding_in = true;
        res.ok = false;
        res.auto_disruptor_detected = false;
        res.disruptor_detected = false;
        res.items.clear();
        res.elapsed_ms = std::chrono::duration<double, std::milli>(
                             std::chrono::steady_clock::now() - t0).count();
        return res;
    }

    if (any_shifted_left) {
        if (force_disruptor_mode || res.red_header_detected || crisp_unknown_rows > 0 ||
            color_conflict_rows > 0 || icon_code_conflict_rows > 0 || !all_rows_db_matched) {
            res.hud_sliding_in = true;
            res.ok = false;
            res.auto_disruptor_detected = false;
            res.disruptor_detected = false;
            res.items.clear();
            res.elapsed_ms = std::chrono::duration<double, std::milli>(
                                 std::chrono::steady_clock::now() - t0).count();
            return res;
        }
        res.pre_recognized_mid_slide = true;
    }

    // Illuminate Cognitive Disruptor detection:
    // auto_disruptor_detected is true ONLY when this frame itself contains fresh scramble/color/icon-code conflict evidence
    // (used by the caller to refresh the 20s sticky window without self-renewing on low-CD/glare frames).
    // Never trigger Cognitive Disruptor on a mid-slide frame.
    const bool auto_disruptor = ShouldTriggerAutoDisruptor(
        any_shifted_left, res.red_header_detected, crisp_unknown_rows,
        color_conflict_rows, icon_code_conflict_rows, crisp_clean_exact_rows, cand_rows.size());
    res.auto_disruptor_detected = auto_disruptor;
    res.disruptor_detected = !any_shifted_left && (auto_disruptor || (force_disruptor_mode && crisp_clean_exact_rows < 2));

    // In Disruptor mode, an interior blank gap surrounded by crisp arrows is a direct mid-wipe signature.
    if (res.disruptor_detected) {
        for (const auto& cr : cand_rows) {
            if (cr.has_interior_blank_gap) {
                res.wipe_in_progress_detected = true;
                break;
            }
        }
    }

    // Optimal 1-to-1 icon identity matching for accepted Cognitive Disruptor rows (restores real names & pinned angles!).
    std::vector<int> disruptor_icon_match(cand_rows.size(), -1);
    if (res.disruptor_detected && icon_candidates && !icon_candidates->empty() && !cand_rows.empty()) {
        const size_t R = cand_rows.size();
        const size_t C = icon_candidates->size();
        std::vector<std::vector<float>> raw_isim(R, std::vector<float>(C, -1.0f));
        std::vector<std::vector<float>> tot_sc(R, std::vector<float>(C, -10.0f));

        for (size_t ri = 0; ri < R; ++ri) {
            const auto& cr = cand_rows[ri];
            if (cr.icon_feat_count <= 0) continue;
            for (size_t ci = 0; ci < C; ++ci) {
                const auto& cand = (*icon_candidates)[ci];
                if (cand.feat_count <= 0) continue;
                // Hard color gate: never match a Green sentry icon to a Red eagle icon!
                if (cr.obs_color != StratagemColor::Unknown &&
                    cand.color != StratagemColor::Unknown &&
                    cr.obs_color != cand.color) {
                    continue;
                }
                float sim = -1.0f;
                for (int rf = 0; rf < cr.icon_feat_count; ++rf) {
                    for (int cf = 0; cf < cand.feat_count; ++cf) {
                        const float sc = DotN(cr.icon_feats[static_cast<size_t>(rf)],
                                              cand.feats[static_cast<size_t>(cf)]);
                        if (sc > sim) sim = sc;
                    }
                }
                raw_isim[ri][ci] = sim;
                const float min_req = cand.is_mission_known ? 0.42f : 0.60f;
                if (sim >= min_req) {
                    float bonus = cand.is_mission_known ? 0.12f : 0.0f;
                    if (cr.obs_color != StratagemColor::Unknown && cr.obs_color == cand.color) {
                        bonus += 0.03f;
                    }
                    tot_sc[ri][ci] = sim + bonus;
                }
            }
        }

        struct IconPair {
            size_t ri = 0;
            size_t ci = 0;
            float tot = -10.0f;
            float isim = -1.0f;
        };
        std::vector<IconPair> pairs;
        for (size_t ri = 0; ri < R; ++ri) {
            for (size_t ci = 0; ci < C; ++ci) {
                if (tot_sc[ri][ci] > 0.0f) {
                    pairs.push_back({ri, ci, tot_sc[ri][ci], raw_isim[ri][ci]});
                }
            }
        }
        std::sort(pairs.begin(), pairs.end(), [](const IconPair& a, const IconPair& b) {
            return a.tot > b.tot;
        });

        std::vector<bool> row_used(R, false);
        std::vector<bool> cand_used(C, false);
        for (const auto& p : pairs) {
            if (row_used[p.ri] || cand_used[p.ci]) continue;
            const auto& cand = (*icon_candidates)[p.ci];
            float second_tot = -10.0f;
            float second_isim = -1.0f;
            for (size_t cj = 0; cj < C; ++cj) {
                if (cj == p.ci || cand_used[cj]) continue;
                if (tot_sc[p.ri][cj] > second_tot) second_tot = tot_sc[p.ri][cj];
                if (raw_isim[p.ri][cj] > second_isim) second_isim = raw_isim[p.ri][cj];
            }
            const float margin = (second_tot > -5.0f) ? (p.tot - second_tot) : 1.0f;
            const float imargin = (second_isim > -0.5f) ? (p.isim - second_isim) : 1.0f;
            const float req_margin = cand.is_mission_known ? 0.040f : 0.080f;
            if (margin < req_margin && imargin < req_margin) continue;

            row_used[p.ri] = true;
            cand_used[p.ci] = true;
            disruptor_icon_match[p.ri] = static_cast<int>(p.ci);
        }
    }

    std::vector<float> verified_row_cys;
    for (size_t ri = 0; ri < cand_rows.size(); ++ri) {
        auto& cr = cand_rows[ri];
        if (!res.disruptor_detected) {
            float min_sc = cr.orig_min_sc;
            if (cr.extended_with_trailing_weak) {
                cr.raw_slots.push_back(cr.trailing_weak);
                if (cr.trailing_weak.ev.valid) {
                    min_sc = std::min(min_sc, cr.trailing_weak.ev.shape_score);
                } else {
                    min_sc = 0.0f;
                }
            }

            // Deferred trailing-noise trim (ONLY when NOT in Disruptor mode): if a noisy scenery edge
            // appended 1 weak trailing slot past a valid DB code, drop it when prefix exact-matches DB.
            if (!cr.bm.matched && cr.raw_slots.size() >= 4) {
                std::vector<float> earlier_sh;
                for (size_t i = 0; i + 1 < cr.raw_slots.size(); ++i) {
                    if (cr.raw_slots[i].ev.valid) earlier_sh.push_back(cr.raw_slots[i].ev.shape_score);
                }
                const float last_sh = cr.raw_slots.back().ev.valid ? cr.raw_slots.back().ev.shape_score : 0.0f;
                if (!earlier_sh.empty() && last_sh < MedianOf(earlier_sh) - 0.12f) {
                    const BidirectionalMatch bm_trim =
                        db.MatchHudSlots(build_obs_vec(cr.raw_slots, cr.raw_slots.size() - 1), cr.obs_color);
                    if (bm_trim.matched && !bm_trim.fuzzy_repaired) {
                        cr.bm = bm_trim;
                        cr.raw_slots.pop_back();
                        min_sc = 1.0f;
                        for (const auto& s : cr.raw_slots) {
                            min_sc = s.ev.valid ? std::min(min_sc, s.ev.shape_score) : 0.0f;
                        }
                    }
                }
            }

            WheelItem item{};
            item.icon = std::move(cr.icon);
            item.min_arrow_score = min_sc;

            if (cr.bm.matched && cr.bm.entry) {
                item.stratagem_id = cr.bm.entry->id;
                item.name_zh = cr.bm.entry->name_zh;
                item.name_en = cr.bm.entry->name_en;
                item.display_name = cr.bm.entry->DisplayName();
                item.code = cr.bm.entry->code;
                // Prefer authoritative DB color so bright yellow/orange sky glare never mis-tints blue/green icons.
                item.color = (cr.bm.entry->color != StratagemColor::Unknown) ? cr.bm.entry->color : cr.obs_color;
                item.db_verified = true;
                item.fuzzy_repaired = cr.bm.fuzzy_repaired;
                item.unknown_new = false;
                res.items.push_back(std::move(item));
                res.item_row_cys.push_back(cr.refined_cy);
                verified_row_cys.push_back(cr.refined_cy);
            } else if (cr.raw_slots.size() >= 3 && !using_fallback_grid &&
                       !cr.orig_any_shadow && cr.orig_all_strong && cr.orig_min_sc >= 0.75f) {
                // Day-0 unknown/new stratagem: pass through live!
                item.stratagem_id = "hud_" + CodeToString(cr.orig_raw_code);
                item.name_zh = std::string("未知新战备 ") + CodeToArrowsUtf8(cr.orig_raw_code);
                item.name_en = std::string("Unknown ") + CodeToArrowsUtf8(cr.orig_raw_code);
                item.display_name = item.name_zh;
                item.code = cr.orig_raw_code;
                item.color = (cr.obs_color != StratagemColor::Unknown) ? cr.obs_color : StratagemColor::Yellow;
                item.db_verified = false;
                item.unknown_new = true;
                res.items.push_back(std::move(item));
                res.item_row_cys.push_back(cr.refined_cy);
                verified_row_cys.push_back(cr.refined_cy);
            }
        } else {
            // Disruptor active: keep raw observed codes intact (never DB-prefix trim, revert ALL fuzzy-repaired rows,
            // reject any row with invalid/fabricated Up slots, and require shadow-fallback rows >= 0.62f or crisp >= 0.75f).
            const bool exact_unmodified_db_match =
                cr.bm.matched && cr.bm.entry && !cr.bm.fuzzy_repaired && !cr.extended_with_trailing_weak;
            if (!ShouldAcceptDisruptorRow(cr.raw_slots.size(),
                                          cr.orig_all_valid,
                                          cr.orig_all_strong,
                                          cr.orig_any_shadow,
                                          using_fallback_grid,
                                          cr.orig_min_sc,
                                          exact_unmodified_db_match)) {
                continue;
            }

            WheelItem item{};
            item.icon = std::move(cr.icon);
            item.min_arrow_score = cr.orig_min_sc;
            item.code = cr.orig_raw_code;
            item.fuzzy_repaired = false;
            item.db_verified = false;
            item.scrambled_live = true;

            const int matched_ci = (ri < disruptor_icon_match.size()) ? disruptor_icon_match[ri] : -1;
            if (matched_ci >= 0 && icon_candidates &&
                static_cast<size_t>(matched_ci) < icon_candidates->size()) {
                const auto& cand = (*icon_candidates)[static_cast<size_t>(matched_ci)];
                item.stratagem_id = cand.stratagem_id;
                item.name_zh = cand.name_zh;
                item.name_en = cand.name_en;
                item.display_name = !cand.name_zh.empty() ? cand.name_zh : cand.name_en;
                item.color = (cand.color != StratagemColor::Unknown)
                                 ? cand.color
                                 : ((cr.obs_color != StratagemColor::Unknown) ? cr.obs_color : StratagemColor::Yellow);
                item.unknown_new = false;
            } else {
                if (cr.obs_color != StratagemColor::Unknown) {
                    item.color = cr.obs_color;
                } else if (cr.bm.matched && cr.bm.entry && cr.bm.entry->color != StratagemColor::Unknown) {
                    item.color = cr.bm.entry->color;
                } else {
                    item.color = StratagemColor::Yellow;
                }
                item.stratagem_id = "hud_" + CodeToString(item.code);
                item.name_zh = std::string("干扰实时码");
                item.name_en = std::string("Scrambled");
                item.display_name = item.name_zh;
                item.unknown_new = true;
            }
            res.items.push_back(std::move(item));
            res.item_row_cys.push_back(cr.refined_cy);
            verified_row_cys.push_back(cr.refined_cy);
        }
    }

    // Update cached same-resolution grid geometry whenever Stage 1+2 cleanly verified settled HUD rows.
    if (!using_fallback_grid && !any_shifted_left && !verified_row_cys.empty() &&
        (verified_row_cys.size() >= 2 || !grid_geom_fresh ||
         last_grid_.eff_w != eff_screen_w || last_grid_.eff_h != eff_screen_h)) {
        last_grid_.valid = true;
        last_grid_.tick_ms = GetTickCount64();
        last_grid_.eff_w = eff_screen_w;
        last_grid_.eff_h = eff_screen_h;
        last_grid_.med_side = med_side;
        last_grid_.pitch_x = pitch_x;
        last_grid_.pitch_y = pitch_y;
        last_grid_.col0_cx = col0_cx;
        last_grid_.anchor_y = verified_row_cys.front();
        last_grid_.ref_core_cmin = ref_core_cmin;
    }

    // Export grid geometry for Phase-2 async cooldown calibration (including all-cooldown fallback frames
    // when a fresh same-resolution grid is available).
    if (!any_shifted_left && !verified_row_cys.empty()) {
        res.grid.valid = true;
        res.grid.used_fallback_grid = using_fallback_grid;
        res.grid.ds = ds;
        res.grid.eff_w = eff_screen_w;
        res.grid.eff_h = eff_screen_h;
        res.grid.med_side = med_side;
        res.grid.pitch_x = pitch_x;
        res.grid.pitch_y = pitch_y;
        res.grid.col0_cx = col0_cx;
        res.grid.anchor_y = verified_row_cys.front();
    } else if (!any_shifted_left && has_same_res_grid) {
        res.grid.valid = true;
        res.grid.used_fallback_grid = true;
        res.grid.ds = ds;
        res.grid.eff_w = eff_screen_w;
        res.grid.eff_h = eff_screen_h;
        res.grid.med_side = last_grid_.med_side;
        res.grid.pitch_x = last_grid_.pitch_x;
        res.grid.pitch_y = last_grid_.pitch_y;
        res.grid.col0_cx = last_grid_.col0_cx;
        res.grid.anchor_y = last_grid_.anchor_y;
    }

    res.elapsed_ms = std::chrono::duration<double, std::milli>(
                         std::chrono::steady_clock::now() - t0).count();
    res.ok = !res.items.empty();
    return res;
}

}  // namespace hd2
