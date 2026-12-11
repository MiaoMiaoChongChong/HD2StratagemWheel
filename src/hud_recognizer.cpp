#include "hud_recognizer.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <queue>

namespace hd2 {

namespace {

struct ArrowBlob {
    int x0 = 0;
    int y0 = 0;
    int x1 = 0;  // inclusive
    int y1 = 0;  // inclusive
    float cx = 0.0f;
    float cy = 0.0f;
    float w = 0.0f;
    float h = 0.0f;
    Direction dir = Direction::Up;
    float score = 0.0f;
    float margin = 0.0f;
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
        std::array<float, kTplPixels> tpl{};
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
                tpl[static_cast<size_t>(y * kTplSize + x)] = up[static_cast<size_t>(sy * kTplSize + sx)];
            }
        }
        raw_tpls[static_cast<size_t>(dir)] = tpl;
        NormalizeZeroMeanUnitNorm(tpl);
        arrow_templates_[static_cast<size_t>(dir)] = tpl;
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

HudRecognitionResult HudStratagemRecognizer::Recognize(const BgraImage& roi,
                                                       int full_screen_w,
                                                       int full_screen_h,
                                                       const StratagemDatabase& db) const {
    HudRecognitionResult res{};
    if (roi.Empty() || full_screen_w < 320 || full_screen_h < 240) return res;

    const auto t0 = std::chrono::steady_clock::now();

    // Downsample 2x on 4K/high-DPI captures so working arrow glyphs stay ~14-18px and CPU cost stays < 3ms.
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

    std::vector<uint8_t> lum(static_cast<size_t>(ww) * static_cast<size_t>(wh), 0);
    std::vector<uint8_t> mask(static_cast<size_t>(ww) * static_cast<size_t>(wh), 0);

    for (int y = scan_y0; y < scan_y1; ++y) {
        const int sy = y * ds;
        for (int x = scan_x0; x < scan_x1; ++x) {
            const int sx = x * ds;
            const size_t sidx = (static_cast<size_t>(sy) * static_cast<size_t>(roi.width) +
                                 static_cast<size_t>(sx)) * 4u;
            const int b = roi.bgra[sidx + 0];
            const int g = roi.bgra[sidx + 1];
            const int r = roi.bgra[sidx + 2];
            const int yv = (77 * r + 150 * g + 29 * b) >> 8;
            const int cmin = std::min({r, g, b});
            const int cmax = std::max({r, g, b});
            const int chroma = cmax - cmin;

            const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(ww) + static_cast<size_t>(x);
            lum[idx] = static_cast<uint8_t>(yv);

            // Arrows in HD2 are high-luminance cream/white even under colored planetary fog or HDR tonemapping.
            if (yv >= 158 && cmin >= 105 && chroma <= 105) {
                mask[idx] = 1;
            }
        }
    }

    // Connected components (4-connected BFS) + canonical 16x16 arrow template classification.
    const int min_arrow_px = std::max(7, static_cast<int>(eff_screen_h * 0.0085f));
    const int max_arrow_px = std::max(18, static_cast<int>(eff_screen_h * 0.0250f));

    std::vector<uint8_t> visited(mask.size(), 0);
    std::vector<int> q;
    q.reserve(512);
    std::vector<ArrowBlob> blobs;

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
            while (head < q.size()) {
                const int cur = q[head++];
                const int cx = cur % ww;
                const int cy = cur / ww;
                ++area;
                if (cx < bx0) bx0 = cx;
                if (cx > bx1) bx1 = cx;
                if (cy < by0) by0 = cy;
                if (cy > by1) by1 = cy;

                if (area > max_arrow_px * max_arrow_px * 3) {
                    // Flood out huge background highlights without wasting extra time.
                    continue;
                }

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

            const int bw = bx1 - bx0 + 1;
            const int bh = by1 - by0 + 1;
            if (bw < min_arrow_px || bh < min_arrow_px || bw > max_arrow_px || bh > max_arrow_px) continue;

            const float aspect = static_cast<float>(bw) / static_cast<float>(bh);
            if (aspect < 0.65f || aspect > 1.50f) continue;

            const float fill = static_cast<float>(area) / static_cast<float>(bw * bh);
            if (fill < 0.30f || fill > 0.78f) continue;

            // Resample component mask inside tight bbox to 16x16 patch and match 4 canonical templates.
            std::array<float, kTplPixels> raw_patch{};
            for (int py = 0; py < kTplSize; ++py) {
                const float sy = static_cast<float>(by0) +
                                 (static_cast<float>(py) + 0.5f) * static_cast<float>(bh) / static_cast<float>(kTplSize);
                const int iy = std::clamp(static_cast<int>(sy), by0, by1);
                for (int px = 0; px < kTplSize; ++px) {
                    const float sx = static_cast<float>(bx0) +
                                     (static_cast<float>(px) + 0.5f) * static_cast<float>(bw) / static_cast<float>(kTplSize);
                    const int ix = std::clamp(static_cast<int>(sx), bx0, bx1);
                    const size_t pidx = static_cast<size_t>(iy) * static_cast<size_t>(ww) + static_cast<size_t>(ix);
                    raw_patch[static_cast<size_t>(py * kTplSize + px)] = mask[pidx] ? 1.0f : 0.0f;
                }
            }
            std::array<float, kTplPixels> patch_shape = raw_patch;
            NormalizeZeroMeanUnitNorm(patch_shape);

            std::array<float, kTplPixels> patch_res{};
            for (int i = 0; i < kTplPixels; ++i) {
                patch_res[i] = raw_patch[i] - mean_template_[i];
            }
            NormalizeZeroMeanUnitNorm(patch_res);

            float best_ortho = -1.0f;
            float second_ortho = -1.0f;
            Direction best_dir = Direction::Up;
            for (int d = 0; d < 4; ++d) {
                const float o_sc = Dot256(patch_res, ortho_templates_[static_cast<size_t>(d)]);
                if (o_sc > best_ortho) {
                    second_ortho = best_ortho;
                    best_ortho = o_sc;
                    best_dir = static_cast<Direction>(d);
                } else if (o_sc > second_ortho) {
                    second_ortho = o_sc;
                }
            }
            const float best_shape = Dot256(patch_shape, arrow_templates_[static_cast<size_t>(best_dir)]);
            const float ortho_margin = best_ortho - second_ortho;
            if (best_shape >= 0.70f && best_ortho >= 0.25f && ortho_margin >= 0.22f) {
                ArrowBlob ab{};
                ab.x0 = bx0 * ds;
                ab.y0 = by0 * ds;
                ab.x1 = (bx1 + 1) * ds - 1;
                ab.y1 = (by1 + 1) * ds - 1;
                ab.w = static_cast<float>(ab.x1 - ab.x0 + 1);
                ab.h = static_cast<float>(ab.y1 - ab.y0 + 1);
                ab.cx = (ab.x0 + ab.x1) * 0.5f;
                ab.cy = (ab.y0 + ab.y1) * 0.5f;
                ab.dir = best_dir;
                ab.score = best_shape;
                ab.margin = ortho_margin;
                blobs.push_back(ab);
            }
        }
    }

