#pragma once

#include "types.hpp"

#include <atomic>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace hd2 {

struct BidirectionalMatch {
    bool matched = false;
    bool fuzzy_repaired = false;
    const StratagemEntry* entry = nullptr;
    int repaired_index = -1;
};

struct WikiSyncResult {
    bool ok = false;
    int total_count = 0;
    int added_count = 0;
    int updated_count = 0;
    std::string synced_at_utc;
    std::string error;
};

class StratagemDatabase {
public:
    bool LoadFromFile(const std::filesystem::path& path, std::string& err_out);
    bool SaveToFile(const std::filesystem::path& path, std::string& err_out) const;

    const std::vector<StratagemEntry>& Entries() const { return entries_; }
    const std::string& SyncedAtUtc() const { return synced_at_utc_; }

    const StratagemEntry* FindById(std::string_view id) const;

    // Bidirectional cross-verification:
    // 1. Exact sequence match (color tie-breaker if multiple share code).
    // 2. If weakest arrow score < fuzzy_threshold, unique Hamming-1 repair at weakest slot.
    BidirectionalMatch MatchHudSequence(const std::vector<Direction>& raw_code,
                                        const std::vector<float>& arrow_scores,
                                        StratagemColor observed_color,
                                        float fuzzy_threshold = 0.80f) const;

    // Adds or updates a user custom / HUD-discovered stratagem locally.
    void UpsertCustom(const StratagemEntry& entry);
    bool DeleteCustom(std::string_view id);

    // Parses raw JSON response from https://helldivers.wiki.gg/api.php?action=cargoquery&tables=Stratagems...
    // Merges atomically into entries_ while preserving existing Chinese translations and custom user entries.
    WikiSyncResult MergeWikiCargoJson(const std::string& raw_json);

    // Fetches raw Cargo API JSON from helldivers.wiki.gg via WinHTTP (thread-safe static helper, no DB mutation).
    static bool FetchWikiCargoJson(std::string& out_json,
                                   std::string& err_out,
                                   const std::atomic<bool>* cancel_flag = nullptr);

    // Direct HTTPS GET + atomic merge against helldivers.wiki.gg via WinHTTP.
    WikiSyncResult SyncFromHelldiversWiki();

private:
    static std::string SlugifyId(std::string_view name);
    static std::string LowerAscii(std::string_view s);
    static std::vector<Direction> ParseWikiCodeHtml(std::string_view html);

    std::vector<StratagemEntry> entries_;
    std::string synced_at_utc_;
    std::string source_url_ = "https://helldivers.wiki.gg/api.php";
};

}  // namespace hd2
