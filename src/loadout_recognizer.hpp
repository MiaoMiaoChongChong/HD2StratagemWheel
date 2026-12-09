#pragma once

#include "capture.hpp"
#include "stratagem_db.hpp"
#include "types.hpp"

#include <array>
#include <filesystem>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace hd2 {

struct LoadoutScanResult {
    bool ok = false;
    bool calibrated_now = false;
    RectI anchor_rect{};
    std::array<std::string, 4> matched_ids{};
    std::array<float, 4> scores{};
    std::string message;
};

class LoadoutRecognizer {
public:
    // Loads all cached 96x96 in-game PNG icons from icon_cache_dir (populated automatically during HUD scans).
    int LoadIconCache(FastScreenCapturer& capturer, const std::filesystem::path& icon_cache_dir);

    // Saves a newly cropped HUD icon to cache if not already cached (and keeps it in memory).
    void CacheIcon(FastScreenCapturer& capturer, const std::filesystem::path& icon_cache_dir,
                   const std::string& stratagem_id, const BgraImage& icon);

    // Thread-safe copy of a cached icon if available.
    bool CopyCachedIcon(const std::string& stratagem_id, BgraImage& out_icon) const;
    int CachedIconCount() const;

    // Scans a full-screen Hellpod Loadout capture to locate the 4 carried stratagems.
    // Uses calibrated anchor_rect if valid, or attempts multi-scale calibration against cached reinforce icon.
    LoadoutScanResult RecognizeLoadout(const BgraImage& full_frame,
                                       const RectI& saved_anchor,
                                       const StratagemDatabase& db) const;

    // Normalized cross-correlation on 32x32 grayscale+RGB descriptor between two icons.
    static float CompareIcons(const BgraImage& a, const BgraImage& b);

private:
    struct IconFeature {
        BgraImage img;
        std::array<float, 32 * 32 * 3> feat{};  // Zero-mean unit-norm 32x32 RGB feature
    };

    static std::array<float, 32 * 32 * 3> BuildFeature(const BgraImage& img);
    static std::array<float, 32 * 32 * 3> BuildFeatureFromRect(const BgraImage& src, int x, int y, int w, int h);

    mutable std::mutex cache_mtx_;
    std::unordered_map<std::string, IconFeature> icon_cache_;
};

}  // namespace hd2
