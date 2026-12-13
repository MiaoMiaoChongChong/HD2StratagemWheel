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

void NormalizeZeroMeanUnitNorm(std::array<float, 256>& v) {
    double sum = 0.0;
    for (float x : v) sum += x;
    const double mean = sum / static_cast<double>(v.size());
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

float Dot256(const std::array<float, 256>& a, const std::array<float, 256>& b) {
    float s = 0.0f;
    for (size_t i = 0; i < 256; ++i) s += a[i] * b[i];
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

void SamplePatchBilinear(const std::vector<float>& img, int ww, int wh,
                         float x0, float y0, float bw, float bh,
                         std::array<float, 256>& out) {
    const float max_x = static_cast<float>(ww - 1) - 0.001f;
    const float max_y = static_cast<float>(wh - 1) - 0.001f;
    for (int py = 0; py < 16; ++py) {
        const float fy = std::clamp(y0 + (static_cast<float>(py) + 0.5f) * bh / 16.0f - 0.5f, 0.0f, max_y);
        const int iy0 = static_cast<int>(fy);
        const int iy1 = std::min(iy0 + 1, wh - 1);
        const float wy = fy - static_cast<float>(iy0);
        const size_t row0 = static_cast<size_t>(iy0) * static_cast<size_t>(ww);
        const size_t row1 = static_cast<size_t>(iy1) * static_cast<size_t>(ww);
        for (int px = 0; px < 16; ++px) {
            const float fx = std::clamp(x0 + (static_cast<float>(px) + 0.5f) * bw / 16.0f - 0.5f, 0.0f, max_x);
            const int ix0 = static_cast<int>(fx);
            const int ix1 = std::min(ix0 + 1, ww - 1);
            const float wx = fx - static_cast<float>(ix0);
            const float top = img[row0 + static_cast<size_t>(ix0)] * (1.0f - wx) +
                              img[row0 + static_cast<size_t>(ix1)] * wx;
            const float bot = img[row1 + static_cast<size_t>(ix0)] * (1.0f - wx) +
                              img[row1 + static_cast<size_t>(ix1)] * wx;
            out[static_cast<size_t>(py * 16 + px)] = top * (1.0f - wy) + bot * wy;
        }
    }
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

HudStratagemRecognizer::PatchEval HudStratagemRecognizer::EvalPatch(
    const std::array<float, kTplPixels>& cmin_patch,
    const std::array<float, kTplPixels>& lum_patch) const {
    PatchEval out{};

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
            cs.shapes[d] = Dot256(patch_shape, arrow_templates_[d]);
            const float o_sc = Dot256(patch_res, ortho_templates_[d]);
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
    const ChanScore rl = score_channel(lum_patch);
    if (!rc.valid && !rl.valid) return out;

    // Prefer cmin = min(R,G,B): white arrows peak in all 3 channels while colored bright skies
    // (yellow/blue/orange/green) stay much lower in at least one channel, giving huge SNR and
    // ignoring colored scenery edges. Fall back to lum only on high-cmin neutral white scenes.
    ChanScore chosen = rc.valid ? rc : rl;
    if (rc.valid && rl.valid) {
        const float max_cmin = *std::max_element(cmin_patch.begin(), cmin_patch.end());
        if ((rl.shape + 0.5f * rl.ortho) > (rc.shape + 0.5f * rc.ortho) + 0.08f && max_cmin >= 200.0f) {
            chosen = rl;
        }
    }

    const size_t bd = static_cast<size_t>(chosen.dir);
    const auto& cm = core_indices_[bd];
    const auto& bm = bg_indices_[bd];
    if (cm.empty() || bm.empty()) return out;

    float core_cmin = 0.0f, core_lum = 0.0f;
    for (int idx : cm) {
        core_cmin += cmin_patch[static_cast<size_t>(idx)];
        core_lum += lum_patch[static_cast<size_t>(idx)];
    }
    core_cmin /= static_cast<float>(cm.size());
    core_lum /= static_cast<float>(cm.size());

    float bg_cmin = 0.0f, bg_lum = 0.0f;
    for (int idx : bm) {
        bg_cmin += cmin_patch[static_cast<size_t>(idx)];
        bg_lum += lum_patch[static_cast<size_t>(idx)];
    }
    bg_cmin /= static_cast<float>(bm.size());
    bg_lum /= static_cast<float>(bm.size());

    if (core_cmin < 105.0f || core_lum < 120.0f) return out;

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

    std::array<float, kTplPixels> cp{};
    std::array<float, kTplPixels> lp{};

    auto eval_at = [&](float test_cx, float test_cy) {
        const float x0 = test_cx - aw * 0.5f;
        const float y0 = test_cy - ah * 0.5f;
        if (x0 < 1.0f || y0 < 1.0f || x0 + aw >= static_cast<float>(ww - 1) || y0 + ah >= static_cast<float>(wh - 1)) {
            return;
        }
        SamplePatchBilinear(cmin_img, ww, wh, x0, y0, aw, ah, cp);
        SamplePatchBilinear(lum_img, ww, wh, x0, y0, aw, ah, lp);
        PatchEval ev = EvalPatch(cp, lp);
        if (!ev.valid) return;
        const float obj = ev.shape_score + 0.5f * ev.ortho_score;
        if (obj > best_obj) {
            best_obj = obj;
            ev.cx = test_cx;
            ev.cy = test_cy;
            best = ev;
        }
    };

    // Coarse 3x3 search across +-1.2px
    constexpr float kCoarse[3] = {-1.2f, 0.0f, 1.2f};
    for (float dy : kCoarse) {
        for (float dx : kCoarse) {
            eval_at(cx + dx, cy + dy);
        }
    }

    // Fine +-0.5px refinement around the coarse winner (only when an arrow-like candidate exists)
    if (best.valid && best.shape_score >= 0.55f) {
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
    const int scan_x0 = std::clamp(static_cast<int>(eff_screen_w * 0.042f), 0, ww - 1);
    const int scan_x1 = std::clamp(static_cast<int>(eff_screen_w * 0.250f), scan_x0 + 1, ww);
    const int scan_y0 = std::clamp(static_cast<int>(eff_screen_h * 0.045f), 0, wh - 1);
    const int scan_y1 = std::clamp(static_cast<int>(eff_screen_h * 0.650f), scan_y0 + 1, wh);

    const int r_bg = std::max(10, static_cast<int>(eff_screen_h * 0.015f));
    const int pad_x0 = std::max(0, scan_x0 - r_bg);
    const int pad_x1 = std::min(ww, scan_x1 + r_bg);
    const int pad_y0 = std::max(0, scan_y0 - r_bg);
    const int pad_y1 = std::min(wh, scan_y1 + r_bg);

    std::vector<float> cmin_img(static_cast<size_t>(ww) * static_cast<size_t>(wh), 0.0f);
    std::vector<float> lum_img(static_cast<size_t>(ww) * static_cast<size_t>(wh), 0.0f);
    std::array<int, 256> lum_hist{};
    int scan_pixels = 0;
    int64_t lum_sum = 0;

    for (int y = pad_y0; y < pad_y1; ++y) {
        const bool in_y = (y >= scan_y0 && y < scan_y1);
        for (int x = pad_x0; x < pad_x1; ++x) {
            float r = 0.0f, g = 0.0f, b = 0.0f;
            if (ds == 2) {
                const int sy0 = y * 2;
                const int sx0 = x * 2;
                const size_t i00 = (static_cast<size_t>(sy0) * static_cast<size_t>(roi.width) + static_cast<size_t>(sx0)) * 4u;
                const size_t i01 = i00 + 4u;
                const size_t i10 = i00 + static_cast<size_t>(roi.width) * 4u;
                const size_t i11 = i10 + 4u;
                b = 0.25f * static_cast<float>(roi.bgra[i00 + 0] + roi.bgra[i01 + 0] + roi.bgra[i10 + 0] + roi.bgra[i11 + 0]);
                g = 0.25f * static_cast<float>(roi.bgra[i00 + 1] + roi.bgra[i01 + 1] + roi.bgra[i10 + 1] + roi.bgra[i11 + 1]);
                r = 0.25f * static_cast<float>(roi.bgra[i00 + 2] + roi.bgra[i01 + 2] + roi.bgra[i10 + 2] + roi.bgra[i11 + 2]);
            } else {
                const size_t sidx = (static_cast<size_t>(y) * static_cast<size_t>(roi.width) + static_cast<size_t>(x)) * 4u;
                b = static_cast<float>(roi.bgra[sidx + 0]);
                g = static_cast<float>(roi.bgra[sidx + 1]);
                r = static_cast<float>(roi.bgra[sidx + 2]);
            }
            const float yv = 0.299f * r + 0.587f * g + 0.114f * b;
            const float cm = std::min({r, g, b});

            const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(ww) + static_cast<size_t>(x);
            lum_img[idx] = yv;
            cmin_img[idx] = cm;

            if (in_y && x >= scan_x0 && x < scan_x1) {
                const int yi = std::clamp(static_cast<int>(yv + 0.5f), 0, 255);
                ++lum_hist[static_cast<size_t>(yi)];
                lum_sum += yi;
                ++scan_pixels;
            }
        }
    }

    // Integral image of cmin over [pad_y0..pad_y1, pad_x0..pad_x1] for O(1) local background estimation.
    const int pw = pad_x1 - pad_x0;
    const int ph = pad_y1 - pad_y0;
    const int ii_w = pw + 1;
    std::vector<double> ii_cmin(static_cast<size_t>(ph + 1) * static_cast<size_t>(ii_w), 0.0);
    for (int y = 0; y < ph; ++y) {
        double row_acc = 0.0;
        const size_t src_row = static_cast<size_t>(pad_y0 + y) * static_cast<size_t>(ww) + static_cast<size_t>(pad_x0);
        const size_t prev_ii = static_cast<size_t>(y) * static_cast<size_t>(ii_w);
        const size_t cur_ii = static_cast<size_t>(y + 1) * static_cast<size_t>(ii_w);
        for (int x = 0; x < pw; ++x) {
            row_acc += static_cast<double>(cmin_img[src_row + static_cast<size_t>(x)]);
            ii_cmin[cur_ii + static_cast<size_t>(x + 1)] = ii_cmin[prev_ii + static_cast<size_t>(x + 1)] + row_acc;
        }
    }

    // Adaptive local-contrast seed mask on cmin (immune to blown-out yellow/blue/orange/white skies).
    std::vector<uint8_t> mask(static_cast<size_t>(ww) * static_cast<size_t>(wh), 0);
    int mask_pixels = 0;
    for (int y = scan_y0; y < scan_y1; ++y) {
        const int by0 = std::max(pad_y0, y - r_bg) - pad_y0;
        const int by1 = std::min(pad_y1 - 1, y + r_bg) - pad_y0 + 1;
        const size_t r0 = static_cast<size_t>(by0) * static_cast<size_t>(ii_w);
        const size_t r1 = static_cast<size_t>(by1) * static_cast<size_t>(ii_w);
        const int h_box = by1 - by0;
        for (int x = scan_x0; x < scan_x1; ++x) {
            const int bx0 = std::max(pad_x0, x - r_bg) - pad_x0;
            const int bx1 = std::min(pad_x1 - 1, x + r_bg) - pad_x0 + 1;
            const double sum = ii_cmin[r1 + static_cast<size_t>(bx1)] -
                               ii_cmin[r0 + static_cast<size_t>(bx1)] -
                               ii_cmin[r1 + static_cast<size_t>(bx0)] +
                               ii_cmin[r0 + static_cast<size_t>(bx0)];
            const float bg_cmin = static_cast<float>(sum / static_cast<double>(h_box * (bx1 - bx0)));
            const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(ww) + static_cast<size_t>(x);
            const float cm = cmin_img[idx];
            const float yv = lum_img[idx];
            const float d_cmin = cm - bg_cmin;
            const float thresh = std::clamp(0.28f * (255.0f - bg_cmin), 2.2f, 32.0f);
            if (d_cmin >= thresh && cm >= 100.0f && yv >= 115.0f) {
                mask[idx] = 1;
                ++mask_pixels;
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

    std::vector<uint8_t> visited(mask.size(), 0);
    std::vector<int> q;
    q.reserve(1024);
    std::vector<ArrowBlob> blobs;
    std::array<float, kTplPixels> cp{};
    std::array<float, kTplPixels> lp{};

    for (int y = scan_y0; y < scan_y1; ++y) {
        for (int x = scan_x0; x < scan_x1; ++x) {
            const size_t start = static_cast<size_t>(y) * static_cast<size_t>(ww) + static_cast<size_t>(x);
            if (!mask[start] || visited[start]) continue;

            visited[start] = 1;
            q.clear();
            q.push_back(static_cast<int>(start));

            int bx0 = x, bx1 = x, by0 = y, by1 = y;
            int area = 0;
            size_t head = 0;
            // Always finish marking the entire connected component visited so huge regions never fracture.
            while (head < q.size()) {
                const int cur = q[head++];
                const int cx = cur % ww;
                const int cy = cur / ww;
                ++area;
                if (cx < bx0) bx0 = cx;
                if (cx > bx1) bx1 = cx;
                if (cy < by0) by0 = cy;
                if (cy > by1) by1 = cy;

                const int dirs[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
                for (const auto& d : dirs) {
                    const int nx = cx + d[0];
                    const int ny = cy + d[1];
                    if (nx < scan_x0 || nx >= scan_x1 || ny < scan_y0 || ny >= scan_y1) continue;
                    const size_t nidx = static_cast<size_t>(ny) * static_cast<size_t>(ww) + static_cast<size_t>(nx);
                    if (mask[nidx] && !visited[nidx]) {
                        visited[nidx] = 1;
                        q.push_back(static_cast<int>(nidx));
                    }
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

            SamplePatchBilinear(cmin_img, ww, wh,
                                static_cast<float>(bx0), static_cast<float>(by0),
                                static_cast<float>(bw), static_cast<float>(bh), cp);
            SamplePatchBilinear(lum_img, ww, wh,
                                static_cast<float>(bx0), static_cast<float>(by0),
                                static_cast<float>(bw), static_cast<float>(bh), lp);
            const PatchEval ev = EvalPatch(cp, lp);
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

    // Group Stage-1 confirmed arrow blobs into horizontal rows.
    std::sort(blobs.begin(), blobs.end(), [](const ArrowBlob& a, const ArrowBlob& b) {
        return a.cy < b.cy;
    });

    struct ArrowRow {
        std::vector<ArrowBlob> arrows;
        float mean_cy = 0.0f;
        float mean_h = 0.0f;
    };
    std::vector<ArrowRow> rows;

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
    res.candidate_rows = static_cast<int>(rows.size());

    std::vector<ArrowRow*> good_rows;
    for (auto& row : rows) {
        if (row.arrows.size() >= 2) {
            std::sort(row.arrows.begin(), row.arrows.end(), [](const ArrowBlob& a, const ArrowBlob& b) {
                return a.cx < b.cx;
            });
            good_rows.push_back(&row);
        }
    }

    // Stage 2: Estimate HD2's strict 2D arrow grid (arrow size, pitch_x, col0_cx, pitch_y)
    // and decode every slot directly via threshold-free continuous NCC.
    bool using_fallback_grid = false;
    float med_side = 0.0f;
    float pitch_x = 0.0f;
    float pitch_y = 0.0f;
    float col0_cx = 0.0f;
    float ref_core_cmin = 220.0f;
    std::vector<float> cand_cys;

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
        pitch_x = dxs.empty() ? (med_side * 1.44f) : MedianOf(dxs);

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
        // probe col0_cx - pitch_x directly via continuous NCC!
        std::sort(row_cys.begin(), row_cys.end());
        for (int step = 0; step < 2; ++step) {
            const float prev_cx = col0_cx - pitch_x;
            if (prev_cx - med_side * 0.5f < static_cast<float>(scan_x0)) break;
            int hits_left = 0;
            for (float cy : row_cys) {
                const PatchEval ev = ScoreSlotWithJitter(cmin_img, lum_img, ww, wh, prev_cx, cy, med_side, med_side);
                if (ev.valid && ev.shape_score >= 0.74f && ev.ortho_score >= 0.32f &&
                    ev.ortho_margin >= 0.25f && ev.core_cmin >= ref_core_cmin * 0.80f) {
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
            const float dy = row_cys[i + 1] - row_cys[i];
            const int mult = std::max(1, static_cast<int>(std::lround(dy / (med_side * 3.35f))));
            const float est = dy / static_cast<float>(mult);
            if (est >= 2.7f * med_side && est <= 4.1f * med_side) {
                dys.push_back(est);
            }
        }
        pitch_y = dys.empty() ? (med_side * 3.35f) : MedianOf(dys);

        // Build candidate row Ys: keep all detected rows + probe any missed grid rows above/between/below.
        cand_cys = row_cys;
        const float anchor_y = row_cys[0];
        for (int k = -3; k <= 12; ++k) {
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
    } else if (last_grid_.valid && last_grid_.eff_w == eff_screen_w && last_grid_.eff_h == eff_screen_h) {
        // Extreme whiteout fallback: probe the previously verified same-resolution HUD grid directly.
        using_fallback_grid = true;
        med_side = last_grid_.med_side;
        pitch_x = last_grid_.pitch_x;
        pitch_y = last_grid_.pitch_y;
        col0_cx = last_grid_.col0_cx;
        ref_core_cmin = last_grid_.ref_core_cmin;
        for (int k = -3; k <= 12; ++k) {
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

    // Decode every candidate row slot-by-slot using continuous local NCC + soft-score DB matching.
    std::vector<float> verified_row_cys;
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

            const PatchEval ev = ScoreSlotWithJitter(cmin_img, lum_img, ww, wh, cx, cy, med_side, med_side);
            const float min_sh = using_fallback_grid ? 0.76f : 0.72f;
            const float min_or = using_fallback_grid ? 0.34f : 0.30f;
            const float min_mg = using_fallback_grid ? 0.28f : 0.25f;
            const bool is_strong = ev.valid &&
                                   ev.shape_score >= min_sh &&
                                   ev.ortho_score >= min_or &&
                                   ev.ortho_margin >= min_mg &&
                                   ev.core_cmin >= ref_core_cmin * 0.80f;
            if (is_strong) {
                raw_slots.push_back({ev, true});
                consecutive_misses = 0;
            } else {
                raw_slots.push_back({ev, false});
                ++consecutive_misses;
                if (consecutive_misses >= 2 && k >= 2) break;
            }
        }

        while (!raw_slots.empty() && !raw_slots.back().strong) {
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

        auto build_obs = [&](size_t count) {
            std::vector<HudSlotObservation> obs;
            obs.reserve(count);
            for (size_t i = 0; i < count; ++i) {
                HudSlotObservation o{};
                o.valid = raw_slots[i].ev.valid;
                o.strong = raw_slots[i].strong;
                o.best_dir = raw_slots[i].ev.dir;
                o.dir_scores = raw_slots[i].ev.dir_scores;
                obs.push_back(o);
            }
            return obs;
        };

        BidirectionalMatch bm = db.MatchHudSlots(build_obs(raw_slots.size()), obs_color);

        // If a noisy scenery edge (e.g. tree leaf) appended 1 weak trailing slot past a valid DB code,
        // drop that noticeably weaker trailing slot when the prefix is an exact database match.
        if (!bm.matched && raw_slots.size() >= 4) {
            std::vector<float> earlier_sh;
            for (size_t i = 0; i + 1 < raw_slots.size(); ++i) {
                if (raw_slots[i].ev.valid) earlier_sh.push_back(raw_slots[i].ev.shape_score);
            }
            const float last_sh = raw_slots.back().ev.valid ? raw_slots.back().ev.shape_score : 0.0f;
            if (!earlier_sh.empty() && last_sh < MedianOf(earlier_sh) - 0.12f) {
                const BidirectionalMatch bm_trim = db.MatchHudSlots(build_obs(raw_slots.size() - 1), obs_color);
                if (bm_trim.matched && !bm_trim.fuzzy_repaired) {
                    bm = bm_trim;
                    raw_slots.pop_back();
                }
            }
        }

        float min_sc = 1.0f;
        std::vector<Direction> raw_code;
        bool all_strong = true;
        raw_code.reserve(raw_slots.size());
        for (const auto& s : raw_slots) {
            if (!s.strong) all_strong = false;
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
            res.items.push_back(std::move(item));
            verified_row_cys.push_back(refined_cy);
        } else if (!using_fallback_grid && all_strong && min_sc >= 0.75f) {
            // Day-0 unknown/new stratagem or modified code: pass through directly with live cropped icon!
            item.stratagem_id = "hud_" + CodeToString(raw_code);
            item.name_zh = std::string("未知新战备 ") + CodeToArrowsUtf8(raw_code);
            item.name_en = std::string("Unknown ") + CodeToArrowsUtf8(raw_code);
            item.display_name = item.name_zh;
            item.code = raw_code;
            item.color = (obs_color != StratagemColor::Unknown) ? obs_color : StratagemColor::Yellow;
            item.db_verified = false;
            item.unknown_new = true;
            res.items.push_back(std::move(item));
            verified_row_cys.push_back(refined_cy);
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
