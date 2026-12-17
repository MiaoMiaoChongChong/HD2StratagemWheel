#include "gamepad_engine.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <utility>

namespace hd2 {

// Binary-compatible with Win32 <xinput.h> XINPUT_GAMEPAD / XINPUT_STATE (zero static .lib dependency).
struct GamepadEngine::XInputGamepad {
    WORD wButtons;
    BYTE bLeftTrigger;
    BYTE bRightTrigger;
    SHORT sThumbLX;
    SHORT sThumbLY;
    SHORT sThumbRX;
    SHORT sThumbRY;
};

struct GamepadEngine::XInputState {
    DWORD dwPacketNumber;
    XInputGamepad Gamepad;
};

namespace {

constexpr uint16_t kXInputGamepadDpadUp = 0x0001u;
constexpr uint16_t kXInputGamepadDpadDown = 0x0002u;
constexpr uint16_t kXInputGamepadDpadLeft = 0x0004u;
constexpr uint16_t kXInputGamepadDpadRight = 0x0008u;
constexpr uint16_t kXInputGamepadStart = 0x0010u;
constexpr uint16_t kXInputGamepadBack = 0x0020u;
constexpr uint16_t kXInputGamepadLeftThumb = 0x0040u;
constexpr uint16_t kXInputGamepadRightThumb = 0x0080u;
constexpr uint16_t kXInputGamepadLeftShoulder = 0x0100u;
constexpr uint16_t kXInputGamepadRightShoulder = 0x0200u;
constexpr uint16_t kXInputGamepadA = 0x1000u;
constexpr uint16_t kXInputGamepadB = 0x2000u;
constexpr uint16_t kXInputGamepadX = 0x4000u;
constexpr uint16_t kXInputGamepadY = 0x8000u;

constexpr uint8_t kTriggerPureThreshold = 100u;
constexpr uint8_t kTriggerPressThreshold = 110u;
constexpr uint8_t kTriggerReleaseThreshold = 80u;

constexpr float kDefaultDeadzone = 0.28f;
constexpr float kMinConfigDeadzone = 0.15f;
constexpr float kMaxConfigDeadzone = 0.65f;
constexpr float kStickEmitEpsilon = 0.015f;

constexpr std::chrono::milliseconds kActivePollInterval(8);
constexpr std::chrono::milliseconds kSettingsProbeInterval(500);
constexpr std::chrono::milliseconds kFullScanInterval(1000);
constexpr std::chrono::milliseconds kMinDisconnectedSleep(10);

constexpr size_t kMaxQueuedEvents = 256u;

GamepadConfig SanitizeConfig(GamepadConfig cfg) {
    if (!std::isfinite(cfg.stick_deadzone)) {
        cfg.stick_deadzone = kDefaultDeadzone;
    } else {
        cfg.stick_deadzone = std::clamp(cfg.stick_deadzone, kMinConfigDeadzone, kMaxConfigDeadzone);
    }
    return cfg;
}

}  // namespace

GamepadEngine::~GamepadEngine() {
    Shutdown();
}

bool GamepadEngine::Initialize(HWND notify_hwnd, UINT notify_msg, GamepadCallbacks cb) {
    Shutdown();

    if (!LoadXInput()) {
        available_.store(false, std::memory_order_release);
        return false;
    }

    notify_hwnd_ = notify_hwnd;
    notify_msg_ = notify_msg;
    cb_ = std::move(cb);

    stopping_.store(false, std::memory_order_release);
    connected_.store(false, std::memory_order_release);
    active_index_.store(-1, std::memory_order_release);
    notify_posted_.store(false, std::memory_order_release);

    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        stop_ = false;
    }
    {
        std::lock_guard<std::mutex> lk(event_mtx_);
        event_queue_.clear();
    }

    available_.store(true, std::memory_order_release);
    poll_thread_ = std::thread(&GamepadEngine::PollThreadLoop, this);
    return true;
}

void GamepadEngine::Shutdown() {
    stopping_.store(true, std::memory_order_release);

    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        stop_ = true;
    }
    state_cv_.notify_all();

    if (poll_thread_.joinable()) {
        if (poll_thread_.get_id() != std::this_thread::get_id()) {
            poll_thread_.join();
        } else {
            poll_thread_.detach();
        }
    }

    {
        std::lock_guard<std::mutex> lk(event_mtx_);
        event_queue_.clear();
        notify_posted_.store(false, std::memory_order_release);
    }

    cb_ = {};
    notify_hwnd_ = nullptr;
    notify_msg_ = 0;

    available_.store(false, std::memory_order_release);
    connected_.store(false, std::memory_order_release);
    active_index_.store(-1, std::memory_order_release);

    UnloadXInput();
}

