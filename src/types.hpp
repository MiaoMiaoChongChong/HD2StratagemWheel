#pragma once

#include <windows.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace hd2 {

inline constexpr double kPi = 3.14159265358979323846;

enum class UiLanguage : uint8_t {
    ZhCn = 0,
    En = 1,
};

inline bool IsEnglish(UiLanguage lang) {
    return lang == UiLanguage::En;
}

inline const char* LanguageToString(UiLanguage lang) {
    return (lang == UiLanguage::En) ? "en" : "zh-CN";
}

inline UiLanguage StringToLanguage(std::string_view s) {
    if (s.size() >= 2 && (s[0] == 'e' || s[0] == 'E') && (s[1] == 'n' || s[1] == 'N') &&
        (s.size() == 2 || s[2] == '-' || s[2] == '_')) {
        return UiLanguage::En;
    }
    return UiLanguage::ZhCn;
}

enum class Direction : uint8_t {
    Up = 0,
    Down = 1,
    Left = 2,
    Right = 3,
};

enum class StratagemColor : uint8_t {
    Yellow = 0,  // Mission / General
    Red = 1,     // Offensive
    Blue = 2,    // Supply / Support
    Green = 3,   // Defensive
    Unknown = 4,
};

enum class WheelSourceMode : uint8_t {
    DynamicHud = 0,     // Default: read all currently available stratagems from Ctrl HUD top-to-bottom
    Loadout4Plus6 = 1,  // 4 carried loadout slots + 6 custom slots
};

enum class HudCachePolicy : uint8_t { Smart, Strict, Fast };

enum class OpenKeyBehavior : uint8_t {
    Hold = 0,    // Hold open key to show wheel, release to close/trigger
    Toggle = 1,  // Tap once to open, tap again to close/trigger
};

enum class TriggerMode : uint8_t {
    ReleaseOpenKey = 0,  // Slide + release open key (or 2nd tap in Toggle mode)
    MouseLeft = 1,       // Slide + click LMB (swallowed)
    MouseRight = 2,      // Slide + click RMB (swallowed)
    MouseMiddle = 3,     // Slide + click MMB (swallowed)
    MouseX1 = 4,         // Slide + click XButton1 (swallowed)
    MouseX2 = 5,         // Slide + click XButton2 (swallowed)
    CustomKey = 6,       // Slide + press custom keyboard VK
};

enum class DirectionKeyPreset : uint8_t {
    Arrows = 0,  // Up / Down / Left / Right
    Wasd = 1,    // W / S / A / D
    Custom = 2,  // User-defined 4 VKs
};

enum class CaptureBackend : uint8_t {
    GdiSafe = 0, // Force pure GDI BitBlt, zero D3D11/GPU contact
    WgcHdr = 1,  // Force persistent Windows Graphics Capture FP16 HDR (auto-falls back to GDI on SDR)
    Auto = 2,    // Default: follow HD2 hdr_enabled && Windows HDR (zero D3D11/GPU contact when either is OFF)
};

inline const char* CaptureBackendToString(CaptureBackend b) {
    switch (b) {
        case CaptureBackend::WgcHdr: return "hdr";
        case CaptureBackend::Auto:   return "auto";
        case CaptureBackend::GdiSafe:
        default:                     return "gdi";
    }
}

inline CaptureBackend StringToCaptureBackend(std::string_view s) {
    if (s == "auto" || s == "AUTO") {
        return CaptureBackend::Auto;
    }
    if (s == "hdr" || s == "HDR" || s == "wgc" || s == "WGC" || s == "dxgi" || s == "DXGI") {
        return CaptureBackend::WgcHdr;
    }
    return CaptureBackend::GdiSafe;
}

enum class CrosshairStyle : uint8_t {
    Dot = 0,
    Cross = 1,
    CircleDot = 2,
    TPost = 3,
};

enum class CrosshairDisplayMode : uint8_t {
    AimOnly = 0,       // Show only while holding RMB (preserves VRR/DirectFlip while running)
    AlwaysInGame = 1,  // Always visible while helldivers2.exe is foreground
};

struct CrosshairConfig {
    bool enabled = false;           // Default OFF; opt-in
    UINT toggle_hotkey_vk = 0;      // Default 0 (unbound); clearable anytime
    CrosshairDisplayMode display_mode = CrosshairDisplayMode::AimOnly;
    bool hide_on_mmb_ads = false;   // Optional: hide when pressing MMB during RMB aim
    CrosshairStyle style = CrosshairStyle::CircleDot;
    std::string color_hex = "#38f2ff";
    float opacity = 0.92f;
    float size_px = 14.0f;
    float thickness_px = 2.0f;
    float gap_px = 4.0f;
    float dot_radius_px = 2.2f;
    bool outline = true;            // 1px dark outline for HDR snow/sky readability
    int offset_x = 0;
    int offset_y = 0;

    bool operator==(const CrosshairConfig&) const = default;
};

enum class GamepadButton : uint8_t {
    None = 0,
    LB = 1,
    RB = 2,
    LT = 3,
    RT = 4,
    Back = 5,
    Start = 6,
    LS = 7,
    RS = 8,
    A = 9,
    B = 10,
    X = 11,
    Y = 12,
    DpadUp = 13,
    DpadDown = 14,
    DpadLeft = 15,
    DpadRight = 16,
};

enum class GamepadStick : uint8_t {
    RightStick = 0,
    LeftStick = 1,
};

struct GamepadConfig {
    bool enabled = false;                                  // Opt-in, default OFF
    GamepadButton open_button = GamepadButton::LB;         // HD2 default Stratagem list button (LB / L1)
    OpenKeyBehavior open_behavior = OpenKeyBehavior::Hold; // Hold or Toggle
    GamepadStick select_stick = GamepadStick::RightStick;  // Right Stick lets Left Stick keep sprinting!
    GamepadButton confirm_button = GamepadButton::None;    // None = release open button (or 2nd tap in Toggle)
    GamepadButton repeat_last_button = GamepadButton::None;
    float stick_deadzone = 0.28f;                          // Normalized [0.15, 0.65]
    bool aim_crosshair_on_lt = true;                       // Also show AimOnly crosshair while holding LT (L2)

    bool operator==(const GamepadConfig&) const = default;

    bool ConfirmWithOpenButton() const noexcept {
        return confirm_button == GamepadButton::None || confirm_button == open_button;
    }
};

struct BgraImage {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> bgra;  // Tightly packed width * height * 4

