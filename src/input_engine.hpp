#pragma once

#include "types.hpp"

#include <windows.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <vector>

namespace hd2 {

enum class MacroOpenAction : uint8_t {
    NoneMenuAlreadyOpen = 0,  // The open key is already held or the menu was toggled open
    HoldOpenKeyDuring = 1,    // Press open_key down -> send directions -> release open_key (for Hold mode after release or direct hotkeys)
    TapToggleOpenKey = 2,     // Tap open_key once to re-open menu -> send directions (for Toggle mode)
};

enum class AimMouseEvent : uint8_t {
    RmbDown = 0,
    RmbUp = 1,
    MmbDown = 2,
};

enum class AutoEquipUserCancelReason : uint8_t {
    Escape = 1,
    Keyboard = 2,
    RightClick = 3,
};

// Each physical press owns a separate hold. A worker finishing an earlier call
// must never release a new press, even if its UP has already been deferred too.
class OpenKeyHold {
public:
    enum class Release { NoEdge, Pass, DeferToWheel, DeferToMacro };
    bool Press() noexcept;
    uint64_t Generation() const noexcept;
    void Arm(uint64_t generation) noexcept;
    Release Lift(bool defer_for_wheel) noexcept;
    bool BeginSyntheticHold() noexcept;
    bool WheelHeld() const noexcept;
    bool Engaged() const noexcept;
    uint64_t TransferToMacro(uint64_t generation) noexcept;
    // Returns true if the caller owes a key-up. Token 0 addresses the wheel only.
    bool Finish(uint64_t token) noexcept;
    bool Reset() noexcept;

private:
    enum Phase : uint64_t { Idle, Down, Armed, WheelReleased, MacroDown, MacroReleased };
    static constexpr uint64_t kGenerationStep = 8;
    static constexpr uint64_t kPhaseMask = kGenerationStep - 1;
    std::atomic<uint64_t> state_{0};
};

struct MacroJob {
    std::vector<Direction> code;
    UINT open_key_vk = VK_LCONTROL;
    UINT dir_up_vk = VK_UP;
    UINT dir_down_vk = VK_DOWN;
    UINT dir_left_vk = VK_LEFT;
    UINT dir_right_vk = VK_RIGHT;
    int key_hold_ms = 30;
    int key_gap_ms = 30;
    int pre_open_delay_ms = 0;       // Settle wait before pressing open_key (0 for direct hotkeys, >0 after ReleaseOpenKey)
    int post_open_delay_ms = 35;
    uint64_t selected_tick = 0; // Wheel confirmation, before any live HUD verification.
    MacroOpenAction open_action = MacroOpenAction::HoldOpenKeyDuring;
    uint64_t hold_token = 0;
    uint64_t wheel_session = 0;
    uint64_t queued_tick = 0;
    bool only_in_game = true;             // Abort remaining keystrokes cleanly if helldivers2.exe loses foreground mid-macro
    std::string label;
    uint64_t call_id = 0;  // Zero for menu-only jobs.
    std::string stratagem_id;
    std::string name_zh;
    std::string name_en;
    bool scrambled = false;
};

struct MacroResult {
    bool ok = false;
    DWORD error_code = 0;
    std::string info;
    uint64_t finished_tick = 0;
    MacroJob job;

    bool CanCommitAfter(uint64_t previous_call_id) const noexcept {
        return ok && !job.code.empty() && job.call_id > previous_call_id;
    }
};

struct InputCallbacks {
    std::function<void(int dx, int dy)> on_raw_mouse_delta;
    std::function<void(bool down)> on_open_key_edge;
    std::function<void()> on_wheel_confirm_trigger;
    std::function<void(int custom_slot_index)> on_custom_hotkey;
    std::function<void()> on_loadout_scan_hotkey;
    std::function<void()> on_loadout_equip_hotkey;
    std::function<void(UINT vk)> on_picker_key;
    std::function<void(AutoEquipUserCancelReason reason)> on_auto_equip_user_cancel;
    std::function<void(bool by_rmb)> on_disruptor_defer_cancel;
    std::function<void()> on_crosshair_toggle_hotkey;
    std::function<void()> on_repeat_last_hotkey;
    std::function<void(AimMouseEvent ev)> on_aim_mouse_event;
    std::function<void(const MacroResult&)> on_macro_done;
};

class InputEngine {
public:
    InputEngine() = default;
    ~InputEngine();