void GamepadEngine::ApplyConfig(const GamepadConfig& cfg) {
    const GamepadConfig sanitized = SanitizeConfig(cfg);
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        if (cfg_ != sanitized) {
            cfg_ = sanitized;
            changed = true;
        }
    }
    if (changed) {
        state_cv_.notify_one();
    }
}

void GamepadEngine::SetPollingActive(bool game_fg, bool wheel_open, bool settings_visible) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        if (game_fg_ != game_fg || wheel_open_ != wheel_open || settings_visible_ != settings_visible) {
            game_fg_ = game_fg;
            wheel_open_ = wheel_open;
            settings_visible_ = settings_visible;
            changed = true;
        }
    }
    if (changed) {
        state_cv_.notify_one();
    }
}

void GamepadEngine::ResetTransientStates() {
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        ++reset_generation_;
    }
    {
        std::lock_guard<std::mutex> lk(event_mtx_);
        std::erase_if(event_queue_, [](const Event& ev) {
            return ev.type != EventType::ConnectionChanged;
        });
    }
}

void GamepadEngine::DrainEvents() {
    std::deque<Event> local;
    {
        std::lock_guard<std::mutex> lk(event_mtx_);
        notify_posted_.store(false, std::memory_order_release);
        local.swap(event_queue_);
    }

    for (const Event& ev : local) {
        if (stopping_.load(std::memory_order_acquire)) {
            break;
        }
        switch (ev.type) {
            case EventType::OpenButtonEdge:
                if (cb_.on_open_button_edge) {
                    cb_.on_open_button_edge(ev.flag);
                }
                break;
            case EventType::StickVector:
                if (cb_.on_stick_vector) {
                    cb_.on_stick_vector(ev.nx, ev.ny);
                }
                break;
            case EventType::ConfirmButton:
                if (cb_.on_confirm_button) {
                    cb_.on_confirm_button();
                }
                break;
            case EventType::RepeatLastButton:
                if (cb_.on_repeat_last_button) {
                    cb_.on_repeat_last_button();
                }
                break;
            case EventType::LtAimEdge:
                if (cb_.on_lt_aim_edge) {
                    cb_.on_lt_aim_edge(ev.flag);
                }
                break;
            case EventType::ConnectionChanged:
                if (cb_.on_connection_changed) {
                    cb_.on_connection_changed(ev.flag, ev.int_val);
                }
                break;
            case EventType::CancelWheel:
                if (cb_.on_cancel_wheel) {
                    cb_.on_cancel_wheel();
                }
                break;
        }
    }
}

bool GamepadEngine::IsAvailable() const {
    return available_.load(std::memory_order_acquire);
}

bool GamepadEngine::IsConnected() const {
    return connected_.load(std::memory_order_acquire);
}

int GamepadEngine::ActiveControllerIndex() const {
    return active_index_.load(std::memory_order_acquire);
}

void GamepadEngine::NormalizeStick(int16_t raw_x, int16_t raw_y, float deadzone, float& out_nx, float& out_ny) {
    const float dz = std::isfinite(deadzone) ? std::clamp(deadzone, 0.0f, 0.95f) : kDefaultDeadzone;

    const float sx = (raw_x < 0) ? (static_cast<float>(raw_x) / 32768.0f)
                                 : (static_cast<float>(raw_x) / 32767.0f);
    // XInput +Y is UP; convert to screen coordinates where -Y is UP.
    const float raw_sy = (raw_y < 0) ? (static_cast<float>(raw_y) / 32768.0f)
                                     : (static_cast<float>(raw_y) / 32767.0f);
    const float sy = (raw_sy == 0.0f) ? 0.0f : -raw_sy;

    const float mag = std::sqrt(sx * sx + sy * sy);
    if (mag <= dz || mag <= 1e-6f) {
        out_nx = 0.0f;
        out_ny = 0.0f;
        return;
    }

    const float clamped_mag = std::min(mag, 1.0f);
    const float scaled_mag = (clamped_mag - dz) / (1.0f - dz);
    const float scale = scaled_mag / mag;

    out_nx = std::clamp(sx * scale, -1.0f, 1.0f);
    out_ny = std::clamp(sy * scale, -1.0f, 1.0f);
    if (out_nx == 0.0f) out_nx = 0.0f;
    if (out_ny == 0.0f) out_ny = 0.0f;
}

