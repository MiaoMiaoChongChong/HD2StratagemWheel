#pragma once

#include "types.hpp"

#include <windows.h>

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
    NoneMenuAlreadyOpen = 0,  // User is already holding/toggled open key -> send directions directly
    HoldOpenKeyDuring = 1,    // Press open_key down -> send directions -> release open_key (for Hold mode after release or direct hotkeys)
    TapToggleOpenKey = 2,     // Tap open_key once to re-open menu -> send directions (for Toggle mode)
};

enum class AimMouseEvent : uint8_t {
    RmbDown = 0,
    RmbUp = 1,
    MmbDown = 2,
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
    MacroOpenAction open_action = MacroOpenAction::HoldOpenKeyDuring;
    bool guard_open_key_release = false;  // In Hold + click-confirm mode, defer early physical open_key UP until macro finishes
    std::string label;
};

struct InputCallbacks {
    std::function<void(int dx, int dy)> on_raw_mouse_delta;
    std::function<void(bool down)> on_open_key_edge;
    std::function<void()> on_wheel_confirm_trigger;
    std::function<void(int custom_slot_index)> on_custom_hotkey;
    std::function<void()> on_loadout_scan_hotkey;
    std::function<void()> on_crosshair_toggle_hotkey;
    std::function<void()> on_repeat_last_hotkey;
    std::function<void(AimMouseEvent ev)> on_aim_mouse_event;
    std::function<void(bool ok, DWORD error_code, const std::string& info)> on_macro_done;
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

    // Enqueues a ScanCode SendInput stratagem call on the dedicated worker thread.
    void EnqueueMacro(MacroJob job);

    // Exact process-image check for helldivers2.exe (zero false positives on browser tabs!).
    static bool IsForegroundHelldivers2(HWND* out_hwnd = nullptr, std::wstring* out_exe_name = nullptr);
    static bool IsProcessElevated();

private:
    struct MacroDonePayload {
        bool ok = false;
        DWORD error_code = 0;
        std::string info;
    };

    static LRESULT CALLBACK MsgWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK LowLevelKeyboardProc(int code, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK LowLevelMouseProc(int code, WPARAM wp, LPARAM lp);

    void HandleRawInput(HRAWINPUT hraw);
    void WorkerLoop();
    static bool SendHardwareKey(const HardwareScanKey& hk, bool key_up, DWORD& err_out);

    static inline InputEngine* g_self_ = nullptr;

    HINSTANCE hinst_ = nullptr;
    HWND msg_hwnd_ = nullptr;
    bool class_registered_ = false;
    HHOOK kbd_hook_ = nullptr;
    HHOOK mouse_hook_ = nullptr;

    InputCallbacks cb_{};

    // Atomic state read inside low-level hooks (lock-free, zero Win32 queries inside hook!)
    std::atomic<UINT> open_key_vk_{VK_LCONTROL};
    std::atomic<bool> open_key_down_{false};
    std::atomic<UINT> loadout_scan_vk_{VK_F8};
    std::atomic<UINT> crosshair_toggle_vk_{0};
    std::atomic<UINT> repeat_last_vk_{0};
    std::atomic<bool> crosshair_observe_aim_{false};
    std::atomic<bool> crosshair_hide_on_mmb_{false};

    std::atomic<bool> hold_open_key_guard_{false};
    std::atomic<bool> open_key_swallowed_up_{false};

    std::atomic<bool> wheel_gate_active_{false};
    std::atomic<int> wheel_trigger_mode_{static_cast<int>(TriggerMode::ReleaseOpenKey)};
    std::atomic<UINT> wheel_custom_vk_{0};
    std::atomic<uint64_t> wheel_gate_deadline_ms_{0};

    std::array<std::atomic<UINT>, 6> custom_slot_vks_{};
    std::array<std::atomic<bool>, 6> custom_slot_down_{};
    std::atomic<bool> loadout_key_down_{false};
    std::atomic<bool> crosshair_key_down_{false};
    std::atomic<bool> repeat_key_down_{false};

    // Dedicated macro sender worker thread
    std::mutex job_mtx_;
    std::condition_variable job_cv_;
    std::queue<MacroJob> job_queue_;
    std::atomic<bool> worker_stop_{false};
    std::thread worker_thread_;

    std::mutex done_mtx_;
    std::queue<MacroDonePayload> done_queue_;
};

}  // namespace hd2