    res.detected_arrow_blobs = static_cast<int>(blobs.size());

    // Group confirmed arrow blobs into horizontal rows.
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

    // Validate horizontal spacing within each row, filter out accidental background noise (< 3 arrows).
    std::sort(rows.begin(), rows.end(), [](const ArrowRow& a, const ArrowRow& b) {
        return a.mean_cy < b.mean_cy;
    });

    // Determine consistent left-edge X column across multi-arrow rows so stray bright speckles are rejected.
    std::vector<float> candidate_left_xs;
    for (auto& row : rows) {
        std::sort(row.arrows.begin(), row.arrows.end(), [](const ArrowBlob& a, const ArrowBlob& b) {
            return a.cx < b.cx;
        });
        if (row.arrows.size() >= 3) {
            candidate_left_xs.push_back(static_cast<float>(row.arrows[0].x0));
        }
    }
    float anchor_left_x = -1.0f;
    if (!candidate_left_xs.empty()) {
        std::sort(candidate_left_xs.begin(), candidate_left_xs.end());
        anchor_left_x = candidate_left_xs[candidate_left_xs.size() / 2];
    }

    for (auto& row : rows) {
        if (row.arrows.size() < 3) continue;

        // Extract longest contiguous chain of evenly-spaced arrows starting near anchor_left_x.
        std::vector<ArrowBlob> best_chain;
        for (size_t i = 0; i < row.arrows.size(); ++i) {
            std::vector<ArrowBlob> chain;
            chain.push_back(row.arrows[i]);
            for (size_t j = i + 1; j < row.arrows.size(); ++j) {
                const float dx = row.arrows[j].cx - chain.back().cx;
                const float ref_h = row.mean_h;
                if (dx >= ref_h * 0.90f && dx <= ref_h * 2.40f) {
                    chain.push_back(row.arrows[j]);
                } else if (dx > ref_h * 2.40f) {
                    break;
                }
            }
            if (chain.size() > best_chain.size()) {
                best_chain = std::move(chain);
            }
        }

        if (best_chain.size() < 3 || best_chain.size() > 10) continue;
        if (anchor_left_x > 0.0f &&
            std::fabs(static_cast<float>(best_chain[0].x0) - anchor_left_x) > row.mean_h * 2.2f) {
            continue;
        }

        std::vector<Direction> raw_code;
        std::vector<float> raw_scores;
        float min_sc = 1.0f;
        int max_y1 = 0;
        for (const auto& a : best_chain) {
            raw_code.push_back(a.dir);
            raw_scores.push_back(a.score);
            if (a.score < min_sc) min_sc = a.score;
            if (a.y1 > max_y1) max_y1 = a.y1;
        }

        // Crop live stratagem icon to the left of the first arrow using verified HD2 proportions:
        // icon_side ~ 2.80 * arrow_h, icon_right ~ first_arrow_x0 - 1.65 * arrow_h, icon_bottom ~ arrow_y1 + 0.14 * arrow_h.
        const float ha = row.mean_h;
        const int icon_side = std::max(24, static_cast<int>(std::lround(ha * 2.82f)));
        const int icon_x1 = static_cast<int>(std::lround(static_cast<float>(best_chain[0].x0) - ha * 1.62f));
        const int icon_y1 = static_cast<int>(std::lround(static_cast<float>(max_y1) + ha * 0.14f));
        const int icon_x0 = icon_x1 - icon_side;
        const int icon_y0 = icon_y1 - icon_side;

        BgraImage icon = CropAndResizeIcon(roi, icon_x0, icon_y0, icon_side, icon_side, 96);
        const StratagemColor obs_color = ClassifyIconBorderColor(icon);

        // Bidirectional verification against auto-maintained stratagem database.
        const BidirectionalMatch bm = db.MatchHudSequence(raw_code, raw_scores, obs_color, 0.80f);

        WheelItem item{};
        item.icon = std::move(icon);
        item.min_arrow_score = min_sc;

        if (bm.matched && bm.entry) {
            item.stratagem_id = bm.entry->id;
            item.name_zh = bm.entry->name_zh;
            item.name_en = bm.entry->name_en;
            item.display_name = bm.entry->DisplayName();
            item.code = bm.entry->code;
            item.color = (obs_color != StratagemColor::Unknown) ? obs_color : bm.entry->color;
            item.db_verified = true;
            item.fuzzy_repaired = bm.fuzzy_repaired;
            item.unknown_new = false;
            res.items.push_back(std::move(item));
        } else if (min_sc >= 0.70f) {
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
        }
    }

    res.elapsed_ms = std::chrono::duration<double, std::milli>(
                         std::chrono::steady_clock::now() - t0).count();
    res.ok = !res.items.empty();
    return res;
}

}  // namespace hd2