    bool Empty() const {
        return width <= 0 || height <= 0 ||
               bgra.size() < static_cast<size_t>(width) * static_cast<size_t>(height) * 4u;
    }
};

struct StratagemEntry {
    std::string id;
    std::string name_en;
    std::string name_zh;
    std::vector<Direction> code;
    StratagemColor color = StratagemColor::Yellow;
    std::string category;
    std::string cooldown;
    std::string wiki_image;
    std::string source = "wiki";  // "wiki", "custom", "hud_discovered"

    std::string DisplayName(UiLanguage lang = UiLanguage::ZhCn) const {
        if (lang == UiLanguage::En) {
            return !name_en.empty() ? name_en : name_zh;
        }
        return !name_zh.empty() ? name_zh : name_en;
    }
};

struct CustomSlotConfig {
    std::string stratagem_id;
    UINT hotkey_vk = 0;       // 0 = unbound
    bool hotkey_enabled = false;
};

// Keep game bindings global. Profiles can tune timing, wheel feel and utility hotkeys.
struct WheelPreferences {
    int key_hold_ms = 30;
    int key_gap_ms = 30;
    int post_open_delay_ms = 35;
    int hud_settle_delay_ms = 130;
    HudCachePolicy hud_cache_policy = HudCachePolicy::Smart;
    float wheel_deadzone_px = 30.0f;
    float wheel_max_radius_px = 128.0f;
    float wheel_mouse_sensitivity = 1.0f;
    float wheel_scale = 1.0f;
    float wheel_opacity = 0.88f;
    UINT repeat_last_hotkey_vk = 0;
    UINT loadout_scan_hotkey_vk = VK_F8;
    UINT loadout_equip_hotkey_vk = VK_F9;
};

struct ConfigProfile {
    std::string id;
    std::string name;
    WheelSourceMode wheel_source_mode = WheelSourceMode::DynamicHud;
    bool pin_mission_sectors = false;
    std::array<std::string, 4> loadout_slots{};
    std::array<CustomSlotConfig, 6> custom_slots{};
    CrosshairConfig crosshair{};
    WheelPreferences wheel{};
};

struct LoadoutPreset {
    std::string id;
    std::string name;
    std::array<std::string, 4> slots{};

    bool operator==(const LoadoutPreset&) const = default;
};

struct RectI {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
    int ref_w = 0;  // Screen/frame width at calibration time (0 = legacy/unknown)
    int ref_h = 0;  // Screen/frame height at calibration time (0 = legacy/unknown)
    bool Valid() const { return w > 0 && h > 0; }
    bool MatchesResolution(int fw, int fh) const {
        if (ref_w <= 0 || ref_h <= 0) return true;
        return ref_w == fw && ref_h == fh;
    }
};

struct AppConfig : WheelPreferences {
    UiLanguage language = UiLanguage::ZhCn;
    WheelSourceMode wheel_source_mode = WheelSourceMode::DynamicHud;

    UINT open_key_vk = VK_LCONTROL;
    OpenKeyBehavior open_key_behavior = OpenKeyBehavior::Hold;
    TriggerMode trigger_mode = TriggerMode::ReleaseOpenKey;
    UINT trigger_custom_vk = VK_SPACE;

    DirectionKeyPreset direction_preset = DirectionKeyPreset::Wasd;
    UINT dir_up_vk = 'W';
    UINT dir_down_vk = 'S';
    UINT dir_left_vk = 'A';
    UINT dir_right_vk = 'D';

    bool only_in_game = true;
    bool hud_always_visible_poll = false;
    bool pin_mission_sectors = false;
    bool disruptor_auto_defer_call = true;
    bool auto_sync_wiki_on_start = true;
    bool auto_check_updates_on_start = true;
    bool debug_save_hud_captures = false;
    bool enable_file_logging = false;
    CaptureBackend capture_backend = CaptureBackend::Auto;

    CrosshairConfig crosshair{};
    GamepadConfig gamepad{};

    std::array<std::string, 4> loadout_slots{};
    std::array<CustomSlotConfig, 6> custom_slots{};
    int loadout_equip_step_delay_ms = 180;
    bool loadout_equip_debug_captures = false;
    RectI loadout_anchor_rect{};

    std::string active_loadout_preset_id = "default_loadout";
    std::vector<LoadoutPreset> loadout_presets;

    std::string active_profile_id = "default";
    std::vector<ConfigProfile> profiles;
};

enum class CooldownStateKind : uint8_t {
    Ready = 0,
    CalledPending = 1,      // Recently called via wheel/hotkey; awaiting throw/HUD confirmation
    InboundOrActive = 2,    // Arriving / activating / barrage firing (bright name on HUD)
    CooldownCalibrated = 3, // HUD MM:SS calibrated exact countdown
    CooldownEstimated = 4,  // Fallback estimate from stratagems.json cooldown
    Depleted = 5,           // Exhausted uses (e.g. 0/3 Orbital Laser / 0/2 Exosuit)
    AirDefenseBlocked = 6,  // Aircraft denied by enemy AA, with no cooldown timer
};

inline int ParseCooldownSeconds(std::string_view s) noexcept {
    if (s.empty()) return 0;
    size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
    if (i >= s.size() || s[i] < '0' || s[i] > '9') return 0;
    double val = 0.0;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
        val = val * 10.0 + static_cast<double>(s[i] - '0');
        ++i;
    }
    if (i < s.size() && s[i] == '.') {
        ++i;
        double frac = 0.1;
        while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
            val += static_cast<double>(s[i] - '0') * frac;
            frac *= 0.1;
            ++i;
        }
    }
    if (i < s.size() && (s[i] == 'm' || s[i] == 'M')) {
        val *= 60.0;
    }
    const long rounded = std::lround(val);
    return (rounded > 0 && rounded <= 3600) ? static_cast<int>(rounded) : 0;
}

struct WheelItem {
    std::string stratagem_id;
    std::string display_name;
    std::string name_zh;
    std::string name_en;
    std::vector<Direction> code;
    StratagemColor color = StratagemColor::Yellow;
    BgraImage icon;         // Optional live cropped icon from HUD (or cached/wiki icon)
    bool db_verified = false;
    bool fuzzy_repaired = false;
    bool unknown_new = false;
    bool scrambled_live = false;  // Live code from Illuminate Cognitive Disruptor (even when real identity matched by icon)
    bool on_cooldown = false;     // Dimmed non-selectable placeholder in pinned-sector mode
    float min_arrow_score = 0.0f;
    // Live visual countdown metadata (refreshed in-place from StratagemCooldownTracker;
    // ignored by DidWheelItemsChange so ticking seconds never trigger UpdatePending).
    CooldownStateKind cooldown_kind = CooldownStateKind::Ready;
    int cooldown_remaining_sec = -1;
    int cooldown_total_sec = 0;
    float cooldown_progress = 0.0f;  // [0, 1] fraction remaining (1.0 = full CD, 0.0 = done)