bool GamepadEngine::IsButtonPressed(uint16_t buttons, uint8_t left_trigger, uint8_t right_trigger,
                                    GamepadButton btn) {
    switch (btn) {
        case GamepadButton::None:
            return false;
        case GamepadButton::LB:
            return (buttons & kXInputGamepadLeftShoulder) != 0;
        case GamepadButton::RB:
            return (buttons & kXInputGamepadRightShoulder) != 0;
        case GamepadButton::LT:
            return left_trigger >= kTriggerPureThreshold;
        case GamepadButton::RT:
            return right_trigger >= kTriggerPureThreshold;
        case GamepadButton::Back:
            return (buttons & kXInputGamepadBack) != 0;
        case GamepadButton::Start:
            return (buttons & kXInputGamepadStart) != 0;
        case GamepadButton::LS:
            return (buttons & kXInputGamepadLeftThumb) != 0;
        case GamepadButton::RS:
            return (buttons & kXInputGamepadRightThumb) != 0;
        case GamepadButton::A:
            return (buttons & kXInputGamepadA) != 0;
        case GamepadButton::B:
            return (buttons & kXInputGamepadB) != 0;
        case GamepadButton::X:
            return (buttons & kXInputGamepadX) != 0;
        case GamepadButton::Y:
            return (buttons & kXInputGamepadY) != 0;
        case GamepadButton::DpadUp:
            return (buttons & kXInputGamepadDpadUp) != 0;
        case GamepadButton::DpadDown:
            return (buttons & kXInputGamepadDpadDown) != 0;
        case GamepadButton::DpadLeft:
            return (buttons & kXInputGamepadDpadLeft) != 0;
        case GamepadButton::DpadRight:
            return (buttons & kXInputGamepadDpadRight) != 0;
    }
    return false;
}

bool GamepadEngine::CanCoalesceStickVectors(float prev_nx, float prev_ny, float next_nx, float next_ny) noexcept {
    const bool prev_zero = (prev_nx == 0.0f && prev_ny == 0.0f);
    const bool next_zero = (next_nx == 0.0f && next_ny == 0.0f);
    // Preserve zero <-> non-zero transitions so rapid flick-then-release never drops the flick timestamp.
    return prev_zero == next_zero;
}

bool GamepadEngine::EvalButtonWithHysteresis(const XInputGamepad& gp, GamepadButton btn, bool prev_down) {
    if (btn == GamepadButton::LT) {
        return prev_down ? (gp.bLeftTrigger >= kTriggerReleaseThreshold)
                         : (gp.bLeftTrigger >= kTriggerPressThreshold);
    }
    if (btn == GamepadButton::RT) {
        return prev_down ? (gp.bRightTrigger >= kTriggerReleaseThreshold)
                         : (gp.bRightTrigger >= kTriggerPressThreshold);
    }
    return IsButtonPressed(gp.wButtons, gp.bLeftTrigger, gp.bRightTrigger, btn);
}

bool GamepadEngine::LoadXInput() {
    static_assert(sizeof(XInputGamepad) == 12, "XInputGamepad ABI size mismatch");
    static_assert(sizeof(XInputState) == 16, "XInputState ABI size mismatch");

    static constexpr const wchar_t* kDllCandidates[] = {
        L"xinput1_4.dll",
        L"xinput1_3.dll",
        L"xinput9_1_0.dll",
    };

    for (const wchar_t* dll_name : kDllCandidates) {
        HMODULE mod = LoadLibraryW(dll_name);
        if (!mod) {
            continue;
        }
        FARPROC proc = GetProcAddress(mod, "XInputGetState");
        if (!proc) {
            FreeLibrary(mod);
            continue;
        }
        xinput_dll_ = mod;
        xinput_get_state_ = reinterpret_cast<XInputGetStateFn>(proc);
        return true;
    }
    return false;
}

void GamepadEngine::UnloadXInput() {
    xinput_get_state_ = nullptr;
    if (xinput_dll_) {
        FreeLibrary(xinput_dll_);
        xinput_dll_ = nullptr;
    }
}

