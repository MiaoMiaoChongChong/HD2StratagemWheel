#pragma once

#include "types.hpp"

#include <atomic>
#include <filesystem>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace hd2 {

struct HudSlotObservation {
    bool valid = false;
    bool strong = false;
    bool crisp = false;  // Unmistakably clear positive-contrast arrow (must never be overwritten by fuzzy repair)
    Direction best_dir = Direction::Up;
    std::array<float, 4> dir_scores{};  // Continuous shape NCC score for Up, Down, Left, Right
};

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

    // Soft-score grid-slot matching: uses full 4-direction continuous NCC scores per slot to recover
    // rows where 1-2 arrows are overlapped (e.g. '就位' fade-out text) or degraded by bright glare.
    BidirectionalMatch MatchHudSlots(const std::vector<HudSlotObservation>& slots,
                                     StratagemColor observed_color,
                                     bool allow_fuzzy = true) const;

    // Adds or updates a user custom / HUD-discovered stratagem locally.
    void UpsertCustom(const StratagemEntry& entry);
    bool DeleteCustom(std::string_view id);

    // Reconciles non-wiki (custom / hud_discovered) additions, edits, and deletions from `other`
    // onto `*this` after a background Wiki sync so mid-sync user edits are never lost.
    void PreserveCustomEntriesFrom(const StratagemDatabase& other);

    // Parses raw JSON response from https://helldivers.wiki.gg/api.php?action=cargoquery&tables=Stratagems...
    // Merges into entries_ while preserving existing Chinese translations and custom user entries.
    WikiSyncResult MergeWikiCargoJson(const std::string& raw_json);

    // Direct HTTPS GET against helldivers.wiki.gg via WinHTTP (zero external HTTP libs).
    WikiSyncResult SyncFromHelldiversWiki(const std::atomic<bool>* cancel_flag = nullptr);

private:
    void RebuildIndex();
    static std::string SlugifyId(std::string_view name);
    static std::string LowerAscii(std::string_view s);
    static std::vector<Direction> ParseWikiCodeHtml(std::string_view html);

    std::vector<StratagemEntry> entries_;
    std::unordered_map<std::string, size_t> id_to_index_;
    std::string synced_at_utc_;
    std::string source_url_ = "https://helldivers.wiki.gg/api.php";
};

}  // namespace hd2
