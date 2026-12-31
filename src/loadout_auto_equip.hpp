#pragma once

#include "capture.hpp"
#include "loadout_recognizer.hpp"
#include "stratagem_db.hpp"
#include "types.hpp"

#include <windows.h>

#include <array>
#include <atomic>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

namespace hd2 {

struct IconMatchLocation {
    bool found = false;
    int x = 0;
    int y = 0;
    int size = 0;
    float score = -1.0f;
    float edge_score = -1.0f;
    bool confirmed_top1 = false;
};

struct LoadoutSlotsSnapshot {
    int player_col = -1;
    int active_slot_idx = -1;               // 0..3 slot currently framed by bright yellow outline (-1 if unknown)
    std::array<RectI, 4> slot_rects{};      // Exact 16:9 safe-frame pixel rect of each of the 4 loadout slots
    std::array<bool, 4> is_empty{};         // True when slot interior is flat dark/grey (no stratagem icon)
    std::array<std::string, 4> slot_ids{};  // Recognized stratagem ID per slot (empty if empty or unrecognized)
};

struct HellpodPickerLayout {
    bool open = false;          // True when a player's stratagem picker panel is currently open
    int player_col = -1;        // 0..3 (Player 1..4 left-to-right across the 16:9 HUD safe area)
    RectI grid_roi{};           // Tight 4-column scrollable stratagem icon grid
    RectI top_slots_roi{};      // Active player's 4 top loadout slots above [Z]..[C]
    POINT hover_pt{0, 0};       // Frame-local center of grid_roi for mouse-wheel scrolling
    POINT btn_z_pt{0, 0};       // Frame-local [Z] previous category button
    POINT btn_c_pt{0, 0};       // Frame-local [C] next category button
    int dominant_category = -1; // 0=Red(Offensive), 1=Blue(Supply), 2=Green(Defensive), -1=unknown
    float red_frac = 0.0f;      // Chromatic pixel fraction of Red (Offensive) icons in grid_roi
    float blue_frac = 0.0f;     // Chromatic pixel fraction of Blue (Supply) icons in grid_roi
    float green_frac = 0.0f;    // Chromatic pixel fraction of Green (Defensive) icons in grid_roi
};

enum class AutoEquipCancelSource : uint8_t {
    None = 0,
    HotkeyOrUi = 1,
    EscapeKey = 2,
    KeyboardKey = 3,
    MouseRightClick = 4,
};

using AutoEquipDebugTask = std::function<void(FastScreenCapturer&)>;

struct AutoEquipRequest {
    HWND target_wnd = nullptr;
    CaptureBackend backend = CaptureBackend::GdiSafe;
    std::array<std::string, 4> target_slots{};
    RectI saved_anchor{};
    int step_delay_ms = 180;
    bool only_in_game = true;
    UiLanguage language = UiLanguage::ZhCn;
    std::shared_ptr<const StratagemDatabase> db;
    std::shared_ptr<const LoadoutRecognizer> loadout_rec;
    bool save_debug_captures = false;
    std::filesystem::path debug_capture_dir;
    std::function<void(AutoEquipDebugTask)> enqueue_debug_capture;
    const std::atomic<uint8_t>* cancel_source = nullptr;
};

struct AutoEquipResult {
    bool ok = false;
    bool cancelled = false;
    int target_count = 0;
    int equipped_count = 0;
    int skipped_already_equipped = 0;
    int failed_count = 0;
    bool calibrated_now = false;
    RectI anchor_rect{};
    std::string message;
    std::vector<std::string> trace_lines;
};

class LoadoutAutoEquipper {
public:
    // Fast strided (stride-4) mean absolute RGB difference in [0.0f, 255.0f] between two same-sized frames inside roi.
    // Returns 0.0f if either frame is empty, dimensions mismatch, or the clamped ROI is empty.
    static float ComputeRoiMad(const BgraImage& a,
                               const BgraImage& b,
                               const RectI& roi = {});

