#pragma once

#include "capture.hpp"
#include "stratagem_db.hpp"
#include "types.hpp"

#include <array>
#include <filesystem>
#include <memory>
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

    // Loads fallback Wiki-fetched 96x96 PNG icons from wiki_icons_dir (never blocks live HUD captures).
    int LoadWikiIconCache(FastScreenCapturer& capturer, const std::filesystem::path& wiki_icons_dir);

    // Registers a newly cropped in-game HUD icon in memory (returns true if added or upgraded by >=0.08 quality;
    // caller persists PNG asynchronously). Lower-quality captures never overwrite a cleaner cached icon.
    bool RegisterInGameIcon(const std::string& stratagem_id,
                            const BgraImage& icon,
                            float quality_score = 1.0f);

    // Registers a Wiki-fetched fallback icon in memory (also computes its 32x32 matching feature).
    void RegisterWikiIcon(const std::string& stratagem_id, BgraImage icon);

    // Saves a newly cropped HUD icon to cache if not already cached (or upgraded by >=0.08 quality) and keeps it in memory.
    // Returns true if an icon was added or upgraded in cache, false otherwise.
    bool CacheIcon(FastScreenCapturer& capturer, const std::filesystem::path& icon_cache_dir,
                   const std::string& stratagem_id, const BgraImage& icon,
                   float quality_score = 1.0f);

    // Clears all cached in-game icons in memory and deletes cached .png files from icon_cache_dir.
    int ClearIconCache(const std::filesystem::path& icon_cache_dir);

    // Cross-validates cached in-game icons against authoritative Wiki icons and removes any mismatched
    // ("poisoned") in-game icons from memory (and from `icon_cache_dir` on disk if non-empty).
    int PurgeMismatchedInGameIcons(const std::filesystem::path& icon_cache_dir = {}, float min_sim = 0.45f);

    // Shift-tolerant 16x16 curtain-invariant icon similarity between two icon bitmaps.
    static float CompareIconsCurtainShift(const BgraImage& candidate, const BgraImage& reference);

    // Returns best display icon: clean badge-free Wiki SVG icon first, falling back to in-game HUD capture.
    const BgraImage* GetCachedIcon(const std::string& stratagem_id) const;
    bool HasInGameIcon(const std::string& stratagem_id) const {
        return icon_cache_.find(stratagem_id) != icon_cache_.end();
    }
    bool HasWikiIcon(const std::string& stratagem_id) const {
        return wiki_icon_cache_.find(stratagem_id) != wiki_icon_cache_.end();
    }
    int InGameIconCount() const { return static_cast<int>(icon_cache_.size()); }
    int WikiIconCount() const { return static_cast<int>(wiki_icon_cache_.size()); }

    // Scans a full-screen Hellpod Loadout capture to locate the 4 carried stratagems.
    // Uses calibrated anchor_rect if valid, or attempts multi-scale calibration against cached reinforce icon.
    LoadoutScanResult RecognizeLoadout(const BgraImage& full_frame,
                                       const RectI& saved_anchor,
                                       const StratagemDatabase& db,
                                       UiLanguage lang = UiLanguage::ZhCn) const;

    // Finds the best matching stratagem ID across both in-game icon cache and Wiki icon cache.
    // Returns empty string if no eligible icons exist; sets out_score to best NCC score in [-1, 1].
    std::string FindBestMatch(const BgraImage& patch,
                              const StratagemDatabase& db,
                              bool exclude_mission,
                              float& out_score) const;

    // Evaluates a precomputed 32x32 zero-mean unit-norm RGB feature against all cached icons (in-game + Wiki).
    // Returns best matching ID and score, plus optionally the score of `specific_id` if non-empty.
    std::string FindBestMatchFromFeature(const std::array<float, 32 * 32 * 3>& feat,
                                         const StratagemDatabase& db,
                                         bool exclude_mission,
                                         float& out_best_score,
                                         std::string_view specific_id = {},
                                         float* out_specific_score = nullptr) const;

    // Collects 0..2 precomputed 32x32 features for `stratagem_id` (index 0: in-game cache, index 1: Wiki cache,
    // compacted if one is absent). Returns number of features written into `out_feats`.
    int GetIconFeatures(const std::string& stratagem_id,
                        std::array<std::array<float, 32 * 32 * 3>, 2>& out_feats) const;

    // Collects 0..2 cached BGRA template images for `stratagem_id` in the exact same index order as GetIconFeatures
    // (index 0: in-game cache, index 1: authoritative Wiki cache when both exist — relied on by EdgeBankCache).
    // Returns number of non-null image pointers written into `out_imgs`.
    int GetIconImages(const std::string& stratagem_id,
                      std::array<const BgraImage*, 2>& out_imgs) const;

    // Fast allocation-free 32x32 zero-mean unit-norm RGB feature extraction directly from a sub-rect of an image.
    static bool BuildFeatureFromRoi(const BgraImage& full_frame,
                                    int x, int y, int w, int h,
                                    std::array<float, 32 * 32 * 3>& out_feat);

    // Normalized cross-correlation on 32x32 grayscale+RGB descriptor between two icons.
    static float CompareIcons(const BgraImage& a, const BgraImage& b);
    static float DotFeatures(const std::array<float, 32 * 32 * 3>& a,
                             const std::array<float, 32 * 32 * 3>& b);

private:
    struct IconFeature {
        BgraImage img;
        std::array<float, 32 * 32 * 3> feat{};  // Zero-mean unit-norm 32x32 RGB feature
        float quality = 1.0f;
    };

    bool IsInGameIconConsistentWithWiki(const std::string& stratagem_id,
                                        const BgraImage& icon,
                                        float min_sim) const;
    static std::array<float, 32 * 32 * 3> BuildFeature(const BgraImage& img);
    std::unordered_map<std::string, std::shared_ptr<const IconFeature>> icon_cache_;
    std::unordered_map<std::string, std::shared_ptr<const IconFeature>> wiki_icon_cache_;
};

}  // namespace hd2
