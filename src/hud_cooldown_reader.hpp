#pragma once

#include "hud_recognizer.hpp"
#include "stratagem_db.hpp"
#include "types.hpp"

#include <array>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace hd2 {

enum class HudRowTimerKind : uint8_t {
    None = 0,
    Cooldown = 1,        // Confirmed true cooldown (MM:SS + dimmed name / cooldown icon profile)
    InboundOrActive = 2, // Arriving / activating / barrage firing (bright name, e.g. 抵达倒计时 / 正在启动)
    Depleted = 3,        // Exhausted uses (no timer, dimmed name + desaturated dimmed icon, e.g. 不可用)
    AirDefenseBlocked = 4, // 被防空系统阻拦
};

inline bool IsAirSupportStratagem(std::string_view id, StratagemColor color) noexcept {
    // Rearm commands belong to the yellow ship group, not to the affected strikes.
    return color == StratagemColor::Red && (id.starts_with("eagle_") || id.starts_with("buzzard_"));
}

struct HudCooldownObservation {
    float row_cy_work = 0.0f;           // Working-res Y center
    int grid_slot_rel = 0;              // Integer slot offset relative to grid.anchor_y
    HudRowTimerKind kind = HudRowTimerKind::None;
    int seconds_remaining = -1;         // Parsed MM:SS in seconds (>= 0 when valid)
    float colon_score = 0.0f;
    float min_digit_score = 0.0f;
    float min_digit_margin = 0.0f;
    float name_brightness_ratio = 1.0f; // (name_p98 - bg) / (stat_p98 - bg); ~0.5 cooldown vs ~1.0 inbound
    StratagemColor top_border_color = StratagemColor::Unknown;
    bool has_icon_feat = false;
    std::array<float, 16 * 16> icon_feat16{};

    // Resolved candidate assignment (populated by HudCooldownReader::Analyze when matched cleanly)
    std::string matched_stratagem_id;
    float icon_match_score = 0.0f;
    float assign_score = 0.0f;
    bool matched_from_preload = false;
};

struct HudCooldownCandidate {
    std::string stratagem_id;
    StratagemColor color = StratagemColor::Unknown;
    int base_cooldown_sec = 0;
    bool has_last_hud_slot = false;
    int last_hud_slot = 0;
    bool is_preloaded_only = false;  // Not yet pinned, requires stricter icon verification
    bool air_defense_only = false;   // Unlisted aircraft may appear as free mission stratagems
    int feat_count = 0;
    std::array<std::array<float, 16 * 16>, 2> feats{};
};

// Record what a subsequent scan actually shows, without inferring a game-side success rate.
inline bool IsRecentCallObservation(const HudCooldownObservation& row, std::string_view called_id,
                                    uint64_t sent_tick, uint64_t frame_tick) noexcept {
    if (sent_tick == 0 || frame_tick <= sent_tick || frame_tick - sent_tick > 15000) return false;
    if (called_id.empty() || row.matched_stratagem_id != called_id) return false;
    return row.kind == HudRowTimerKind::InboundOrActive ||
           (row.kind == HudRowTimerKind::Cooldown && row.seconds_remaining > 0);
}

struct HudCooldownScanResult {
    bool ok = false;
    double elapsed_ms = 0.0;
    std::vector<HudCooldownObservation> rows;
};

// Pure-C++ lightweight HUD cooldown timer reader & non-ready row identity matcher.
// Designed to run as Phase 2 on the ALREADY-CAPTURED HUD ROI right after Phase 1 delivers
// ready stratagems to the main thread (0ms added to stratagem callability).
class HudCooldownReader {
public:
    HudCooldownReader();

    // Builds a 16x16 per-row normalized (curtain-invariant) luminance descriptor of a stratagem icon.
    // Cancels horizontal greyscale/white cooldown wipes so cooldown icons match clean Wiki / cached icons.
    static bool BuildCurtainIconFeature16(const BgraImage& img,
                                          float x0, float y0, float w, float h,
                                          std::array<float, 16 * 16>& out_feat);

    // Analyzes non-ready HUD rows in `roi` using the grid geometry from Phase 1.
    HudCooldownScanResult Analyze(const BgraImage& roi,
                                  const HudGridInfo& grid,
                                  const std::vector<float>& ready_row_cys,
                                  const std::vector<std::string>& ready_row_ids,
                                  const std::vector<StratagemColor>& ready_row_colors,
                                  const std::vector<HudCooldownCandidate>& candidates,
                                  const std::unordered_map<std::string, int>& known_hud_slots) const;