    static bool PanelHasSettled(const BgraImage& before, const BgraImage& probe,
                                const BgraImage& after, const RectI& roi, bool slot_click);

    // Detects whether the Hellpod Stratagem Picker popup is open in any of the 4 player columns (P1..P4)
    // and returns exact tight grid ROI, top-4-slot ROI, scroll hover center, [Z]/[C] buttons, and current category.
    // When locked_col is in [0..3], restricts detection strictly to that player column (preventing mid-run teammate hijack).
    static HellpodPickerLayout DetectPickerLayout(const BgraImage& frame, int locked_col = -1);

    // Inspects a player column's 4 loadout slots (top slots when picker is open, bottom slots when picker is closed)
    // using exact 16:9 safe-frame geometry and HDR-invariant Sobel edge + RGB recognition.
    static LoadoutSlotsSnapshot InspectPlayerLoadoutSlots(const BgraImage& frame,
                                                          int player_col,
                                                          bool top_slots,
                                                          const LoadoutRecognizer& rec,
                                                          const StratagemDatabase& db);

    // Pure decision helper for multi-slot replacement (e.g. ABCD -> EBGF):
    // Returns -2 if ALL desired_ids are already equipped across the 4 slots, 0..3 for the best slot to open/replace
    // (preferring empty slots first, then unwanted filled slots, never touching protected or desired slots), or -1.
    static int ChooseClosedSlotToReplace(const LoadoutSlotsSnapshot& snap,
                                         const std::unordered_set<std::string>& desired_ids,
                                         const std::array<bool, 4>& protected_slots);

    // Lightweight chromatic compatibility gate rejecting armor/text/wrong-category patches before/after template match.
    static bool PassesStratagemColorGate(const BgraImage& frame,
                                         int x,
                                         int y,
                                         int sz,
                                         StratagemColor expected_color);

    // Pure category-order scroll planners based on HD2's fixed Red(0) -> Blue(1) -> Green(2) picker layout.
    static bool ChooseInitialScrollUpFirst(const HellpodPickerLayout& layout,
                                           int min_target_cat,
                                           int max_target_cat);
    static int ComputeWheelTicksForStep(const HellpodPickerLayout& layout,
                                        bool down,
                                        int min_target_cat,
                                        int max_target_cat,
                                        bool reverse_pass);
    static bool ShouldEarlyStopCategoryOvershoot(const HellpodPickerLayout& layout,
                                                 bool down,
                                                 int min_target_cat,
                                                 int max_target_cat);

    // Single-pass multi-target visual template locator: applies fast chromatic gating, computes each candidate patch's
    // 32x32 feature ONCE and scores all color-compatible target_ids simultaneously, then refines and #1-verifies.
    // Returns the index into target_ids of the highest-scoring #1-verified match (or -1 if none found), populating out_loc.
    static int LocateAnyTargetInFrame(const BgraImage& frame,
                                      const std::vector<std::string>& target_ids,
                                      const LoadoutRecognizer& rec,
                                      const StratagemDatabase& db,
                                      const RectI& search_roi,
                                      const RectI& exclude_rect,
                                      int hint_icon_size,
                                      IconMatchLocation& out_loc,
                                      float min_score = 0.58f);

    // Pure, unit-testable visual template locator for a stratagem icon inside a full screenshot.
    static IconMatchLocation LocateIconInFrame(const BgraImage& frame,
                                               const std::string& stratagem_id,
                                               const LoadoutRecognizer& rec,
                                               const StratagemDatabase& db,
                                               const RectI& search_roi = {},
                                               const RectI& exclude_rect = {},
                                               int hint_icon_size = 0,
                                               float min_score = 0.58f);

    // Executes the visual Hellpod auto-equip flow safely on a worker thread.
    static AutoEquipResult Run(FastScreenCapturer& capturer,
                               const AutoEquipRequest& req,
                               const std::atomic<bool>& cancel_flag,
                               std::function<void(int step_done, int total_steps, const std::string& status_msg)> on_progress = nullptr);
};

}  // namespace hd2
