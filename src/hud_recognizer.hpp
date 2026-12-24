#pragma once

#include "stratagem_db.hpp"
#include "types.hpp"

#include <array>
#include <cstdint>
#include <vector>

namespace hd2 {

struct HudDebugBlob {
    int x0 = 0;
    int y0 = 0;
    int x1 = 0;
    int y1 = 0;
    Direction dir = Direction::Up;
    float score = 0.0f;
    float margin = 0.0f;
};

struct HudGridInfo {
    bool valid = false;
    bool used_fallback_grid = false;
    int ds = 1;            // Working downsample factor (2 on >=1800p, 1 otherwise)
    int eff_w = 0;         // full_screen_w / ds
    int eff_h = 0;         // full_screen_h / ds
    float med_side = 0.0f; // Arrow height in working-res pixels
    float pitch_x = 0.0f;  // Horizontal arrow pitch (working-res pixels)
    float pitch_y = 0.0f;  // Vertical row pitch (working-res pixels)
    float col0_cx = 0.0f;  // Column-0 arrow center X (working-res pixels)
    float anchor_y = 0.0f; // Reference ready-row center Y (working-res pixels)
};

struct HudRecognitionResult {
    bool ok = false;
    bool auto_disruptor_detected = false;  // True ONLY when this frame itself shows fresh scramble/color-conflict evidence
    bool disruptor_detected = false;       // True when auto_disruptor_detected OR sticky force_disruptor_mode held active
    bool hud_sliding_in = false;           // True when rejected because HUD is still sliding in (triggers fast retry)
    bool pre_recognized_mid_slide = false; // True when all rows exact-DB-matched mid-slide before icon settled
    double elapsed_ms = 0.0;
    int detected_arrow_blobs = 0;
    int scan_pixels = 0;
    int mask_pixels = 0;
    int candidate_rows = 0;
    float mean_lum = 0.0f;
    int p50_lum = 0;
    int p90_lum = 0;
    int p99_lum = 0;
    HudGridInfo grid{};
    std::vector<HudDebugBlob> debug_blobs;
    std::vector<WheelItem> items;       // Top-to-bottom ordered currently callable stratagems
    std::vector<float> item_row_cys;    // Parallel to items: refined working-res Y center per ready row
};

class HudStratagemRecognizer {
public:
    HudStratagemRecognizer();

    // Recognizes all currently callable stratagem rows (with visible directional arrows) from a top-left HUD ROI.
    // full_screen_w / full_screen_h are the game window/monitor physical dimensions (used for resolution scaling).
    // When force_disruptor_mode is true, treats the scan as Cognitive Disruptor scrambled unless >=2 crisp rows
    // cleanly exact-match the DB with matching border colors (enabling automatic recovery when leaving range).
    HudRecognitionResult Recognize(const BgraImage& roi,
                                   int full_screen_w,
                                   int full_screen_h,
                                   const StratagemDatabase& db,
                                   bool force_disruptor_mode = false) const;

    // Resizes a cropped BGRA region cleanly to dst_w x dst_h (bilinear) for smooth wheel rendering.
    static BgraImage CropAndResizeIcon(const BgraImage& src, int x, int y, int w, int h, int dst_size = 96);

    // Pure quality gate for emitting a live scrambled row in Cognitive Disruptor mode (unit-testable).
    static bool ShouldAcceptDisruptorRow(size_t slot_count,
                                         bool orig_all_valid,
                                         bool orig_all_strong,
                                         bool orig_any_shadow,
                                         bool using_fallback_grid,
                                         float orig_min_sc,
                                         bool exact_unmodified_db_match) noexcept;

private:
    static constexpr int kTplSize = 16;
    static constexpr int kTplPixels = kTplSize * kTplSize;
    static constexpr int kShadowSize = 20;
    static constexpr int kShadowPixels = kShadowSize * kShadowSize;

    struct PatchEval {
        bool valid = false;
        bool from_shadow = false;
        Direction dir = Direction::Up;
        float shape_score = 0.0f;
        float ortho_score = 0.0f;
        float ortho_margin = 0.0f;
        std::array<float, 4> dir_scores{};
        float contrast = 0.0f;
        float core_cmin = 0.0f;
        float cx = 0.0f;
        float cy = 0.0f;
    };

    struct GridHint {
        bool valid = false;
        uint64_t tick_ms = 0;
        int eff_w = 0;
        int eff_h = 0;
        float med_side = 0.0f;
        float pitch_x = 0.0f;
        float pitch_y = 0.0f;
        float col0_cx = 0.0f;
        float anchor_y = 0.0f;
        float ref_core_cmin = 220.0f;
    };

    // Precomputed zero-mean unit-norm canonical 16x16 templates for Up, Down, Left, Right,
    // plus orthogonalized discriminative templates (template minus 4-way isotropic mean),
    // and foreground core / outer background pixel indices for physical contrast validation.
    std::array<float, kTplPixels> mean_template_{};
    std::array<std::array<float, kTplPixels>, 4> arrow_templates_{};
    std::array<std::array<float, kTplPixels>, 4> ortho_templates_{};
    std::array<std::vector<int>, 4> core_indices_{};
    std::array<std::vector<int>, 4> bg_indices_{};

    // Precomputed 20x20 whiteout drop-shadow templates (only activated on HDR-clipped bright gray/white skies).
    std::array<float, kShadowPixels> shadow_mean_template_{};
    std::array<std::array<float, kShadowPixels>, 4> shadow_templates_{};
    std::array<std::array<float, kShadowPixels>, 4> shadow_ortho_templates_{};
    std::array<std::vector<int>, 4> shadow_core_indices_{};
    std::array<std::vector<int>, 4> shadow_bg_indices_{};

    mutable GridHint last_grid_{};
    mutable std::vector<float> scratch_cmin_;
    mutable std::vector<float> scratch_lum_;
    mutable std::vector<uint32_t> scratch_ii_;
    mutable std::vector<uint8_t> scratch_mask_;
    mutable std::vector<uint8_t> scratch_shadow_mask_;
    mutable std::vector<uint8_t> scratch_visited_;
    mutable std::vector<uint32_t> scratch_q_;

    static StratagemColor ClassifyIconBorderColor(const BgraImage& icon);
    void BuildCanonicalTemplates();
    PatchEval EvalPatchAt(const std::vector<float>& cmin_img,
                          const std::vector<float>& lum_img,
                          int ww, int wh,
                          float x0, float y0,
                          float bw, float bh) const;
    PatchEval ScoreSlotWithJitter(const std::vector<float>& cmin_img,
                                  const std::vector<float>& lum_img,
                                  int ww, int wh,
                                  float cx, float cy,
                                  float aw, float ah) const;
    PatchEval EvalShadowPatchAt(const std::vector<float>& lum_img,
                                int ww, int wh,
                                float x0, float y0,
                                float bw, float bh) const;
    PatchEval ScoreShadowSlotWithJitter(const std::vector<float>& lum_img,
                                        int ww, int wh,
                                        float cx, float cy,
                                        float aw, float ah) const;
};

}  // namespace hd2
