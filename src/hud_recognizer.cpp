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

BgraImage HudStratagemRecognizer::CropAndResizeIcon(const BgraImage& src, int x, int y, int w, int h, int dst_size) {
    BgraImage out;
    if (src.Empty() || w <= 0 || h <= 0 || dst_size <= 0) return out;

    const int cx0 = std::clamp(x, 0, src.width - 1);
    const int cy0 = std::clamp(y, 0, src.height - 1);
    const int cx1 = std::clamp(x + w, cx0 + 1, src.width);
    const int cy1 = std::clamp(y + h, cy0 + 1, src.height);
    const int cw = cx1 - cx0;
    const int ch = cy1 - cy0;

    out.width = dst_size;
    out.height = dst_size;
    out.bgra.resize(static_cast<size_t>(dst_size) * static_cast<size_t>(dst_size) * 4u);

    for (int dy = 0; dy < dst_size; ++dy) {
        const float fy = (static_cast<float>(dy) + 0.5f) * static_cast<float>(ch) / static_cast<float>(dst_size) - 0.5f;
        const int sy0 = std::clamp(static_cast<int>(std::floor(fy)), 0, ch - 1);
        const int sy1 = std::min(sy0 + 1, ch - 1);
        const float wy = std::clamp(fy - static_cast<float>(sy0), 0.0f, 1.0f);

        for (int dx = 0; dx < dst_size; ++dx) {
            const float fx = (static_cast<float>(dx) + 0.5f) * static_cast<float>(cw) / static_cast<float>(dst_size) - 0.5f;
            const int sx0 = std::clamp(static_cast<int>(std::floor(fx)), 0, cw - 1);
            const int sx1 = std::min(sx0 + 1, cw - 1);
            const float wx = std::clamp(fx - static_cast<float>(sx0), 0.0f, 1.0f);

            const auto sample = [&](int rx, int ry, int c) -> float {
                const size_t idx = (static_cast<size_t>(cy0 + ry) * static_cast<size_t>(src.width) +
                                    static_cast<size_t>(cx0 + rx)) * 4u + static_cast<size_t>(c);
                return static_cast<float>(src.bgra[idx]);
            };

            const size_t dst_idx = (static_cast<size_t>(dy) * static_cast<size_t>(dst_size) +
                                    static_cast<size_t>(dx)) * 4u;
            for (int c = 0; c < 3; ++c) {
                const float top = sample(sx0, sy0, c) * (1.0f - wx) + sample(sx1, sy0, c) * wx;
                const float bot = sample(sx0, sy1, c) * (1.0f - wx) + sample(sx1, sy1, c) * wx;
                out.bgra[dst_idx + c] = static_cast<uint8_t>(std::clamp(std::lround(top * (1.0f - wy) + bot * wy), 0l, 255l));
            }
            out.bgra[dst_idx + 3] = 255;
        }
    }
    return out;
}