    std::string LocalizedName(UiLanguage lang) const;
};

inline bool IsPinnableMissionStratagem(const WheelItem& it) {
    if (!it.db_verified || it.fuzzy_repaired || it.unknown_new || it.stratagem_id.empty()) return false;
    // Pin all carried/free Red, Blue, Green stratagems + core permanent mission Yellows (Reinforce & Resupply).
    // One-shot / area-contextual Yellow mission stratagems (Hellbomb, Drills, SEAF, Eagle Rearm, SOS, SSSD, etc.)
    // remain purely dynamic so they never linger as greyed-out ghosts occupying wheel space!
    if (it.color != StratagemColor::Yellow) return true;
    return it.stratagem_id == "reinforce" || it.stratagem_id == "resupply";
}

// Decides whether newly observed non-Yellow carried stratagems indicate a new mission loadout
// rather than previously-on-cooldown stratagems reappearing in the same mission.
inline bool ShouldResetMissionPins(int existing_non_yellow,
                                   int live_non_yellow,
                                   int overlap,
                                   int brand_new) noexcept {
    if (existing_non_yellow < 2 || brand_new < 2) return false;
    const int missing_existing = existing_non_yellow - overlap;
    return (overlap * 2 < live_non_yellow) ||
           (missing_existing >= 2 && overlap * 2 <= live_non_yellow);
}

// Reinforce has no cooldown timer in Helldivers 2: its HUD arrows only appear while a
// squadmate is dead (and reinforcement budget > 0), so absence from a live HUD scan must
// never dim or block Reinforce in pinned-sector mode.
inline bool IsCooldownExemptStratagem(const WheelItem& it) noexcept {
    return it.stratagem_id == "reinforce";
}

inline bool IsWheelItemBlockedByCooldown(const WheelItem& it) noexcept {
    // Under Cognitive Disruptor (scrambled_live), an absent pinned item has no known live scrambled code
    // even if it is Reinforce (e.g. all teammates alive showing '就位'), so it must stay blocked.
    return it.on_cooldown && (!IsCooldownExemptStratagem(it) || it.scrambled_live);
}

// Overlays live Cognitive Disruptor scrambled items onto canonical mission_pinned_items WITHOUT mutating
// mission_pinned_items' canonical DB codes. Preserves exact clock angles and real names for icon-matched
// pinned stratagems, marks absent pinned stratagems as cooldown placeholders (for Phase-2 MM:SS timers),
// and appends remaining contextual/unidentified live scrambled rows afterwards.
inline std::vector<WheelItem> BuildDisruptorPinnedWheelItems(const std::vector<WheelItem>& pinned_items,
                                                             const std::vector<WheelItem>& live_items) {
    if (pinned_items.empty()) return live_items;

    std::vector<bool> live_used(live_items.size(), false);
    std::vector<WheelItem> out;
    out.reserve(pinned_items.size() + live_items.size());

    for (const auto& p : pinned_items) {
        size_t hit = live_items.size();
        if (!p.stratagem_id.empty()) {
            for (size_t i = 0; i < live_items.size(); ++i) {
                if (!live_used[i] && !live_items[i].unknown_new &&
                    live_items[i].stratagem_id == p.stratagem_id) {
                    hit = i;
                    break;
                }
            }
        }
        if (hit < live_items.size()) {
            live_used[hit] = true;
            WheelItem item = live_items[hit];
            if (item.icon.Empty() && !p.icon.Empty()) item.icon = p.icon;
            if (item.name_zh.empty()) item.name_zh = p.name_zh;
            if (item.name_en.empty()) item.name_en = p.name_en;
            if (item.display_name.empty()) item.display_name = p.display_name;
            if (item.color == StratagemColor::Unknown) item.color = p.color;
            item.db_verified = false;
            item.scrambled_live = true;
            item.on_cooldown = false;
            out.push_back(std::move(item));
        } else {
            WheelItem ph = p;
            ph.db_verified = false;
            ph.scrambled_live = true;
            ph.on_cooldown = true;
            out.push_back(std::move(ph));
        }
    }

    for (size_t i = 0; i < live_items.size(); ++i) {
        if (!live_used[i]) {
            out.push_back(live_items[i]);
        }
    }
    return out;
}

inline std::vector<WheelItem> MergePinnedMissionWheelItems(std::vector<WheelItem>& pinned_items,
                                                           uint64_t& pinned_tick,
                                                           const std::vector<WheelItem>& live_items,
                                                           uint64_t now) {
    // Auto-reset mission pins if idle > 8 minutes or if a new mission's carried loadout (non-Yellow) changed.
    if (!pinned_items.empty()) {
        if (pinned_tick > 0 && (now - pinned_tick) > 480000) {
            pinned_items.clear();
            pinned_tick = 0;
        } else {
            int existing_non_yellow = 0;
            for (const auto& p : pinned_items) {
                if (p.color != StratagemColor::Yellow) ++existing_non_yellow;
            }
            int live_non_yellow = 0;
            int overlap = 0;
            int brand_new = 0;
            for (const auto& it : live_items) {
                if (!IsPinnableMissionStratagem(it) || it.color == StratagemColor::Yellow) continue;
                ++live_non_yellow;
                const bool found = std::any_of(pinned_items.begin(), pinned_items.end(),
                                               [&](const WheelItem& p) { return p.stratagem_id == it.stratagem_id; });
                if (found) ++overlap;
                else ++brand_new;
            }
            if (ShouldResetMissionPins(existing_non_yellow, live_non_yellow, overlap, brand_new)) {
                pinned_items.clear();
                pinned_tick = 0;
            }
        }
    }

    // Update existing pinned slots in-place (preserving exact clock angles!)
    for (auto& pinned : pinned_items) {
        const auto lit = std::find_if(live_items.begin(), live_items.end(),
                                      [&](const WheelItem& x) { return x.stratagem_id == pinned.stratagem_id; });
        if (lit != live_items.end()) {
            pinned = *lit;
            pinned.on_cooldown = false;
        } else {
            pinned.on_cooldown = !IsCooldownExemptStratagem(pinned);
        }
    }

    // Append newly seen pinnable stratagems (e.g., an item that was on cooldown during our first scan).
    for (const auto& it : live_items) {
        if (!IsPinnableMissionStratagem(it)) continue;
        const bool exists = std::any_of(pinned_items.begin(), pinned_items.end(),
                                        [&](const WheelItem& p) { return p.stratagem_id == it.stratagem_id; });
        if (!exists && pinned_items.size() < 12) {
            WheelItem copy = it;
            copy.on_cooldown = false;
            pinned_items.push_back(std::move(copy));
        }
    }
    pinned_tick = now;

    // Output fixed pinned sectors first, then dynamically append currently-ready contextual/one-shot
    // yellow mission stratagems (Hellbomb, Eagle Rearm, Drills, SEAF, etc.) — they vanish once used!
    std::vector<WheelItem> merged = pinned_items;
    for (const auto& it : live_items) {
        if (IsPinnableMissionStratagem(it)) continue;
        const bool already_pinned = std::any_of(
            pinned_items.begin(), pinned_items.end(),
            [&](const WheelItem& p) { return !p.stratagem_id.empty() && p.stratagem_id == it.stratagem_id; });
        if (already_pinned) continue;
        merged.push_back(it);
    }
    return merged;
}