    InputEngine(const InputEngine&) = delete;
    InputEngine& operator=(const InputEngine&) = delete;

    bool Initialize(HINSTANCE hinst, InputCallbacks cb, std::string& err_out);
    void Shutdown();

    // Refreshes atomic hook filter settings from current AppConfig (call from main thread after config edit).
    void ApplyConfig(const AppConfig& cfg);

    // Resets cached hook key-down flags when game focus leaves (avoids stuck edge detection after UIPI/Alt-Tab).
    void ResetTransientKeyStates();

    // Controls whether wheel-confirm click/key swallowing is currently active (with hard safety timeout).
    void SetWheelConfirmGate(bool active, TriggerMode mode, UINT custom_vk, uint64_t max_duration_ms = 12000);

    // Controls whether in-game loadout preset picker navigation keys (1-9, Up/Down, Enter/Space, Esc) are swallowed.
    void SetLoadoutPickerGate(bool active, uint64_t max_duration_ms = 20000);

    // Controls whether physical keyboard presses or mouse right-clicks immediately cancel an active auto-equip run.
    // Moving the mouse or clicking LMB never cancels; ignore_vk_until_up prevents held launch keys from self-cancelling.
    void SetAutoEquipCancelGate(bool active, UINT ignore_vk_until_up = 0, uint64_t max_duration_ms = 90000);

    // Keep the game menu open while CloseWheel decides to fire, defer or cancel.
    void SetWheelHoldGuard(bool active);
    bool HasHeldOpenKey() const;
    uint64_t TransferWheelHoldToMacro();
    bool BeginSyntheticDisruptorHoldDown(UINT open_vk);
    void ReleaseWheelHold();

    // While a deferred call is waiting for HUD verification, observes RMB (pass-through,
    // never swallowed so ADS stays instant!) and Esc (swallowed so HD2 pause menu doesn't pop up) to cancel immediately.
    void SetDisruptorCancelGate(bool active, bool allow_rmb, uint64_t max_duration_ms = 1800);
    bool ClaimDeferredCall() { return disruptor_cancel_gate_active_.exchange(false); }

    // Enqueues a ScanCode SendInput stratagem call on the dedicated worker thread.
    void EnqueueMacro(MacroJob job);

    // Exact process-image check for helldivers2.exe (zero false positives on browser tabs!).
    static bool IsForegroundHelldivers2(HWND* out_hwnd = nullptr, std::wstring* out_exe_name = nullptr);
    static bool WasLastForegroundAccessDenied();
    static bool IsProcessElevated();

