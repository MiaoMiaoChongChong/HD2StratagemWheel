#pragma once

#include "types.hpp"

#include <atomic>
#include <filesystem>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace hd2 {

struct WikiIconFetchResult {
    bool ok = false;
    bool cancelled = false;
    int requested_count = 0;
    int downloaded_count = 0;
    int failed_count = 0;
    int skipped_count = 0;
    std::string error;
    std::vector<std::pair<std::string, BgraImage>> fetched_icons;  // (stratagem_id, 96x96 BGRA)
};

class WikiIconFetcher {
public:
    // Downloads missing stratagem icons from helldivers.wiki.gg, rasterizes SVGs to 96x96 PNG
    // via pure-software Direct2D 1.3 (WARP, zero hardware GPU contact), and saves to wiki_icons_dir.
    // Keeps wiki_icons_dir self-sufficient (only skips icons already present in wiki_icons_dir).
    static WikiIconFetchResult FetchMissingIcons(
        const std::vector<StratagemEntry>& entries,
        const std::filesystem::path& game_icon_cache_dir,
        const std::filesystem::path& wiki_icons_dir,
        const std::atomic<bool>& cancel_flag,
        std::function<void(int done, int total)> on_progress = nullptr);

    // Pure-software SVG -> BGRA rasterizer (exposed for smoke/unit testing too).
    static bool RasterizeSvgToBgra(const std::string& svg_bytes, int dst_size, BgraImage& out_img);
};

}  // namespace hd2