void GamepadEngine::PushEvent(const Event& ev) {
    {
        std::lock_guard<std::mutex> lk(event_mtx_);
        const bool can_coalesce =
            !event_queue_.empty() &&
            ((ev.type == EventType::StickVector &&
              event_queue_.back().type == EventType::StickVector &&
              CanCoalesceStickVectors(event_queue_.back().nx, event_queue_.back().ny, ev.nx, ev.ny)) ||
             (ev.type == EventType::ConnectionChanged &&
              event_queue_.back().type == EventType::ConnectionChanged));
        if (can_coalesce) {
            event_queue_.back() = ev;
        } else {
            if (event_queue_.size() >= kMaxQueuedEvents) {
                event_queue_.pop_front();
            }
            event_queue_.push_back(ev);
        }
    }

    if (notify_hwnd_ && notify_msg_ != 0) {
        if (!notify_posted_.exchange(true, std::memory_order_acq_rel)) {
            if (!PostMessageW(notify_hwnd_, notify_msg_, 0, 0)) {
                notify_posted_.store(false, std::memory_order_release);
            }
        }
    }
}

void GamepadEngine::UpdateConnectionState(bool connected, int active_index) {
    const bool prev_conn = connected_.exchange(connected, std::memory_order_acq_rel);
    const int prev_idx = active_index_.exchange(active_index, std::memory_order_acq_rel);
    if (prev_conn != connected || prev_idx != active_index) {
        Event ev{};
        ev.type = EventType::ConnectionChanged;
        ev.flag = connected;
        ev.int_val = active_index;
        PushEvent(ev);
    }
}