// Tracks Illuminate Cognitive Disruptor sticky state & cache lifetime cleanly:
// 1. Only fresh per-frame scramble/color-conflict evidence refreshes the 20s sticky window (no infinite self-renewal).
// 2. Scrambled cached items keep a strict 2s TTL even after the 20s sticky window expires (no zombie scrambled cache).
// 3. Disruptor state transitions bypass user_already_aiming so stale codes are immediately replaced on-screen.
struct DisruptorRuntimeState {
    uint64_t active_until_tick = 0;
    bool cached_hud_is_disruptor = false;

    static constexpr uint64_t kStickyWindowMs = 20000u;
    static constexpr uint64_t kDisruptorCacheMaxAgeMs = 2000u;
    static constexpr uint64_t kNormalCacheMaxAgeMs = 120000u;

    bool IsStickyActive(uint64_t now) const noexcept {
        return now < active_until_tick;
    }

    uint64_t CacheMaxAgeMs(uint64_t now) const noexcept {
        return (IsStickyActive(now) || cached_hud_is_disruptor)
                   ? kDisruptorCacheMaxAgeMs
                   : kNormalCacheMaxAgeMs;
    }

    // Updates sticky timer from a completed HUD scan.
    // Returns +1 on fresh entry into disruptor mode, -1 on immediate clean exit, 0 otherwise.
    int UpdateFromScan(uint64_t now, bool auto_disruptor_detected, bool disruptor_detected) noexcept {
        if (auto_disruptor_detected) {
            const bool newly_entered = (now >= active_until_tick);
            active_until_tick = now + kStickyWindowMs;
            return newly_entered ? 1 : 0;
        }
        if (now < active_until_tick && !disruptor_detected) {
            active_until_tick = 0;
            return -1;
        }
        // Sticky hold without fresh auto_disruptor evidence must NEVER extend active_until_tick.
        return 0;
    }

    static bool ShouldReplaceActiveWheelItems(bool user_already_aiming,
                                              bool active_items_are_disruptor,
                                              bool incoming_is_disruptor) noexcept {
        return !user_already_aiming || (incoming_is_disruptor != active_items_are_disruptor);
    }
};

// Tracks the Illuminate Cognitive Disruptor's exact 2.004s scramble pulse & 200ms left-to-right wipe window
// (measured directly from 60fps 4K in-game footage: T = 2003.9ms, stdev = 6.9ms, wipe = 133..200ms,
// continuous across Ctrl open/close when idle, and frozen indefinitely once Arrow #1 lands).
struct DisruptorPhaseTracker {
    static constexpr uint64_t kPeriodMs = 2004ULL;
    static constexpr uint64_t kWipeLeadGuardMs = 25ULL;
    static constexpr uint64_t kWipeDurationMs = 215ULL;
    static constexpr uint64_t kPostWipeCaptureOffsetMs = 240ULL;
    static constexpr uint64_t kPhaseLockTtlMs = 45000ULL;
    static constexpr uint64_t kUnlockedPollIntervalMs = 260ULL;
    static constexpr uint64_t kClickConfirmFirstArrowLeadMs = 85ULL;
    static constexpr uint64_t kReopenExtraLeadMs = 95ULL;

    bool locked = false;
    bool needs_reverify = false;
    uint64_t anchor_wipe_ms = 0;
    uint64_t last_verified_ms = 0;

    void Reset() noexcept {
        locked = false;
        needs_reverify = false;
        anchor_wipe_ms = 0;
        last_verified_ms = 0;
    }

    // Pressing Arrow #1 pauses/resets the tower's 2s scramble clock until input ends;
    // mark phase for passive re-lock on the next observed wipe.
    void MarkInputFreezeOccurred() noexcept {
        locked = false;
        needs_reverify = true;
    }

    bool IsPhaseFresh(uint64_t now_ms) const noexcept {
        return locked && !needs_reverify &&
               now_ms >= last_verified_ms &&
               (now_ms - last_verified_ms) <= kPhaseLockTtlMs;
    }

    void ObserveExactWipeStart(uint64_t wipe_start_ms, uint64_t now_ms) noexcept {
        if (IsPhaseFresh(now_ms)) {
            const int64_t raw_diff = static_cast<int64_t>(wipe_start_ms) - static_cast<int64_t>(anchor_wipe_ms);
            const int64_t period = static_cast<int64_t>(kPeriodMs);
            int64_t rem = raw_diff % period;
            if (rem < 0) rem += period;
            if (rem > period / 2) rem -= period;
            if (rem >= -320 && rem <= 320) {
                // Smoothly absorb ~4ms/cycle drift without jumping on 1-frame capture jitter.
                anchor_wipe_ms = static_cast<uint64_t>(
                    static_cast<int64_t>(anchor_wipe_ms) + (rem / 2));
                last_verified_ms = now_ms;
                return;
            }
        }
        anchor_wipe_ms = wipe_start_ms;
        last_verified_ms = now_ms;
        locked = true;
        needs_reverify = false;
    }

    // Called when consecutive scans (prev_capture_ms -> curr_capture_ms) show live codes rotated.
    void ObserveWipeTransition(uint64_t prev_capture_ms, uint64_t curr_capture_ms) noexcept {
        if (curr_capture_ms <= prev_capture_ms) return;
        const uint64_t span = curr_capture_ms - prev_capture_ms;
        if (span > 900ULL) return;  // Too coarse to lock phase accurately; wait for a tighter bracket
        const uint64_t est_wipe = prev_capture_ms + span / 2ULL;
        ObserveExactWipeStart(est_wipe, curr_capture_ms);
    }