    // Constructs a Win32 INPUT_MOUSE packet for bindable mouse buttons (MMB / X1 / X2).
    static bool BuildMouseButtonInput(UINT btn_vk, bool button_up, INPUT& out_input) noexcept;
    static bool MatchesMouseConfirmTrigger(TriggerMode tm, UINT custom_vk, UINT btn_vk) noexcept;
    static bool ShouldAcceptMacroJob(const MacroJob& job) noexcept;
    static bool ShouldPreserveAutoEquipIgnoreKey(UINT ignore_vk,
                                                 bool async_key_down,
                                                 UINT swallowed_picker_vk,
                                                 uint64_t swallowed_picker_tick_ms,
                                                 uint64_t now_ms) noexcept;

private:
    static LRESULT CALLBACK MsgWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK LowLevelKeyboardProc(int code, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK LowLevelMouseProc(int code, WPARAM wp, LPARAM lp);

    void HookThreadLoop(const std::function<void(bool ok, std::string err)>& on_ready);
    void HandleRawInput(HRAWINPUT hraw);
    void WorkerLoop();
    static bool SendHardwareKey(const HardwareScanKey& hk, bool key_up, DWORD& err_out);
    static bool SendMouseButton(UINT btn_vk, bool button_up, DWORD& err_out);
    static bool SendOpenKey(UINT open_vk, const HardwareScanKey& open_hk, bool key_up, DWORD& err_out);

    bool HandleOpenKeyEdge(bool down);
    void ReleaseOpenKeyIfIdle(UINT open_vk);
    void ResetOpenKey();

    static inline std::atomic<InputEngine*> g_self_{nullptr};
    static inline std::atomic<bool> g_last_fg_access_denied_{false};

    HINSTANCE hinst_ = nullptr;
    HWND msg_hwnd_ = nullptr;
    bool class_registered_ = false;
    HANDLE stop_event_ = nullptr;

    // Dedicated lightweight hook thread (bare GetMessageW pump; immune to LowLevelHooksTimeout).
    std::thread hook_thread_;
    std::atomic<DWORD> hook_tid_{0};

    InputCallbacks cb_{};

    // Atomic state read inside low-level hooks (lock-free, zero Win32 queries inside hook!)
    std::atomic<UINT> open_key_vk_{VK_LCONTROL};
    OpenKeyHold open_hold_;
    uint64_t wheel_press_ = 0;  // main-thread press associated with the dispatched DOWN
    std::atomic<uint64_t> wheel_hold_deadline_ms_{0};
    std::atomic<UINT> loadout_scan_vk_{VK_F8};
    std::atomic<UINT> loadout_equip_vk_{VK_F9};
    std::atomic<UINT> crosshair_toggle_vk_{0};
    std::atomic<UINT> repeat_last_vk_{0};
    std::atomic<bool> crosshair_observe_aim_{false};
    std::atomic<bool> crosshair_hide_on_mmb_{false};

    std::atomic<bool> wheel_gate_active_{false};
    std::atomic<int> wheel_trigger_mode_{static_cast<int>(TriggerMode::ReleaseOpenKey)};
    std::atomic<UINT> wheel_custom_vk_{0};
    std::atomic<uint64_t> wheel_gate_deadline_ms_{0};
    std::atomic<uint32_t> wheel_gate_gen_{0};
    uint32_t last_confirmed_gen_ = 0;  // Main-thread deduplication guard for LL vs Raw Input confirm

    std::atomic<bool> picker_gate_active_{false};
    std::atomic<uint64_t> picker_gate_deadline_ms_{0};
    std::atomic<UINT> swallowed_picker_vk_{0};
    std::atomic<uint64_t> swallowed_picker_tick_ms_{0};

    std::atomic<bool> auto_equip_cancel_gate_active_{false};
    std::atomic<uint64_t> auto_equip_cancel_gate_deadline_ms_{0};
    std::atomic<UINT> auto_equip_ignore_vk_{0};

    // Cognitive Disruptor RMB/Esc instant cancel gates.
    std::atomic<bool> disruptor_cancel_gate_active_{false};
    std::atomic<bool> disruptor_cancel_allow_rmb_{false};
    std::atomic<uint64_t> disruptor_cancel_gate_deadline_ms_{0};
    std::atomic<uint64_t> last_ll_disruptor_cancel_tick_ms_{0};
    std::atomic<bool> swallowed_disruptor_esc_up_{false};
    std::atomic<uint64_t> swallowed_disruptor_esc_tick_ms_{0};

    // Paired confirm-up swallowing & LL-vs-Raw-Input deduplication state.
    std::atomic<UINT> swallowed_custom_confirm_vk_{0};
    std::atomic<uint64_t> swallowed_custom_confirm_tick_ms_{0};
    std::atomic<UINT> swallowed_mouse_confirm_btn_{0};
    std::atomic<uint64_t> swallowed_mouse_confirm_tick_ms_{0};
    std::atomic<uint64_t> last_ll_confirm_tick_ms_{0};
    std::atomic<uint64_t> last_ll_mouse_open_tick_ms_{0};

    std::array<std::atomic<UINT>, 6> custom_slot_vks_{};
    std::array<std::atomic<bool>, 6> custom_slot_down_{};
    std::array<std::atomic<bool>, 4> physical_wasd_down_{};  // Non-injected physical W, A, S, D state
    std::atomic<uint8_t> macro_suppress_wasd_mask_{0};       // Bitmask (W=1,A=2,S=4,D=8) suppressed during WASD macro playback
    std::atomic<uint64_t> macro_suppress_deadline_ms_{0};
    std::atomic<bool> loadout_key_down_{false};
    std::atomic<bool> loadout_equip_down_{false};
    std::atomic<bool> crosshair_key_down_{false};
    std::atomic<bool> repeat_key_down_{false};

    // Dedicated macro sender worker thread
    std::mutex job_mtx_;
    std::condition_variable job_cv_;
    std::queue<MacroJob> job_queue_;
    std::atomic<bool> worker_stop_{false};
    std::thread worker_thread_;

    std::mutex done_mtx_;
    std::queue<MacroResult> done_queue_;
};

}  // namespace hd2