void GamepadEngine::PollThreadLoop() {
    using Clock = std::chrono::steady_clock;

    int active_idx = -1;
    bool has_scanned_once = false;
    Clock::time_point last_full_scan{};

    uint64_t seen_reset_gen = 0;
    GamepadConfig prev_cfg{};
    bool prev_active_game_mode = false;
    bool prev_wheel_open = false;
    bool has_last_packet = false;
    DWORD last_packet_number = 0;

    bool open_down = false;
    bool confirm_down = false;
    bool repeat_down = false;
    bool lt_aim_down = false;
    float last_stick_nx = 0.0f;
    float last_stick_ny = 0.0f;
    bool last_stick_was_zero = true;

    auto emit_open_edge = [&](bool down) {
        Event ev{};
        ev.type = EventType::OpenButtonEdge;
        ev.flag = down;
        PushEvent(ev);
    };
    auto emit_cancel_wheel = [&]() {
        Event ev{};
        ev.type = EventType::CancelWheel;
        PushEvent(ev);
    };
    auto emit_stick = [&](float nx, float ny) {
        Event ev{};
        ev.type = EventType::StickVector;
        ev.nx = nx;
        ev.ny = ny;
        PushEvent(ev);
    };
    auto emit_confirm = [&]() {
        Event ev{};
        ev.type = EventType::ConfirmButton;
        PushEvent(ev);
    };
    auto emit_repeat = [&]() {
        Event ev{};
        ev.type = EventType::RepeatLastButton;
        PushEvent(ev);
    };
    auto emit_lt_aim = [&](bool aiming) {
        Event ev{};
        ev.type = EventType::LtAimEdge;
        ev.flag = aiming;
        PushEvent(ev);
    };

    auto clear_transient_local = [&](bool emit_cancel, bool current_wheel_open) {
        if (emit_cancel) {
            // Emit explicit CancelWheel (never OpenButtonEdge(false)) so disconnect / slot switch /
            // config disable never commits a stratagem on the current sector!
            if (open_down || current_wheel_open) {
                open_down = false;
                emit_cancel_wheel();
            }
            if (lt_aim_down) {
                lt_aim_down = false;
                emit_lt_aim(false);
            }
            if (!last_stick_was_zero) {
                last_stick_nx = 0.0f;
                last_stick_ny = 0.0f;
                last_stick_was_zero = true;
                emit_stick(0.0f, 0.0f);
            }
        } else {
            open_down = false;
            lt_aim_down = false;
            last_stick_nx = 0.0f;
            last_stick_ny = 0.0f;
            last_stick_was_zero = true;
        }
        confirm_down = false;
        repeat_down = false;
        has_last_packet = false;
    };

    for (;;) {
        GamepadConfig cfg{};
        bool game_fg = false;
        bool wheel_open = false;
        bool settings_visible = false;
        uint64_t reset_gen = 0;
        bool stop_now = false;

        {
            std::unique_lock<std::mutex> lk(state_mtx_);
            if (!prev_active_game_mode) {
                state_cv_.wait(lk, [&]() {
                    return stop_ || (cfg_.enabled && game_fg_) || settings_visible_;
                });
            }
            stop_now = stop_;
            cfg = cfg_;
            game_fg = game_fg_;
            wheel_open = wheel_open_;
            settings_visible = settings_visible_;
            reset_gen = reset_generation_;
        }

        if (stop_now) {
            break;
        }

        if (reset_gen != seen_reset_gen) {
            seen_reset_gen = reset_gen;
            clear_transient_local(false, wheel_open);
        }

        const bool active_game_mode = (cfg.enabled && game_fg);

        if (!active_game_mode) {
            if (prev_active_game_mode) {
                // If user disabled gamepad while still in-game, cancel any open wheel & release aim cleanly.
                clear_transient_local(game_fg, wheel_open);
                prev_active_game_mode = false;
            }
            has_last_packet = false;
            prev_wheel_open = wheel_open;
            prev_cfg = cfg;
            if (!settings_visible) {
                continue;
            }
        } else {
            if (!prev_active_game_mode || cfg != prev_cfg || wheel_open != prev_wheel_open) {
                has_last_packet = false;
            }
            if (prev_active_game_mode) {
                if (cfg.open_button != prev_cfg.open_button && open_down) {
                    open_down = false;
                    emit_cancel_wheel();
                }
                if (cfg.confirm_button != prev_cfg.confirm_button) {
                    confirm_down = false;
                }
                if (cfg.repeat_last_button != prev_cfg.repeat_last_button) {
                    repeat_down = false;
                }
                const bool lt_allowed = cfg.aim_crosshair_on_lt &&
                                        cfg.open_button != GamepadButton::LT &&
                                        !(wheel_open && cfg.confirm_button == GamepadButton::LT);
                if (!lt_allowed && lt_aim_down) {
                    lt_aim_down = false;
                    emit_lt_aim(false);
                }
            }
            prev_active_game_mode = true;
            prev_wheel_open = wheel_open;
            prev_cfg = cfg;
        }

        const auto now = Clock::now();
        XInputState xstate{};
        bool got_state = false;

        if (active_idx >= 0) {
            // Connected: poll ONLY the active slot to avoid Windows XInput disconnected-slot stalls.
            if (xinput_get_state_(static_cast<DWORD>(active_idx), &xstate) == ERROR_SUCCESS) {
                got_state = true;
            } else {
                const int failed_idx = active_idx;
                active_idx = -1;

                // Re-scan remaining slots at most once per 1000 ms.
                if (!has_scanned_once || (now - last_full_scan) >= kFullScanInterval) {
                    has_scanned_once = true;
                    last_full_scan = now;
                    for (int i = 0; i < 4; ++i) {
                        if (i == failed_idx) continue;
                        if (xinput_get_state_(static_cast<DWORD>(i), &xstate) == ERROR_SUCCESS) {
                            active_idx = i;
                            got_state = true;
                            break;
                        }
                    }
                }

                if (!got_state) {
                    clear_transient_local(active_game_mode, wheel_open);
                    UpdateConnectionState(false, -1);
                } else {
                    // Active controller switched to a different slot: drop stale held states cleanly first.
                    clear_transient_local(active_game_mode, wheel_open);
                    UpdateConnectionState(true, active_idx);
                }
            }
        } else {
            // Disconnected: scan slots 0..3 at most once per 1000 ms.
            if (!has_scanned_once || (now - last_full_scan) >= kFullScanInterval) {
                has_scanned_once = true;
                last_full_scan = now;
                for (int i = 0; i < 4; ++i) {
                    if (xinput_get_state_(static_cast<DWORD>(i), &xstate) == ERROR_SUCCESS) {
                        active_idx = i;
                        got_state = true;
                        break;
                    }
                }
                if (got_state) {
                    has_last_packet = false;
                    UpdateConnectionState(true, active_idx);
                }
            }
        }

        if (active_game_mode && got_state &&
            (!has_last_packet || xstate.dwPacketNumber != last_packet_number)) {
            has_last_packet = true;
            last_packet_number = xstate.dwPacketNumber;
            const XInputGamepad& gp = xstate.Gamepad;

            // 1. Open button rising/falling edge.
            const bool open_now = EvalButtonWithHysteresis(gp, cfg.open_button, open_down);
            if (open_now != open_down) {
                open_down = open_now;
                emit_open_edge(open_now);
            }

            // 2. Stick selection vector while wheel is open or open button is held.
            if (wheel_open || open_down) {
                const int16_t raw_x = (cfg.select_stick == GamepadStick::LeftStick) ? gp.sThumbLX : gp.sThumbRX;
                const int16_t raw_y = (cfg.select_stick == GamepadStick::LeftStick) ? gp.sThumbLY : gp.sThumbRY;
                float nx = 0.0f;
                float ny = 0.0f;
                NormalizeStick(raw_x, raw_y, cfg.stick_deadzone, nx, ny);
                const bool zero_now = (nx == 0.0f && ny == 0.0f);
                if (std::fabs(nx - last_stick_nx) > kStickEmitEpsilon ||
                    std::fabs(ny - last_stick_ny) > kStickEmitEpsilon ||
                    (zero_now != last_stick_was_zero)) {
                    last_stick_nx = nx;
                    last_stick_ny = ny;
                    last_stick_was_zero = zero_now;
                    emit_stick(nx, ny);
                }
            } else {
                last_stick_nx = 0.0f;
                last_stick_ny = 0.0f;
                last_stick_was_zero = true;
            }

            // 3. Confirm button rising edge (only while wheel is open, and distinct from open_button).
            const bool confirm_now = EvalButtonWithHysteresis(gp, cfg.confirm_button, confirm_down);
            if (confirm_now && !confirm_down && cfg.confirm_button != GamepadButton::None &&
                cfg.confirm_button != cfg.open_button && wheel_open) {
                emit_confirm();
            }
            confirm_down = confirm_now;

            // 4. Repeat-last button rising edge (only while wheel is closed).
            const bool repeat_now = EvalButtonWithHysteresis(gp, cfg.repeat_last_button, repeat_down);
            if (repeat_now && !repeat_down && cfg.repeat_last_button != GamepadButton::None && !wheel_open) {
                emit_repeat();
            }
            repeat_down = repeat_now;

            // 5. LT aim crosshair rising/falling edge (suppressed when LT is open_button or active wheel confirm).
            if (cfg.aim_crosshair_on_lt && cfg.open_button != GamepadButton::LT &&
                !(wheel_open && cfg.confirm_button == GamepadButton::LT)) {
                const bool lt_now = lt_aim_down ? (gp.bLeftTrigger >= kTriggerReleaseThreshold)
                                                : (gp.bLeftTrigger >= kTriggerPressThreshold);
                if (lt_now != lt_aim_down) {
                    lt_aim_down = lt_now;
                    emit_lt_aim(lt_now);
                }
            } else if (lt_aim_down) {
                lt_aim_down = false;
                emit_lt_aim(false);
            }
        }

        // Compute adaptive sleep duration.
        std::chrono::milliseconds sleep_dur = kActivePollInterval;
        if (active_game_mode) {
            if (active_idx >= 0) {
                sleep_dur = kActivePollInterval;  // ~125 Hz
            } else {
                const auto elapsed = Clock::now() - last_full_scan;
                if (elapsed >= kFullScanInterval) {
                    sleep_dur = kMinDisconnectedSleep;
                } else {
                    const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                        kFullScanInterval - elapsed);
                    sleep_dur = std::max(kMinDisconnectedSleep, rem);
                }
            }
        } else {
            // Settings-visible probe mode (!active_game_mode && settings_visible).
            if (active_idx >= 0) {
                sleep_dur = kSettingsProbeInterval;  // 500 ms
            } else {
                const auto elapsed = Clock::now() - last_full_scan;
                if (elapsed >= kFullScanInterval) {
                    sleep_dur = kMinDisconnectedSleep;
                } else {
                    const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                        kFullScanInterval - elapsed);
                    sleep_dur = std::clamp(rem, kMinDisconnectedSleep, kSettingsProbeInterval);
                }
            }
        }

        {
            std::unique_lock<std::mutex> lk(state_mtx_);
            state_cv_.wait_for(lk, sleep_dur, [&]() {
                return stop_ ||
                       cfg_ != cfg ||
                       game_fg_ != game_fg ||
                       wheel_open_ != wheel_open ||
                       settings_visible_ != settings_visible ||
                       reset_generation_ != seen_reset_gen;
            });
        }
    }
}

}  // namespace hd2