    uint64_t LastWipeTickMs(uint64_t now_ms) const noexcept {
        if (!locked) return 0;
        if (now_ms >= anchor_wipe_ms) {
            const uint64_t elapsed = now_ms - anchor_wipe_ms;
            return anchor_wipe_ms + (elapsed / kPeriodMs) * kPeriodMs;
        }
        const uint64_t back = (anchor_wipe_ms - now_ms + kPeriodMs - 1ULL) / kPeriodMs;
        const uint64_t back_ms = back * kPeriodMs;
        return (anchor_wipe_ms >= back_ms) ? (anchor_wipe_ms - back_ms) : 0ULL;
    }

    uint64_t TimeSinceLastWipeMs(uint64_t now_ms) const noexcept {
        if (!locked) return 0;
        const uint64_t last_w = LastWipeTickMs(now_ms);
        return (now_ms >= last_w) ? (now_ms - last_w) : 0ULL;
    }

    uint64_t TimeUntilNextWipeMs(uint64_t now_ms) const noexcept {
        if (!locked) return 0;
        const uint64_t since = TimeSinceLastWipeMs(now_ms);
        return (since < kPeriodMs) ? (kPeriodMs - since) : 0ULL;
    }

    bool IsInWipeWindow(uint64_t now_ms) const noexcept {
        if (!IsPhaseFresh(now_ms)) return false;
        const uint64_t since = TimeSinceLastWipeMs(now_ms);
        const uint64_t until = TimeUntilNextWipeMs(now_ms);
        return (since <= kWipeDurationMs) || (until <= kWipeLeadGuardMs);
    }

    // Returns [0, 1] fraction of the ~1.76s clean safe window remaining, or -1.0f if phase not locked.
    float SafeWindowRemainingFraction(uint64_t now_ms) const noexcept {
        if (!IsPhaseFresh(now_ms)) return -1.0f;
        const uint64_t since = TimeSinceLastWipeMs(now_ms);
        if (since <= kWipeDurationMs) return 0.0f;
        constexpr uint64_t kSafeTotalMs = kPeriodMs - kWipeDurationMs - kWipeLeadGuardMs;
        static_assert(kSafeTotalMs > 0, "Disruptor safe window must be positive");
        const uint64_t until = TimeUntilNextWipeMs(now_ms);
        if (until <= kWipeLeadGuardMs) return 0.0f;
        return std::clamp(
            static_cast<float>(until - kWipeLeadGuardMs) / static_cast<float>(kSafeTotalMs),
            0.0f, 1.0f);
    }

    // Schedules the next clean post-wipe capture while the wheel remains open in Disruptor mode.
    uint64_t NextCleanCaptureTickMs(uint64_t now_ms) const noexcept {
        if (!IsPhaseFresh(now_ms)) {
            return now_ms + kUnlockedPollIntervalMs;
        }
        const uint64_t last_w = LastWipeTickMs(now_ms);
        const uint64_t cur_clean = last_w + kPostWipeCaptureOffsetMs;
        if (cur_clean >= now_ms + 30ULL) {
            return cur_clean;
        }
        return last_w + kPeriodMs + kPostWipeCaptureOffsetMs;
    }

    struct CallTimingDecision {
        bool fire_immediately = true;
        uint64_t wait_until_capture_ms = 0;
    };

    // Exploits the 60fps-verified "Arrow #1 freezes the entire code list" mechanic:
    // - Fires immediately with 0ms delay whenever active codes are clean & Arrow #1 beats the next wipe.
    // - Only defers (~150..380ms) on the narrow boundary where active codes are stale/mid-wipe or
    //   Arrow #1 would arrive inside the next 200ms wipe window.
    CallTimingDecision EvaluateCallTiming(uint64_t now_ms,
                                          uint64_t active_codes_capture_ms,
                                          bool reopens_menu,
                                          int pre_open_delay_ms,
                                          int post_open_delay_ms) const noexcept {
        CallTimingDecision d{};
        const uint64_t lead_ms = reopens_menu
                                     ? (static_cast<uint64_t>(std::max(0, pre_open_delay_ms)) +
                                        static_cast<uint64_t>(std::max(0, post_open_delay_ms)) +
                                        kReopenExtraLeadMs)
                                     : kClickConfirmFirstArrowLeadMs;

        if (!IsPhaseFresh(now_ms)) {
            if (active_codes_capture_ms > 0 && now_ms >= active_codes_capture_ms &&
                (now_ms - active_codes_capture_ms) <= 1350ULL) {
                d.fire_immediately = true;
                return d;
            }
            d.fire_immediately = false;
            d.wait_until_capture_ms = now_ms;
            return d;
        }

        const uint64_t last_w = LastWipeTickMs(now_ms);
        const uint64_t next_w = last_w + kPeriodMs;
        const uint64_t since = (now_ms >= last_w) ? (now_ms - last_w) : 0ULL;
        const uint64_t until = (next_w >= now_ms) ? (next_w - now_ms) : 0ULL;

        // 1. Currently inside the ~215ms left-to-right wipe animation: wait for wipe to settle.
        if (since <= kWipeDurationMs) {
            d.fire_immediately = false;
            d.wait_until_capture_ms = last_w + kPostWipeCaptureOffsetMs;
            return d;
        }

        // 2. Too close to next wipe for Arrow #1 to land & freeze in time: wait for next wipe to settle.
        if (until <= lead_ms) {
            d.fire_immediately = false;
            d.wait_until_capture_ms = next_w + kPostWipeCaptureOffsetMs;
            return d;
        }

        // 3. Active codes were captured BEFORE the most recent wipe (or during it): grab 1 crisp frame now.
        if (active_codes_capture_ms < last_w + kWipeDurationMs) {
            d.fire_immediately = false;
            d.wait_until_capture_ms = now_ms;
            return d;
        }

        d.fire_immediately = true;
        return d;
    }