StratagemColor HudStratagemRecognizer::ClassifyIconBorderColor(const BgraImage& icon) {
    if (icon.Empty() || icon.width < 16 || icon.height < 16) return StratagemColor::Unknown;

    // Sample the outer border frame (top + left + right edges, avoiding bottom-right white count badge).
    int red_votes = 0;
    int blue_votes = 0;
    int green_votes = 0;
    int yellow_votes = 0;

    const int band = std::max(3, icon.width / 10);
    for (int y = 0; y < icon.height; ++y) {
        for (int x = 0; x < icon.width; ++x) {
            const bool on_border = (y < band) || (x < band) || (x >= icon.width - band && y < icon.height / 2);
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

    // Exact bounding-box precheck over all coarse+fine jitter offsets (+-1.7px).
    // Immediately prunes dark/empty rows and completely flat regions before any 16x16 sampling.
    const int bx0 = std::clamp(static_cast<int>(std::floor(cx - aw * 0.5f - 1.8f)), 0, ww - 1);
    const int by0 = std::clamp(static_cast<int>(std::floor(cy - ah * 0.5f - 1.8f)), 0, wh - 1);
    const int bx1 = std::clamp(static_cast<int>(std::ceil(cx + aw * 0.5f + 1.8f)), bx0, ww - 1);
    const int by1 = std::clamp(static_cast<int>(std::ceil(cy + ah * 0.5f + 1.8f)), by0, wh - 1);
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

    // Coarse 3x3 search across +-1.2px (skipping already-evaluated center)
    constexpr float kCoarse[3] = {-1.2f, 0.0f, 1.2f};
    for (float dy : kCoarse) {
        for (float dx : kCoarse) {
            if (dx == 0.0f && dy == 0.0f) continue;
            eval_at(cx + dx, cy + dy);
        }
    }

    // Fine +-0.5px refinement around the coarse winner (skip when coarse already locked a razor-sharp arrow)
    if (best.valid && best.shape_score >= 0.55f &&
        !(best.shape_score >= 0.91f && best.ortho_margin >= 0.55f && best.contrast >= 18.0f)) {
        const float base_cx = best.cx;
        const float base_cy = best.cy;
        constexpr float kFine[3] = {-0.5f, 0.0f, 0.5f};
        for (float dy : kFine) {
            for (float dx : kFine) {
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

    // Fast O(1) bbox precheck: immediately skip dark/normal slots and uniform empty white sky!
    const int bx0 = std::clamp(static_cast<int>(std::floor(cx - aw * 0.60f - 1.8f)), 0, ww - 1);
    const int by0 = std::clamp(static_cast<int>(std::floor(cy - ah * 0.60f - 1.8f)), 0, wh - 1);
    const int bx1 = std::clamp(static_cast<int>(std::ceil(cx + aw * 0.72f + 1.8f)), bx0, ww - 1);
    const int by1 = std::clamp(static_cast<int>(std::ceil(cy + ah * 0.72f + 1.8f)), by0, wh - 1);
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

    constexpr float kCoarse[3] = {-1.2f, 0.0f, 1.2f};
    for (float dy : kCoarse) {
        for (float dx : kCoarse) {
            if (dx == 0.0f && dy == 0.0f) continue;
            eval_at(cx + dx, cy + dy);
        }
    }

    if (best.valid && best.shape_score >= 0.48f &&
        !(best.shape_score >= 0.80f && best.ortho_margin >= 0.55f && best.contrast >= 14.0f)) {
        const float base_cx = best.cx;
        const float base_cy = best.cy;
        constexpr float kFine[3] = {-0.5f, 0.0f, 0.5f};
        for (float dy : kFine) {
            for (float dx : kFine) {
                if (dx == 0.0f && dy == 0.0f) continue;
                eval_at(base_cx + dx, base_cy + dy);
            }
        }
    }
    return best;
}

HudRecognitionResult HudStratagemRecognizer::Recognize(const BgraImage& roi,
                                                       int full_screen_w,
                                                       int full_screen_h,
                                                       const StratagemDatabase& db) const {
    HudRecognitionResult res{};
    if (roi.Empty() || full_screen_w < 320 || full_screen_h < 240) return res;

    const auto t0 = std::chrono::steady_clock::now();

    // Downsample 2x (via 2x2 box average) on 4K/high-DPI captures so working arrow glyphs stay ~14-18px.
    const int ds = (full_screen_h >= 1800) ? 2 : 1;
    const int ww = roi.width / ds;
    const int wh = roi.height / ds;
    if (ww < 40 || wh < 40) return res;

    const int eff_screen_w = full_screen_w / ds;
    const int eff_screen_h = full_screen_h / ds;

    // Limit arrow search to the HUD text/arrow column band (skips left icon column & far-right scenery).
    // Bound scan_x0 by eff_screen_h too so 21:9 / 32:9 ultrawide monitors never skip column 0.
    const int scan_x0 = std::clamp(
        static_cast<int>(std::min(eff_screen_w * 0.042f, eff_screen_h * 0.075f)),
        0, ww - 1);
    const int scan_x1 = std::clamp(static_cast<int>(eff_screen_w * 0.250f), scan_x0 + 1, ww);
    const int scan_y0 = std::clamp(static_cast<int>(eff_screen_h * 0.045f), 0, wh - 1);
    const int scan_y1 = std::clamp(static_cast<int>(eff_screen_h * 0.650f), scan_y0 + 1, wh);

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
            for (int x = pad_x0; x < pad_x1; ++x) {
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
            for (int x = pad_x0; x < pad_x1; ++x) {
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
    const bool full_x_pad = (scan_x0 - r_bg >= pad_x0) && (scan_x1 - 1 + r_bg < pad_x1);
    const int full_w_box = 2 * r_bg + 1;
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
        if (full_x_pad) {
            for (int x = scan_x0; x < scan_x1; ++x) {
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
        } else {
            for (int x = scan_x0; x < scan_x1; ++x) {
                const float cm = cm_row[x];
                if (cm < 100.0f) continue;
                const float yv = lum_row[x];
                if (yv < 115.0f) continue;
                const int bx0 = std::max(pad_x0, x - r_bg) - pad_x0;
                const int bx1 = std::min(pad_x1 - 1, x + r_bg) - pad_x0 + 1;
                const uint32_t sum4 = r1[bx1] - r0[bx1] - r1[bx0] + r0[bx0];
                const float bg_cmin = static_cast<float>(sum4) * (0.25f / static_cast<float>(h_box * (bx1 - bx0)));
                const float thresh = std::clamp(0.28f * (255.0f - bg_cmin), 2.2f, 32.0f);
                if (cm - bg_cmin >= thresh) {
                    mask_row[x] = 1;
                    ++mask_pixels;
                }
            }
        }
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
    const int min_arrow_px = std::max(7, static_cast<int>(eff_screen_h * 0.0085f));
    const int max_arrow_px = std::max(18, static_cast<int>(eff_screen_h * 0.0250f));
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
            if (row.arrows.size() >= 2) {
                std::sort(row.arrows.begin(), row.arrows.end(), [](const ArrowBlob& a, const ArrowBlob& b) {
                    return a.cx < b.cx;
                });
                good_rows.push_back(&row);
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
                if (full_x_pad) {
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
            if (bh < min_arrow_px - 2 || bh > max_arrow_px + 6) continue;

            const float cy_est = static_cast<float>(scan_y0) + 0.5f * static_cast<float>(b0 + b1 + 1) - 1.0f;
            const float aw_est = std::clamp(static_cast<float>(bh) * 0.94f,
                                            static_cast<float>(min_arrow_px),
                                            static_cast<float>(max_arrow_px));

            std::fill(col_cnt.begin(), col_cnt.end(), 0);
            for (int ry = b0; ry <= b1; ++ry) {
                const uint8_t* sm_row = scratch_shadow_mask_.data() + static_cast<size_t>(ry) * static_cast<size_t>(scan_w);
                for (int rx = 0; rx < scan_w; ++rx) {
                    col_cnt[static_cast<size_t>(rx)] += sm_row[rx];
                }
            }

            // Walk horizontal shadow runs (merging <= 3px internal gaps) and test shadow templates.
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
                        if (gap > 3) break;
                    }
                    ++rx;
                }
                const int rw = rx1 - rx0 + 1;
                if (rw < 4 || rw > max_arrow_px + 8) continue;

                const float cx_a = static_cast<float>(scan_x0 + rx1) - 0.58f * aw_est;
                PatchEval best_ev = ScoreShadowSlotWithJitter(lum_img, ww, wh, cx_a, cy_est, aw_est, aw_est);
                if (rw >= static_cast<int>(0.65f * aw_est)) {
                    const float cx_b = static_cast<float>(scan_x0) + 0.5f * static_cast<float>(rx0 + rx1 + 1) - 0.08f * aw_est;
                    if (std::fabs(cx_b - cx_a) > 1.5f) {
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
    float ref_core_cmin = 220.0f;
    std::vector<float> cand_cys;

    auto eval_slot_strong = [&](float cx, float cy, bool fallback_mode, PatchEval& out_ev) -> bool {
        out_ev = ScoreSlotWithJitter(cmin_img, lum_img, ww, wh, cx, cy, med_side, med_side);
        const float min_sh = fallback_mode ? 0.76f : 0.72f;
        const float min_or = fallback_mode ? 0.34f : 0.30f;
        const float min_mg = fallback_mode ? 0.28f : 0.25f;
        const bool pos_strong = out_ev.valid &&
                                out_ev.shape_score >= min_sh &&
                                out_ev.ortho_score >= min_or &&
                                out_ev.ortho_margin >= min_mg &&
                                out_ev.core_cmin >= ref_core_cmin * 0.80f;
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

    const bool has_same_res_grid = last_grid_.valid &&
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
        std::sort(left_cxs.begin(), left_cxs.end());
        std::vector<std::vector<float>> x_clusters;
        for (float x : left_cxs) {
            if (!x_clusters.empty() && std::fabs(x - MedianOf(x_clusters.back())) <= pitch_x * 0.45f) {
                x_clusters.back().push_back(x);
            } else {
                x_clusters.push_back({x});
            }
        }
        const std::vector<float>* chosen_cluster = &x_clusters[0];
        for (const auto& cl : x_clusters) {
            if (cl.size() >= 2) {
                chosen_cluster = &cl;
                break;
            }
        }
        col0_cx = MedianOf(*chosen_cluster);

        // Leftward col0 verification: if Stage-1 missed col 0 on multiple rows (e.g. '就位' fade or bright cliff),
        // probe col0_cx - pitch_x directly via continuous NCC (+ shadow fallback)!
        std::sort(row_cys.begin(), row_cys.end());
        for (int step = 0; step < 2; ++step) {
            const float prev_cx = col0_cx - pitch_x;
            if (prev_cx - med_side * 0.5f < static_cast<float>(scan_x0)) break;
            int hits_left = 0;
            for (float cy : row_cys) {
                PatchEval ev{};
                if (eval_slot_strong(prev_cx, cy, false, ev)) {
                    ++hits_left;
                }
            }
            if (hits_left >= std::max(1, static_cast<int>((row_cys.size() + 1) / 2))) {
                col0_cx = prev_cx;
            } else {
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

        // Build candidate row Ys: keep all detected rows + probe any missed grid rows above/between/below.
        cand_cys = row_cys;
        const float anchor_y = row_cys[0];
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
        ref_core_cmin = last_grid_.ref_core_cmin;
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
    std::vector<float> verified_row_cys;
    struct PendingRowMeta {
        size_t item_index = 0;
        std::vector<Direction> raw_code;
        StratagemColor obs_color = StratagemColor::Yellow;
        bool was_fuzzy = false;
        bool all_strong = false;
        bool any_shadow = false;
        float min_sc = 0.0f;
    };
    std::vector<PendingRowMeta> row_metas;
    int crisp_unknown_rows = 0;
    int color_conflict_rows = 0;

    for (float cy : cand_cys) {
        struct SlotRes {
            PatchEval ev;
            bool strong = false;
        };
        std::vector<SlotRes> raw_slots;
        int consecutive_misses = 0;

        for (int k = 0; k < 10; ++k) {
            const float cx = col0_cx + static_cast<float>(k) * pitch_x;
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
        for (const auto& s : raw_slots) {
            if (s.strong) ++strong_count;
        }
        const int min_strong = using_fallback_grid ? 3 : 2;
        if (raw_slots.size() < 3 || strong_count < min_strong) continue;

        // Compute refined row Y from strong slots for pixel-accurate icon cropping.
        float sum_cy = 0.0f;
        for (const auto& s : raw_slots) {
            if (s.strong) sum_cy += s.ev.cy;
        }
        const float refined_cy = sum_cy / static_cast<float>(strong_count);

        // Crop live stratagem icon to the left of column 0 using verified HD2 proportions:
        // icon_side ~ 2.82 * arrow_h, icon_right ~ first_arrow_x0 - 1.62 * arrow_h, icon_bottom ~ arrow_y1 + 0.14 * arrow_h.
        const float ha = med_side * static_cast<float>(ds);
        const float first_arrow_x0 = (col0_cx - med_side * 0.5f) * static_cast<float>(ds);
        const float arrow_y1 = (refined_cy + med_side * 0.5f) * static_cast<float>(ds);
        const int icon_side = std::max(24, static_cast<int>(std::lround(ha * 2.82f)));
        const int icon_x1 = static_cast<int>(std::lround(first_arrow_x0 - ha * 1.62f));
        const int icon_y1 = static_cast<int>(std::lround(arrow_y1 + ha * 0.14f));
        const int icon_x0 = icon_x1 - icon_side;
        const int icon_y0 = icon_y1 - icon_side;

        BgraImage icon = CropAndResizeIcon(roi, icon_x0, icon_y0, icon_side, icon_side, 96);
        const StratagemColor obs_color = ClassifyIconBorderColor(icon);

        auto build_obs_vec = [&](const std::vector<SlotRes>& src, size_t count) {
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

        BidirectionalMatch bm = db.MatchHudSlots(build_obs_vec(raw_slots, raw_slots.size()), obs_color);

        // If trimming a weak trailing slot missed an exact DB entry, test restoring that trailing slot.
        if ((!bm.matched || bm.fuzzy_repaired) && has_trailing_weak) {
            std::vector<SlotRes> ext = raw_slots;
            ext.push_back(trailing_weak);
            const BidirectionalMatch bm_ext = db.MatchHudSlots(build_obs_vec(ext, ext.size()), obs_color);
            if (bm_ext.matched && !bm_ext.fuzzy_repaired) {
                bm = bm_ext;
                raw_slots = std::move(ext);
                has_trailing_weak = false;
            }
        }

        // If a noisy scenery edge (e.g. tree leaf) appended 1 weak trailing slot past a valid DB code,
        // drop that noticeably weaker trailing slot when the prefix is an exact database match.
        if (!bm.matched && raw_slots.size() >= 4) {
            std::vector<float> earlier_sh;
            for (size_t i = 0; i + 1 < raw_slots.size(); ++i) {
                if (raw_slots[i].ev.valid) earlier_sh.push_back(raw_slots[i].ev.shape_score);
            }
            const float last_sh = raw_slots.back().ev.valid ? raw_slots.back().ev.shape_score : 0.0f;
            if (!earlier_sh.empty() && last_sh < MedianOf(earlier_sh) - 0.12f) {
                const BidirectionalMatch bm_trim = db.MatchHudSlots(build_obs_vec(raw_slots, raw_slots.size() - 1), obs_color);
                if (bm_trim.matched && !bm_trim.fuzzy_repaired) {
                    bm = bm_trim;
                    raw_slots.pop_back();
                }
            }
        }

        float min_sc = 1.0f;
        std::vector<Direction> raw_code;
        bool all_strong = true;
        bool any_shadow = false;
        raw_code.reserve(raw_slots.size());
        for (const auto& s : raw_slots) {
            if (!s.strong) all_strong = false;
            if (s.ev.from_shadow) any_shadow = true;
            if (s.ev.valid) {
                raw_code.push_back(s.ev.dir);
                if (s.ev.shape_score < min_sc) min_sc = s.ev.shape_score;
            } else {
                raw_code.push_back(Direction::Up);
                min_sc = 0.0f;
            }
        }

        WheelItem item{};
        item.icon = std::move(icon);
        item.min_arrow_score = min_sc;

        if (bm.matched && bm.entry) {
            item.stratagem_id = bm.entry->id;
            item.name_zh = bm.entry->name_zh;
            item.name_en = bm.entry->name_en;
            item.display_name = bm.entry->DisplayName();
            item.code = bm.entry->code;
            // Prefer authoritative DB color so bright yellow/orange sky glare never mis-tints blue/green icons.
            item.color = (bm.entry->color != StratagemColor::Unknown) ? bm.entry->color : obs_color;
            item.db_verified = true;
            item.fuzzy_repaired = bm.fuzzy_repaired;
            item.unknown_new = false;
            if (obs_color != StratagemColor::Unknown &&
                bm.entry->color != StratagemColor::Unknown &&
                obs_color != bm.entry->color &&
                res.p90_lum < 235) {
                ++color_conflict_rows;
            }
            const size_t idx = res.items.size();
            res.items.push_back(std::move(item));
            verified_row_cys.push_back(refined_cy);
            row_metas.push_back({idx, raw_code, obs_color, bm.fuzzy_repaired, all_strong, any_shadow, min_sc});
        } else if (!using_fallback_grid && !any_shadow && all_strong && min_sc >= 0.75f) {
            // Day-0 unknown/new stratagem or Illuminate Cognitive Disruptor scrambled code: pass through live!
            item.stratagem_id = "hud_" + CodeToString(raw_code);
            item.name_zh = std::string("未知新战备 ") + CodeToArrowsUtf8(raw_code);
            item.name_en = std::string("Unknown ") + CodeToArrowsUtf8(raw_code);
            item.display_name = item.name_zh;
            item.code = raw_code;
            item.color = (obs_color != StratagemColor::Unknown) ? obs_color : StratagemColor::Yellow;
            item.db_verified = false;
            item.unknown_new = true;
            const size_t idx = res.items.size();
            res.items.push_back(std::move(item));
            verified_row_cys.push_back(refined_cy);
            row_metas.push_back({idx, raw_code, obs_color, false, all_strong, any_shadow, min_sc});
            if (min_sc >= 0.78f) ++crisp_unknown_rows;
        }
    }

    // Illuminate Cognitive Disruptor protection:
    // Triggers when >=2 crisp rows miss DB, OR crisp misses combine with icon-border color conflicts
    // (HD2's Disruptor scrambles codes either into random sequences or into other stratagems' codes).
    if (crisp_unknown_rows >= 2 ||
        (crisp_unknown_rows >= 1 && color_conflict_rows >= 1) ||
        color_conflict_rows >= 2) {
        res.disruptor_detected = true;
        for (const auto& rm : row_metas) {
            if (rm.item_index >= res.items.size()) continue;
            auto& it = res.items[rm.item_index];
            // Revert any fuzzy-repaired crisp row back to its live raw arrows, and preserve live icon border color.
            if (rm.was_fuzzy && rm.all_strong && !rm.any_shadow && rm.min_sc >= 0.75f) {
                it.code = rm.raw_code;
                it.fuzzy_repaired = false;
            }
            if (rm.obs_color != StratagemColor::Unknown) {
                it.color = rm.obs_color;
            }
            it.stratagem_id = "hud_" + CodeToString(it.code);
            it.name_zh = std::string("干扰实时码");
            it.name_en = std::string("Scrambled");
            it.display_name = it.name_zh;
            it.db_verified = false;
            it.unknown_new = true;
        }
    }

    // Update cached same-resolution grid geometry whenever Stage 1+2 cleanly verified HUD rows.
    if (!using_fallback_grid && !verified_row_cys.empty() &&
        (verified_row_cys.size() >= 2 || !last_grid_.valid ||
         last_grid_.eff_w != eff_screen_w || last_grid_.eff_h != eff_screen_h)) {
        last_grid_.valid = true;
        last_grid_.eff_w = eff_screen_w;
        last_grid_.eff_h = eff_screen_h;
        last_grid_.med_side = med_side;
        last_grid_.pitch_x = pitch_x;
        last_grid_.pitch_y = pitch_y;
        last_grid_.col0_cx = col0_cx;
        last_grid_.anchor_y = verified_row_cys.front();
        last_grid_.ref_core_cmin = ref_core_cmin;
    }

    res.elapsed_ms = std::chrono::duration<double, std::milli>(
                         std::chrono::steady_clock::now() - t0).count();
    res.ok = !res.items.empty();
    return res;
}

}  // namespace hd2
