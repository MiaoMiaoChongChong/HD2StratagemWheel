#pragma once

#include "types.hpp"

#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

namespace hd2 {

struct GamepadCallbacks {
    std::function<void(bool down)> on_open_button_edge;
    std::function<void()> on_cancel_wheel;
    std::function<void(float norm_x, float norm_y)> on_stick_vector;  // Screen coords: +X right, -Y up; (0,0) inside deadzone
    std::function<void()> on_confirm_button;
    std::function<void()> on_repeat_last_button;
    std::function<void(bool aiming)> on_lt_aim_edge;
    std::function<void(bool connected, int active_index)> on_connection_changed;
};

class GamepadEngine {
public:
    GamepadEngine() = default;
    ~GamepadEngine();
    GamepadEngine(const GamepadEngine&) = delete;
    GamepadEngine& operator=(const GamepadEngine&) = delete;

    bool Initialize(HWND notify_hwnd, UINT notify_msg, GamepadCallbacks cb);
    void Shutdown();

    void ApplyConfig(const GamepadConfig& cfg);
    void SetPollingActive(bool game_fg, bool wheel_open, bool settings_visible);
    void ResetTransientStates();

    // Called on main thread when notify_hwnd receives notify_msg.
    void DrainEvents();

    bool IsAvailable() const;
    bool IsConnected() const;
    int ActiveControllerIndex() const;

    // Pure unit-testable helpers:
    // Radial scaled deadzone: raw_x, raw_y in [-32768, 32767], deadzone in [0.15, 0.65].
    // Outputs screen-oriented normalized vector in [-1, 1] (+X right, -Y up).
    static void NormalizeStick(int16_t raw_x, int16_t raw_y, float deadzone, float& out_nx, float& out_ny);
    static bool IsButtonPressed(uint16_t buttons, uint8_t left_trigger, uint8_t right_trigger, GamepadButton btn);
    static bool CanCoalesceStickVectors(float prev_nx, float prev_ny, float next_nx, float next_ny) noexcept;

private:
    struct XInputGamepad;
    struct XInputState;
    using XInputGetStateFn = DWORD(WINAPI*)(DWORD dwUserIndex, XInputState* pState);

    enum class EventType : uint8_t {
        OpenButtonEdge = 0,
        StickVector = 1,
        ConfirmButton = 2,
        RepeatLastButton = 3,
        LtAimEdge = 4,
        ConnectionChanged = 5,
        CancelWheel = 6,
    };

    struct Event {
        EventType type = EventType::OpenButtonEdge;
        bool flag = false;
        int int_val = -1;
        float nx = 0.0f;
        float ny = 0.0f;
    };

    bool LoadXInput();
    void UnloadXInput();
    void PollThreadLoop();
    void PushEvent(const Event& ev);
    void UpdateConnectionState(bool connected, int active_index);

    static bool EvalButtonWithHysteresis(const XInputGamepad& gp, GamepadButton btn, bool prev_down);

    HWND notify_hwnd_ = nullptr;
    UINT notify_msg_ = 0;
    GamepadCallbacks cb_{};

    HMODULE xinput_dll_ = nullptr;
    XInputGetStateFn xinput_get_state_ = nullptr;

    std::atomic<bool> available_{false};
    std::atomic<bool> connected_{false};
    std::atomic<int> active_index_{-1};
    std::atomic<bool> stopping_{false};
    std::atomic<bool> notify_posted_{false};

    std::mutex state_mtx_;
    std::condition_variable state_cv_;
    bool stop_ = false;
    GamepadConfig cfg_{};
    bool game_fg_ = false;
    bool wheel_open_ = false;
    bool settings_visible_ = false;
    uint64_t reset_generation_ = 0;

    std::mutex event_mtx_;
    std::deque<Event> event_queue_;

    std::thread poll_thread_;
};

}  // namespace hd2