    // Reads MM:SS from a single working-res cmin image row (public for direct unit testing).
    struct TimerReadResult {
        bool valid = false;
        int seconds = -1;
        float colon_score = 0.0f;
        float min_digit_score = 0.0f;
        float min_digit_margin = 0.0f;
        float colon_cx = 0.0f;
        float colon_cy = 0.0f;
    };
    TimerReadResult ReadTimerAtRow(const std::vector<float>& cmin_img,
                                   int ww, int wh,
                                   float col0_x0, float cy, float ha) const;

private:
    static constexpr int kDigW = 12;
    static constexpr int kDigH = 16;
    static constexpr int kDigPx = kDigW * kDigH;
    static constexpr int kColW = 8;
    static constexpr int kColH = 16;
    static constexpr int kColPx = kColW * kColH;

    struct DigitEval {
        bool valid = false;
        int digit = -1;
        float shape_score = 0.0f;
        float ortho_score = 0.0f;
        float combined_margin = 0.0f;
        float contrast = 0.0f;
    };

    void InitTemplates();
    DigitEval EvalDigitWithJitter(const std::vector<float>& cmin_img,
                                  int ww, int wh,
                                  float dcx, float dcy, float ha) const;
    static StratagemColor ClassifyTopBorderColor(const BgraImage& roi,
                                                 int icon_x0, int icon_y0, int icon_side);
    static void MeasureRowNameAndIconState(const BgraImage& roi,
                                           const std::vector<float>& cmin_img,
                                           int ww, int wh,
                                           float col0_x0, float cy_work, float ha_work,
                                           int ds,
                                           int icon_x0, int icon_y0, int icon_side,
                                           float& out_name_ratio,
                                           float& out_stat_contrast,
                                           float& out_top_sat,
                                           float& out_bot_sat,
                                           float& out_icon_white_frac);

    std::array<float, kDigPx> digit_mean_{};
    std::array<std::array<float, kDigPx>, 10> digit_shape_tpl_{};
    std::array<std::array<float, kDigPx>, 10> digit_ortho_tpl_{};
    std::array<float, kColPx> colon_tpl_{};

    mutable std::vector<float> scratch_cmin_;
};

// Deterministic per-mission cooldown state machine & relative HUD row-order tracker.
// Takes explicit monotonic timestamps (`now_ms`) so all transitions are unit-testable.
class StratagemCooldownTracker {
public:
    struct Entry {
        CooldownStateKind kind = CooldownStateKind::Ready;
        uint64_t called_tick_ms = 0;
        uint64_t end_tick_ms = 0;
        uint64_t last_calibrated_tick_ms = 0;
        int total_sec = 0;
        // Pending confirmation for large unexpected jumps (protects against P2/ping digit occlusion).
        int pending_jump_sec = -1;
        uint64_t pending_jump_tick_ms = 0;
    };

    void Clear();

    // Called after all inputs have been sent via wheel / custom hotkey / repeat-last.
    // Does NOT prematurely block the stratagem (player may hold ball, cancel, or still have Eagle charges).
    void OnStratagemCalled(const std::string& stratagem_id, uint64_t now_ms);

    // Phase 1 update (runs immediately when ready items arrive from HUD scan):
    // - Resets all ready items back to Ready (instant calibration to zero).
    // - Updates relative HUD slot ordering for rigid-anchor cooldown row matching.
    // - Seeds fallback estimates for newly missing pinned items (if not already tracked).
    void OnHudReadyItems(const std::vector<WheelItem>& live_items,
                         const std::vector<float>& row_cys,
                         const HudGridInfo& grid,
                         const std::vector<WheelItem>& pinned_items,
                         const StratagemDatabase& db,
                         uint64_t now_ms);

    // Phase 2 update (runs asynchronously right after Phase 1 on the same frame):
    // - Applies calibrated MM:SS timers and non-timed states with anti-glitch guards.
    // - Returns newly verified stratagem IDs that should be promoted into mission_pinned_items.
    std::vector<std::string> OnHudCooldownObservations(const std::vector<HudCooldownObservation>& observations,
                                                       const StratagemDatabase& db,
                                                       uint64_t capture_tick_ms,
                                                       uint64_t now_ms);

    // Refreshes visual countdown fields on `items` in-place.
    // Returns true if at least one blocked item has a live ticking countdown (1Hz refresh needed while open).
    bool ApplyToWheelItems(std::vector<WheelItem>& items,
                           const StratagemDatabase& db,
                           uint64_t now_ms) const;

    const std::unordered_map<std::string, int>& KnownHudSlots() const { return known_hud_slots_; }
    const Entry* FindEntry(const std::string& stratagem_id) const;
    bool HasFreshAirDefenseBlock(const std::string& stratagem_id, uint64_t now_ms) const;

private:
    std::unordered_map<std::string, Entry> entries_;
    std::unordered_map<std::string, int> known_hud_slots_;
    bool has_slot_anchor_ = false;
};

}  // namespace hd2