    // Returns true while the wheel is open in Hold+ReleaseOpenKey mode and releasing right now
    // (or within lookahead_ms) will need a post-wipe/post-scan capture instead of firing immediately.
    bool ShouldArmDeferHoldGuard(uint64_t now_ms,
                                 uint64_t active_codes_capture_ms,
                                 bool wheel_is_scanning,
                                 uint64_t wheel_opened_ms,
                                 int post_open_delay_ms,
                                 uint64_t lookahead_ms = 60ULL) const noexcept {
        if (!IsPhaseFresh(now_ms)) {
            if (wheel_is_scanning && active_codes_capture_ms < wheel_opened_ms) {
                return true;
            }
            return active_codes_capture_ms == 0 || now_ms < active_codes_capture_ms ||
                   (now_ms - active_codes_capture_ms) + lookahead_ms > 1350ULL;
        }
        const auto d_now = EvaluateCallTiming(now_ms, active_codes_capture_ms, false, 0, post_open_delay_ms);
        if (!d_now.fire_immediately) return true;
        const auto d_soon = EvaluateCallTiming(
            now_ms + lookahead_ms, active_codes_capture_ms, false, 0, post_open_delay_ms);
        return !d_soon.fire_immediately;
    }
};

inline bool DidDisruptorCodesRotate(const std::vector<WheelItem>& prev,
                                    const std::vector<WheelItem>& next) noexcept {
    if (prev.empty() || next.empty()) return false;
    // First compare items sharing a real stratagem_id (works even when counts/cooldowns shift).
    int matched_by_id = 0;
    for (const auto& a : prev) {
        if (a.on_cooldown || a.unknown_new || a.stratagem_id.empty()) continue;
        for (const auto& b : next) {
            if (b.on_cooldown || b.unknown_new) continue;
            if (a.stratagem_id == b.stratagem_id) {
                ++matched_by_id;
                if (a.code != b.code) return true;
                break;
            }
        }
    }
    if (matched_by_id > 0) return false;

    // Fallback positional comparison for unidentified scrambled rows.
    const size_t n = std::min(prev.size(), next.size());
    for (size_t i = 0; i < n; ++i) {
        if (!prev[i].on_cooldown && !next[i].on_cooldown && prev[i].code != next[i].code) {
            return true;
        }
    }
    return false;
}

// Visual & behavioral sync state for DynamicHud wheel sessions:
// Lets players distinguish cached preview during initial ~200ms HUD scan from fresh live lock-on,
// deferred layout updates (when aiming early), and unverified jammer/ion-storm/all-cooldown scans.
enum class WheelSyncState : uint8_t {
    StaticReady = 0,    // Loadout4Plus6 / Preview mode: static ready (no scan animation or preview dim)
    Scanning = 1,       // DynamicHud: awaiting live HUD verification for current wheel session
    Synced = 2,         // DynamicHud: live HUD verified for current wheel session
    UpdatePending = 3,  // DynamicHud: live layout changed while user was aiming; return to center to apply
    Unverified = 4,     // DynamicHud: initial scans found 0 callable stratagems (jammer/ion storm/all CD)
};

inline bool CanCommitWheelItem(HudCachePolicy policy, WheelSyncState state, const WheelItem& chosen,
                               const std::vector<WheelItem>& latest, uint64_t last_verified, uint64_t now,
                               bool verified_this_open) {
    if (chosen.code.empty() || IsWheelItemBlockedByCooldown(chosen)) return false;
    if (state == WheelSyncState::StaticReady || policy == HudCachePolicy::Fast) return true;
    if (state == WheelSyncState::Synced) return verified_this_open;
    if (state == WheelSyncState::Unverified) return false;
    if (state == WheelSyncState::Scanning) {
        if (policy != HudCachePolicy::Smart || last_verified == 0 || now < last_verified ||
            now - last_verified >= 15000) return false;
    } else if (!verified_this_open) {
        return false;
    }
    // A late result can change the cache while the player is aiming at the previous layout.
    return !chosen.stratagem_id.empty() && !chosen.unknown_new &&
           std::any_of(latest.begin(), latest.end(), [&](const WheelItem& item) {
               return item.stratagem_id == chosen.stratagem_id && item.code == chosen.code &&
                      !item.unknown_new && !IsWheelItemBlockedByCooldown(item);
           });
}

enum class WheelLiveSyncDecision : uint8_t {
    ApplyAndSync = 0,         // Replace active_items (or confirm unchanged) and transition to Synced
    ApplyInPlaceAndSync = 1,  // Same sector layout (angles unchanged): refresh cooldown/icons/codes in-place
    DeferUntilDeadzone = 2,   // Layout/order changed while aiming: keep cursor safe and show UpdatePending
};

// Keep the angles under the cursor, but let live arrows unlock an old grey pin
// even when a contextual command was added or removed elsewhere on the wheel.
inline void RefreshPendingPinnedCooldowns(std::vector<WheelItem>& active, const std::vector<WheelItem>& latest) {
    for (auto& slot : active) {
        if (slot.scrambled_live || !IsPinnableMissionStratagem(slot)) continue;
        for (const auto& item : latest) {
            if (item.stratagem_id != slot.stratagem_id || item.code != slot.code ||
                item.scrambled_live || !IsPinnableMissionStratagem(item)) continue;
            slot.on_cooldown = item.on_cooldown;
            break;
        }
    }
}

inline bool HasSameSectorLayout(const std::vector<WheelItem>& a,
                                const std::vector<WheelItem>& b) noexcept {
    if (a.empty() || a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (!a[i].stratagem_id.empty() || !b[i].stratagem_id.empty()) {
            if (a[i].stratagem_id != b[i].stratagem_id) return false;
        } else {
            if (a[i].code != b[i].code || a[i].color != b[i].color) return false;
        }
    }
    return true;
}

inline bool DidWheelItemsChange(const std::vector<WheelItem>& a,
                                const std::vector<WheelItem>& b) noexcept {
    if (a.size() != b.size()) return true;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].stratagem_id != b[i].stratagem_id ||
            a[i].code != b[i].code ||
            a[i].on_cooldown != b[i].on_cooldown ||
            a[i].color != b[i].color) {
            return true;
        }
    }
    return false;
}

inline WheelLiveSyncDecision EvaluateWheelLiveSyncDecision(bool user_already_aiming,
                                                           bool active_items_are_disruptor,
                                                           bool incoming_is_disruptor,
                                                           bool same_sector_layout,
                                                           bool disruptor_codes_rotated) noexcept {
    if (disruptor_codes_rotated ||
        DisruptorRuntimeState::ShouldReplaceActiveWheelItems(
            user_already_aiming, active_items_are_disruptor, incoming_is_disruptor)) {
        return WheelLiveSyncDecision::ApplyAndSync;
    }
    if (same_sector_layout) {
        return WheelLiveSyncDecision::ApplyInPlaceAndSync;
    }
    return WheelLiveSyncDecision::DeferUntilDeadzone;
}

