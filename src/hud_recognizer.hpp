#pragma once

#include "stratagem_db.hpp"
#include "types.hpp"

#include <array>
#include <vector>

namespace hd2 {

struct HudRecognitionResult {
    bool ok = false;
    double elapsed_ms = 0.0;
    int detected_arrow_blobs = 0;
    std::vector<WheelItem> items;  // Top-to-bottom ordered currently callable stratagems
};

class HudStratagemRecognizer {
public:
    HudStratagemRecognizer();

    // Recognizes all currently callable stratagem rows (with visible directional arrows) from a top-left HUD ROI.
    // full_screen_w / full_screen_h are the game window/monitor physical dimensions (used for resolution scaling).
    HudRecognitionResult Recognize(const BgraImage& roi,
                                   int full_screen_w,
                                   int full_screen_h,
                                   const StratagemDatabase& db) const;

    // Resizes a cropped BGRA region cleanly to dst_w x dst_h (bilinear) for smooth wheel rendering.
    static BgraImage CropAndResizeIcon(const BgraImage& src, int x, int y, int w, int h, int dst_size = 96);

private:
    static constexpr int kTplSize = 16;
    static constexpr int kTplPixels = kTplSize * kTplSize;

    // Precomputed zero-mean unit-norm canonical 16x16 templates for Up, Down, Left, Right,
    // plus orthogonalized discriminative templates (template minus 4-way isotropic mean).
    std::array<float, kTplPixels> mean_template_{};
    std::array<std::array<float, kTplPixels>, 4> arrow_templates_{};
    std::array<std::array<float, kTplPixels>, 4> ortho_templates_{};

    static StratagemColor ClassifyIconBorderColor(const BgraImage& icon);
    void BuildCanonicalTemplates();
};

}  // namespace hd2