struct WheelMathResult {
    float vec_x = 0.0f;
    float vec_y = 0.0f;
    float radius = 0.0f;
    float angle_rad = 0.0f;
    int sector = -1;
};

// XInput only reports changes. Snapshot the visible sector just before
// centering, even if the HUD finished loading while the stick was held still.
class GamepadFlickRelease {
public:
    void OnCenter(int previous_sector, uint64_t now_ms) {
        if (previous_sector < 0) return;
        last_sector_ = previous_sector;
        centered_at_ = now_ms;
    }

    int ReleaseSector(uint64_t now_ms) const {
        return now_ms - centered_at_ <= 180 ? last_sector_ : -1;
    }

private:
    int last_sector_ = -1;
    uint64_t centered_at_ = 0;
};

class RadialWheelTracker {
public:
    void Configure(int sector_count, float deadzone_px, float max_radius_px) {
        sector_count_ = std::max(0, sector_count);
        deadzone_px_ = std::clamp(deadzone_px, 8.0f, 120.0f);
        max_radius_px_ = std::clamp(max_radius_px, deadzone_px_ + 20.0f, 300.0f);
        Clamp();
    }

    void Reset() {
        vx_ = 0.0f;
        vy_ = 0.0f;
    }

    WheelMathResult AddDelta(float dx, float dy) {
        if (std::isfinite(dx) && std::isfinite(dy)) {
            vx_ += dx;
            vy_ += dy;
            Clamp();
        }
        return Evaluate();
    }

    WheelMathResult SetVector(float vx, float vy) {
        if (std::isfinite(vx) && std::isfinite(vy)) {
            vx_ = vx;
            vy_ = vy;
            Clamp();
        }
        return Evaluate();
    }

    WheelMathResult Evaluate() const {
        WheelMathResult r{};
        r.vec_x = vx_;
        r.vec_y = vy_;
        r.radius = std::hypot(vx_, vy_);

        if (sector_count_ <= 0 || r.radius < deadzone_px_) {
            r.sector = -1;
            return r;
        }
        if (sector_count_ == 1) {
            r.sector = 0;
            return r;
        }

        double angle = std::atan2(static_cast<double>(vx_), static_cast<double>(-vy_));
        if (angle < 0.0) angle += 2.0 * kPi;
        r.angle_rad = static_cast<float>(angle);

        const double span = (2.0 * kPi) / static_cast<double>(sector_count_);
        double shifted = angle + span * 0.5;
        if (shifted >= 2.0 * kPi) shifted -= 2.0 * kPi;
        int idx = static_cast<int>(std::floor(shifted / span));
        r.sector = std::clamp(idx, 0, sector_count_ - 1);
        return r;
    }

    float MaxRadius() const { return max_radius_px_; }

private:
    void Clamp() {
        const float r = std::hypot(vx_, vy_);
        if (r > max_radius_px_ && r > 0.0f) {
            const float s = max_radius_px_ / r;
            vx_ *= s;
            vy_ *= s;
        }
    }

    int sector_count_ = 0;
    float deadzone_px_ = 30.0f;
    float max_radius_px_ = 128.0f;
    float vx_ = 0.0f;
    float vy_ = 0.0f;
};

struct HardwareScanKey {
    uint16_t scan_code = 0;
    bool extended = false;
};

inline constexpr bool IsBindableMouseButtonVk(UINT vk) noexcept {
    return vk == VK_MBUTTON || vk == VK_XBUTTON1 || vk == VK_XBUTTON2;
}

inline HardwareScanKey VkToHardwareScanKey(UINT vk) {
    // Explicit handling for keys whose extended bit can be ambiguous under MapVirtualKeyW.
    switch (vk) {
        case VK_UP:       return {0x48, true};
        case VK_DOWN:     return {0x50, true};
        case VK_LEFT:     return {0x4B, true};
        case VK_RIGHT:    return {0x4D, true};
        case VK_INSERT:   return {0x52, true};
        case VK_DELETE:   return {0x53, true};
        case VK_HOME:     return {0x47, true};
        case VK_END:      return {0x4F, true};
        case VK_PRIOR:    return {0x49, true};
        case VK_NEXT:     return {0x51, true};
        case VK_LCONTROL: return {0x1D, false};
        case VK_RCONTROL: return {0x1D, true};
        case VK_LMENU:    return {0x38, false};
        case VK_RMENU:    return {0x38, true};
        case VK_LSHIFT:   return {0x2A, false};
        case VK_RSHIFT:   return {0x36, false};
        default: break;
    }
    const UINT mapped = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC_EX);
    HardwareScanKey out{};
    out.scan_code = static_cast<uint16_t>(mapped & 0xFFu);
    out.extended = ((mapped & 0xFF00u) == 0xE000u || (mapped & 0xFF00u) == 0xE100u);
    return out;
}

inline std::string CodeToString(const std::vector<Direction>& code) {
    std::string s;
    s.reserve(code.size());
    for (Direction d : code) {
        switch (d) {
            case Direction::Up:    s.push_back('U'); break;
            case Direction::Down:  s.push_back('D'); break;
            case Direction::Left:  s.push_back('L'); break;
            case Direction::Right: s.push_back('R'); break;
        }
    }
    return s;
}

inline std::vector<Direction> StringToCode(std::string_view s) {
    std::vector<Direction> out;
    out.reserve(s.size());
    for (char c : s) {
        switch (c) {
            case 'U': case 'u': out.push_back(Direction::Up); break;
            case 'D': case 'd': out.push_back(Direction::Down); break;
            case 'L': case 'l': out.push_back(Direction::Left); break;
            case 'R': case 'r': out.push_back(Direction::Right); break;
            default: break;
        }
    }
    return out;
}

inline std::string CodeToArrowsUtf8(const std::vector<Direction>& code) {
    std::string out;
    for (size_t i = 0; i < code.size(); ++i) {
        if (i > 0) out.push_back(' ');
        switch (code[i]) {
            case Direction::Up:    out += "↑"; break;
            case Direction::Down:  out += "↓"; break;
            case Direction::Left:  out += "←"; break;
            case Direction::Right: out += "→"; break;
        }
    }
    return out;
}

inline std::string WheelItem::LocalizedName(UiLanguage lang) const {
    if (IsEnglish(lang)) {
        if (!name_en.empty()) return name_en;
        if (!name_zh.empty()) return name_zh;
    } else {
        if (!name_zh.empty()) return name_zh;
        if (!name_en.empty()) return name_en;
    }
    if (unknown_new) {
        return std::string(IsEnglish(lang) ? "Unknown " : "未知新战备 ") + CodeToArrowsUtf8(code);
    }
    return display_name;
}

inline const char* ColorToString(StratagemColor c) {
    switch (c) {
        case StratagemColor::Red:    return "red";
        case StratagemColor::Blue:   return "blue";
        case StratagemColor::Green:  return "green";
        case StratagemColor::Yellow: return "yellow";
        default:                     return "unknown";
    }
}

inline StratagemColor StringToColor(std::string_view s) {
    std::string low;
    low.reserve(s.size());
    for (unsigned char c : s) {
        low.push_back(static_cast<char>((c >= 'A' && c <= 'Z') ? (c - 'A' + 'a') : c));
    }
    if (low == "red" || low == "offensive" || low == "offense") return StratagemColor::Red;
    if (low == "blue" || low == "supply") return StratagemColor::Blue;
    if (low == "green" || low == "defensive" || low == "defense") return StratagemColor::Green;
    if (low == "yellow" || low == "mission") return StratagemColor::Yellow;
    return StratagemColor::Unknown;
}

// Truncates a UTF-8 string cleanly at code-point boundaries without splitting multi-byte chars.
inline std::string TruncateUtf8Safe(std::string_view s, size_t max_bytes) {
    if (s.size() <= max_bytes) return std::string(s);
    size_t cut = max_bytes;
    // Walk back past UTF-8 continuation bytes (10xxxxxx)
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0u) == 0x80u) {
        --cut;
    }
    return std::string(s.substr(0, cut));
}

inline std::wstring Utf8ToWide(std::string_view s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

inline std::string WideToUtf8(std::wstring_view w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                                      nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                        out.data(), n, nullptr, nullptr);
    return out;
}

// IEEE-754 binary16 (FP16) -> float conversion for HDR scRGB capture LUT initialization.
inline float HalfToFloat(uint16_t h) {
    const uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16;
    uint32_t exp = (h >> 10) & 0x1Fu;
    uint32_t mant = h & 0x03FFu;
    uint32_t bits = 0;
    if (exp == 0) {
        if (mant == 0) {
            bits = sign;
        } else {
            exp = 127 - 14;
            while ((mant & 0x0400u) == 0) {
                mant <<= 1;
                --exp;
            }
            mant &= 0x03FFu;
            bits = sign | (exp << 23) | (mant << 13);
        }
    } else if (exp == 31) {
        bits = sign | 0x7F800000u | (mant << 13);
    } else {
        bits = sign | ((exp + (127 - 15)) << 23) | (mant << 13);
    }
    float out = 0.0f;
    std::memcpy(&out, &bits, sizeof(out));
    return out;
}

inline uint8_t ScRgbLinearToSrgb8(float linear_val, float sdr_white_nits = 240.0f) {
    if (std::isnan(linear_val) || linear_val <= 0.0f) return 0;
    if (!std::isfinite(linear_val)) return 255;
    const float white_scale = std::max(80.0f, sdr_white_nits) / 80.0f;
    float v = linear_val / white_scale;
    // C1-smooth highlight rolloff (Khronos PBR Neutral scalar curve, knee = 0.75):
    // - Preserves exact standard sRGB for v <= 0.75 (0..225), keeping dark/midtone scenes,
    //   colored icon borders, and HDR snow-sky HUD panels (v~0.73 -> 222) undistorted.
    // - Keeps white HUD arrows crisp (v~0.95 -> 239, SDR white v=1.0 -> 240) for strong Stage-1
    //   contrast while smoothly compressing 1.0..6.0x+ HDR highlights (240..254) without clipping.
    constexpr float kKnee = 0.75f;
    constexpr float kHeadroom = 1.0f - kKnee;
    if (v > kKnee) {
        const float excess = v - kKnee;
        v = kKnee + (kHeadroom * excess) / (kHeadroom + excess);
    }
    v = std::clamp(v, 0.0f, 1.0f);
    const float srgb = (v <= 0.0031308f)
                           ? (12.92f * v)
                           : (1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f);
    return static_cast<uint8_t>(std::lround(std::clamp(srgb, 0.0f, 1.0f) * 255.0f));
}

struct HudScanScheduleDecision {
    bool dispatch_now = false;   // Dispatch to worker immediately (possibly with worker-side high-res pre-wait)
    int64_t wait_ms = 0;         // Milliseconds remaining until capture should actually execute (>= 0)
};

// Pure scheduling policy for HUD scans:
// - Normal wheel opens (no narrow-screen overlap, remaining wait <= max_worker_prewait_ms) dispatch immediately
//   to the HUD worker thread so a high-resolution waitable timer wakes at the exact settle deadline without
//   waiting on the main thread's 16ms WM_TIMER tick.
// - Enforces min_capture_gap_ms against the last actual capture (exempting the first wheel-open scan after a
//   background poll), while keeping narrow-screen overlay hide and long recovery polls on the main timer.
inline HudScanScheduleDecision EvaluateHudScanDispatchSchedule(bool from_wheel_open,
                                                               int hud_scan_attempts,
                                                               bool last_capture_from_wheel,
                                                               int64_t desired_wait_ms,
                                                               bool has_last_capture,
                                                               int64_t since_last_capture_ms,
                                                               int64_t min_capture_gap_ms,
                                                               bool overlaps_hud_roi,
                                                               int64_t max_worker_prewait_ms = 550,
                                                               bool allow_fast_retry_bypass = false) noexcept {
    HudScanScheduleDecision d{};
    int64_t eff_wait = std::max<int64_t>(0, desired_wait_ms);
    const bool exempt_from_gap =
        from_wheel_open && ((hud_scan_attempts == 0 && !last_capture_from_wheel) || allow_fast_retry_bypass);
    if (!exempt_from_gap && has_last_capture && since_last_capture_ms < min_capture_gap_ms) {
        const int64_t gap_rem = min_capture_gap_ms - since_last_capture_ms;
        if (!from_wheel_open) {
            d.dispatch_now = false;
            d.wait_ms = gap_rem;
            return d;
        }
        if (gap_rem > eff_wait) eff_wait = gap_rem;
    }

    d.wait_ms = eff_wait;
    if (!from_wheel_open) {
        d.dispatch_now = (eff_wait == 0);
        return d;
    }
    if (overlaps_hud_roi) {
        // Keep wheel visible until the settle deadline actually arrives, then hide for 1 frame before capture.
        d.dispatch_now = (eff_wait == 0);
        return d;
    }
    d.dispatch_now = (eff_wait <= max_worker_prewait_ms);
    return d;
}

}  // namespace hd2
