#include "input_engine.hpp"

#include "debug_log.hpp"

#include <chrono>
#include <cwctype>

namespace hd2 {

namespace {

constexpr wchar_t kInputMsgClass[] = L"HD2StratagemInputMsgWnd";
constexpr UINT kWmOpenKey = WM_APP + 10;
constexpr UINT kWmWheelConfirm = WM_APP + 11;
constexpr UINT kWmCustomSlot = WM_APP + 12;
constexpr UINT kWmLoadoutScan = WM_APP + 13;

std::wstring BasenameLower(std::wstring_view full_path) {
    const size_t slash = full_path.find_last_of(L"\\/");
    std::wstring base(slash == std::wstring_view::npos ? full_path : full_path.substr(slash + 1));
    for (wchar_t& c : base) c = static_cast<wchar_t>(std::towlower(c));
    return base;
}

bool IsKeyPhysicallyDown(UINT vk) {
    if (vk == 0) return false;
    return (GetAsyncKeyState(static_cast<int>(vk)) & 0x8000) != 0;
}

}  // namespace

InputEngine::~InputEngine() {
    Shutdown();
}

bool InputEngine::Initialize(HINSTANCE hinst, InputCallbacks cb, std::string& err_out) {
    Shutdown();

    hinst_ = hinst;
    cb_ = std::move(cb);
    g_self_.store(this, std::memory_order_release);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &InputEngine::MsgWndProc;
    wc.hInstance = hinst_;
    wc.lpszClassName = kInputMsgClass;
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        err_out = "RegisterClassExW for input message window failed";
        Shutdown();
        return false;
    }
    class_registered_ = true;

    msg_hwnd_ = CreateWindowExW(0, kInputMsgClass, L"HD2InputMsg", 0, 0, 0, 0, 0,
                                HWND_MESSAGE, nullptr, hinst_, nullptr);
    if (!msg_hwnd_) {
        err_out = "CreateWindowExW HWND_MESSAGE failed";
        Shutdown();
        return false;
    }
    post_hwnd_.store(msg_hwnd_, std::memory_order_release);

    RAWINPUTDEVICE rid{};
    rid.usUsagePage = 0x01;
    rid.usUsage = 0x02;
    rid.dwFlags = RIDEV_INPUTSINK;
    rid.hwndTarget = msg_hwnd_;
    if (!RegisterRawInputDevices(&rid, 1, sizeof(rid))) {
        err_out = "RegisterRawInputDevices failed, gle=" + std::to_string(GetLastError());
        Shutdown();
        return false;
    }

    {
        std::lock_guard<std::mutex> lk(hook_init_mtx_);
        hook_init_done_ = false;
        hook_init_ok_ = false;
        hook_init_err_.clear();
    }
    hook_tid_.store(0, std::memory_order_release);
    hook_thread_ = std::thread(&InputEngine::HookThreadLoop, this);

    {
        std::unique_lock<std::mutex> lk(hook_init_mtx_);
        hook_init_cv_.wait(lk, [&]() { return hook_init_done_; });
        if (!hook_init_ok_) {
            err_out = hook_init_err_;
            lk.unlock();
            Shutdown();
            return false;
        }
    }

    worker_stop_.store(false, std::memory_order_release);
    worker_thread_ = std::thread(&InputEngine::WorkerLoop, this);
    HD2_DLOG("INPUT", "InputEngine initialized (dedicated hook thread tid=" +
                          std::to_string(hook_tid_.load(std::memory_order_relaxed)) + ")");
    return true;
}

void InputEngine::HookThreadLoop() {
    // Force creation of this thread's Win32 message queue before exposing hook_tid_.
    MSG tmp{};
    PeekMessageW(&tmp, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
    hook_tid_.store(GetCurrentThreadId(), std::memory_order_release);

    HHOOK mouse_hook = SetWindowsHookExW(WH_MOUSE_LL, &InputEngine::LowLevelMouseProc, hinst_, 0);
    HHOOK kbd_hook = nullptr;
    std::string init_err;
    if (!mouse_hook) {
        init_err = "SetWindowsHookExW(WH_MOUSE_LL) failed, gle=" + std::to_string(GetLastError());
    } else {
        kbd_hook = SetWindowsHookExW(WH_KEYBOARD_LL, &InputEngine::LowLevelKeyboardProc, hinst_, 0);
        if (!kbd_hook) {
            init_err = "SetWindowsHookExW(WH_KEYBOARD_LL) failed, gle=" + std::to_string(GetLastError());
            UnhookWindowsHookEx(mouse_hook);
            mouse_hook = nullptr;
        }
    }

    const bool ok = (mouse_hook != nullptr && kbd_hook != nullptr);
    {
        std::lock_guard<std::mutex> lk(hook_init_mtx_);
        hook_init_ok_ = ok;
        hook_init_err_ = init_err;
        hook_init_done_ = true;
    }
    hook_init_cv_.notify_one();

    if (!ok) {
        hook_tid_.store(0, std::memory_order_release);
        return;
    }

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (kbd_hook) UnhookWindowsHookEx(kbd_hook);
    if (mouse_hook) UnhookWindowsHookEx(mouse_hook);
    hook_tid_.store(0, std::memory_order_release);
}

void InputEngine::Shutdown() {
    SetWheelConfirmGate(false, TriggerMode::ReleaseOpenKey, 0, 0);
    swallowed_mouse_vk_.store(0, std::memory_order_release);
    post_hwnd_.store(nullptr, std::memory_order_release);

    // 1. Unhook LL keyboard/mouse FIRST by terminating the dedicated hook thread immediately.
    if (hook_thread_.joinable()) {
        const DWORD tid = hook_tid_.load(std::memory_order_acquire);
        if (tid != 0) {
            PostThreadMessageW(tid, WM_QUIT, 0, 0);
        }
        hook_thread_.join();
    }

    // 2. Wake & join macro worker thread (interruptible wait, exits immediately).
    worker_stop_.store(true, std::memory_order_release);
    job_cv_.notify_all();
    if (worker_thread_.joinable()) {
        worker_thread_.join();
    }

    // 3. Tear down RawInput + message window.
    if (msg_hwnd_) {
        RAWINPUTDEVICE rid{};
        rid.usUsagePage = 0x01;
        rid.usUsage = 0x02;
        rid.dwFlags = RIDEV_REMOVE;
        RegisterRawInputDevices(&rid, 1, sizeof(rid));
        DestroyWindow(msg_hwnd_);
        msg_hwnd_ = nullptr;
    }
    if (class_registered_ && hinst_) {
        UnregisterClassW(kInputMsgClass, hinst_);
        class_registered_ = false;
    }
    InputEngine* expected = this;
    g_self_.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
}

void InputEngine::ApplyConfig(const AppConfig& cfg) {
    open_key_vk_.store(cfg.open_key_vk ? cfg.open_key_vk : VK_LCONTROL, std::memory_order_relaxed);
    open_key_down_.store(false, std::memory_order_relaxed);
    custom_confirm_down_.store(false, std::memory_order_relaxed);
    loadout_scan_vk_.store(cfg.loadout_scan_hotkey_vk, std::memory_order_relaxed);
    loadout_key_down_.store(false, std::memory_order_relaxed);
    for (size_t i = 0; i < 6; ++i) {
        const UINT vk = cfg.custom_slots[i].hotkey_enabled ? cfg.custom_slots[i].hotkey_vk : 0;
        custom_slot_vks_[i].store(vk, std::memory_order_relaxed);
        custom_slot_down_[i].store(false, std::memory_order_relaxed);
    }
}

void InputEngine::SyncStuckKeyStates() {
    if (open_key_down_.load(std::memory_order_relaxed) &&
        !IsKeyPhysicallyDown(open_key_vk_.load(std::memory_order_relaxed))) {
        open_key_down_.store(false, std::memory_order_release);
        HD2_DLOG("INPUT", "Recovered stuck open_key_down_ latch");
    }
    if (custom_confirm_down_.load(std::memory_order_relaxed) &&
        !IsKeyPhysicallyDown(wheel_custom_vk_.load(std::memory_order_relaxed))) {
        custom_confirm_down_.store(false, std::memory_order_release);
    }
    if (loadout_key_down_.load(std::memory_order_relaxed) &&
        !IsKeyPhysicallyDown(loadout_scan_vk_.load(std::memory_order_relaxed))) {
        loadout_key_down_.store(false, std::memory_order_release);
    }
    for (size_t i = 0; i < 6; ++i) {
        if (custom_slot_down_[i].load(std::memory_order_relaxed) &&
            !IsKeyPhysicallyDown(custom_slot_vks_[i].load(std::memory_order_relaxed))) {
            custom_slot_down_[i].store(false, std::memory_order_release);
        }
    }
}

void InputEngine::SetWheelConfirmGate(bool active, TriggerMode mode, UINT custom_vk, uint64_t max_duration_ms) {
    if (active) {
        const uint64_t clamped = std::min<uint64_t>(max_duration_ms, 15000);
        wheel_gate_deadline_ms_.store(GetTickCount64() + clamped, std::memory_order_release);
    } else {
        wheel_gate_deadline_ms_.store(0, std::memory_order_release);
        custom_confirm_down_.store(false, std::memory_order_release);
    }
    wheel_trigger_mode_.store(static_cast<int>(mode), std::memory_order_relaxed);
    wheel_custom_vk_.store(custom_vk, std::memory_order_relaxed);
    wheel_gate_active_.store(active, std::memory_order_release);
}

void InputEngine::EnqueueMacro(MacroJob job) {
    if (job.code.empty()) return;
    {
        std::lock_guard<std::mutex> lk(job_mtx_);
        // Drop stale queued jobs if user rapidly double-triggered; keep at most 1 pending job.
        while (!job_queue_.empty()) job_queue_.pop();
        job_queue_.push(std::move(job));
    }
    job_cv_.notify_one();
}

LRESULT CALLBACK InputEngine::MsgWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    InputEngine* self = g_self_.load(std::memory_order_acquire);
    switch (msg) {
        case WM_INPUT:
            if (self) self->HandleRawInput(reinterpret_cast<HRAWINPUT>(lp));
            return 0;
        case kWmOpenKey:
            if (self && self->cb_.on_open_key_edge) self->cb_.on_open_key_edge(wp != 0);
            return 0;
        case kWmWheelConfirm:
            if (self && self->cb_.on_wheel_confirm_trigger) self->cb_.on_wheel_confirm_trigger();
            return 0;
        case kWmCustomSlot:
            if (self && self->cb_.on_custom_hotkey) self->cb_.on_custom_hotkey(static_cast<int>(wp));
            return 0;
        case kWmLoadoutScan:
            if (self && self->cb_.on_loadout_scan_hotkey) self->cb_.on_loadout_scan_hotkey();
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

void InputEngine::HandleRawInput(HRAWINPUT hraw) {
    UINT size = 0;
    if (GetRawInputData(hraw, RID_INPUT, nullptr, &size, sizeof(RAWINPUTHEADER)) != 0 || size == 0 || size > 1024) {
        return;
    }
    alignas(RAWINPUT) uint8_t buf[1024];
    if (GetRawInputData(hraw, RID_INPUT, buf, &size, sizeof(RAWINPUTHEADER)) != size) return;

    const auto* raw = reinterpret_cast<const RAWINPUT*>(buf);
    if (raw->header.dwType != RIM_TYPEMOUSE) return;
    const RAWMOUSE& m = raw->data.mouse;
    if ((m.usFlags & MOUSE_MOVE_ABSOLUTE) == 0 && (m.lLastX != 0 || m.lLastY != 0)) {
        if (cb_.on_raw_mouse_delta) {
            cb_.on_raw_mouse_delta(static_cast<int>(m.lLastX), static_cast<int>(m.lLastY));
        }
    }
}

LRESULT CALLBACK InputEngine::LowLevelMouseProc(int code, WPARAM wp, LPARAM lp) {
    InputEngine* self = g_self_.load(std::memory_order_acquire);
    if (code == HC_ACTION && self && lp != 0) {
        const auto* info = reinterpret_cast<const MSLLHOOKSTRUCT*>(lp);
        HWND target_hwnd = self->post_hwnd_.load(std::memory_order_acquire);
        if ((info->flags & LLMHF_INJECTED) == 0 && target_hwnd) {
            // Pair a previously swallowed confirm mouse DOWN with its matching UP.
            UINT btn_up_vk = 0;
            if (wp == WM_LBUTTONUP) btn_up_vk = VK_LBUTTON;
            else if (wp == WM_RBUTTONUP) btn_up_vk = VK_RBUTTON;
            else if (wp == WM_MBUTTONUP) btn_up_vk = VK_MBUTTON;
            else if (wp == WM_XBUTTONUP) {
                const WORD xbtn = HIWORD(info->mouseData);
                btn_up_vk = (xbtn == XBUTTON1) ? VK_XBUTTON1 : ((xbtn == XBUTTON2) ? VK_XBUTTON2 : 0);
            }
            if (btn_up_vk != 0) {
                const UINT swallowed = self->swallowed_mouse_vk_.load(std::memory_order_acquire);
                if (swallowed == btn_up_vk) {
                    self->swallowed_mouse_vk_.store(0, std::memory_order_release);
                    if (GetTickCount64() < self->swallowed_mouse_deadline_ms_.load(std::memory_order_acquire)) {
                        return 1;
                    }
                }
            }

            // Map mouse button down events to VK for unified confirm & custom hotkey support.
            UINT btn_vk = 0;
            if (wp == WM_LBUTTONDOWN) btn_vk = VK_LBUTTON;
            else if (wp == WM_RBUTTONDOWN) btn_vk = VK_RBUTTON;
            else if (wp == WM_MBUTTONDOWN) btn_vk = VK_MBUTTON;
            else if (wp == WM_XBUTTONDOWN) {
                const WORD xbtn = HIWORD(info->mouseData);
                btn_vk = (xbtn == XBUTTON1) ? VK_XBUTTON1 : ((xbtn == XBUTTON2) ? VK_XBUTTON2 : 0);
            }

            if (btn_vk != 0) {
                const uint64_t now = GetTickCount64();
                // 1. Surgical swallow ONLY for the configured confirm mouse button while wheel is open!
                if (self->wheel_gate_active_.load(std::memory_order_acquire) &&
                    now < self->wheel_gate_deadline_ms_.load(std::memory_order_acquire)) {
                    const auto tm = static_cast<TriggerMode>(self->wheel_trigger_mode_.load(std::memory_order_relaxed));
                    const bool is_confirm_btn =
                        (tm == TriggerMode::MouseLeft && btn_vk == VK_LBUTTON) ||
                        (tm == TriggerMode::MouseRight && btn_vk == VK_RBUTTON) ||
                        (tm == TriggerMode::MouseMiddle && btn_vk == VK_MBUTTON) ||
                        (tm == TriggerMode::MouseX1 && btn_vk == VK_XBUTTON1) ||
                        (tm == TriggerMode::MouseX2 && btn_vk == VK_XBUTTON2);
                    if (is_confirm_btn) {
                        self->swallowed_mouse_deadline_ms_.store(now + 3000, std::memory_order_release);
                        self->swallowed_mouse_vk_.store(btn_vk, std::memory_order_release);
                        PostMessageW(target_hwnd, kWmWheelConfirm, 0, 0);
                        return 1;  // Swallow click so it doesn't fire weapon / ADS
                    }
                } else {
                    // 2. Check custom slot hotkeys bound to mouse side/middle buttons (never swallow)
                    for (size_t i = 0; i < 6; ++i) {
                        if (self->custom_slot_vks_[i].load(std::memory_order_relaxed) == btn_vk) {
                            PostMessageW(target_hwnd, kWmCustomSlot, static_cast<WPARAM>(i), 0);
                            break;
                        }
                    }
                }
            }
        }
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

LRESULT CALLBACK InputEngine::LowLevelKeyboardProc(int code, WPARAM wp, LPARAM lp) {
    InputEngine* self = g_self_.load(std::memory_order_acquire);
    if (code == HC_ACTION && self && lp != 0) {
        const auto* info = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lp);
        HWND target_hwnd = self->post_hwnd_.load(std::memory_order_acquire);
        if ((info->flags & LLKHF_INJECTED) == 0 && target_hwnd) {
            const bool is_down = (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN);
            const bool is_up = (wp == WM_KEYUP || wp == WM_SYSKEYUP);
            const UINT vk = info->vkCode;

            // Always release custom_confirm_down_ latch when that key comes back up.
            const UINT confirm_vk = self->wheel_custom_vk_.load(std::memory_order_relaxed);
            if (is_up && confirm_vk != 0 && vk == confirm_vk) {
                self->custom_confirm_down_.store(false, std::memory_order_release);
            }

            // Open-wheel key (e.g. Left Ctrl) — NEVER swallow so game opens/closes its own stratagem list naturally!
            if (vk == self->open_key_vk_.load(std::memory_order_relaxed)) {
                if (is_down && !self->open_key_down_.exchange(true, std::memory_order_acq_rel)) {
                    PostMessageW(target_hwnd, kWmOpenKey, 1, 0);
                } else if (is_up && self->open_key_down_.exchange(false, std::memory_order_acq_rel)) {
                    PostMessageW(target_hwnd, kWmOpenKey, 0, 0);
                }
            } else if (is_down &&
                       confirm_vk != 0 && vk == confirm_vk &&
                       self->wheel_gate_active_.load(std::memory_order_acquire) &&
                       GetTickCount64() < self->wheel_gate_deadline_ms_.load(std::memory_order_acquire) &&
                       static_cast<TriggerMode>(self->wheel_trigger_mode_.load(std::memory_order_relaxed)) == TriggerMode::CustomKey) {
                if (!self->custom_confirm_down_.exchange(true, std::memory_order_acq_rel)) {
                    PostMessageW(target_hwnd, kWmWheelConfirm, 0, 0);
                }
            } else {
                // Loadout scan hotkey (default F8)
                const UINT scan_vk = self->loadout_scan_vk_.load(std::memory_order_relaxed);
                if (scan_vk != 0 && vk == scan_vk) {
                    if (is_down && !self->loadout_key_down_.exchange(true, std::memory_order_acq_rel)) {
                        PostMessageW(target_hwnd, kWmLoadoutScan, 0, 0);
                    } else if (is_up) {
                        self->loadout_key_down_.store(false, std::memory_order_release);
                    }
                }
                // 6 custom slot direct hotkeys (observe only, never swallow movement!)
                for (size_t i = 0; i < 6; ++i) {
                    const UINT cvk = self->custom_slot_vks_[i].load(std::memory_order_relaxed);
                    if (cvk != 0 && vk == cvk) {
                        if (is_down && !self->custom_slot_down_[i].exchange(true, std::memory_order_acq_rel)) {
                            PostMessageW(target_hwnd, kWmCustomSlot, static_cast<WPARAM>(i), 0);
                        } else if (is_up) {
                            self->custom_slot_down_[i].store(false, std::memory_order_release);
                        }
                    }
                }
            }
        }
    }
    // NEVER swallow keyboard movement keys (WASD / Shift / Space / Ctrl)!
    return CallNextHookEx(nullptr, code, wp, lp);
}

bool InputEngine::SendHardwareKey(const HardwareScanKey& hk, bool key_up, DWORD& err_out) {
    if (hk.scan_code == 0) {
        err_out = ERROR_INVALID_PARAMETER;
        return false;
    }
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = 0;
    in.ki.wScan = hk.scan_code;
    in.ki.dwFlags = KEYEVENTF_SCANCODE;
    if (hk.extended) in.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
    if (key_up) in.ki.dwFlags |= KEYEVENTF_KEYUP;
    if (SendInput(1, &in, sizeof(INPUT)) != 1) {
        err_out = GetLastError();
        return false;
    }
    return true;
}

void InputEngine::WorkerLoop() {
    auto wait_ms = [&](int ms) -> bool {
        if (ms <= 0) return !worker_stop_.load(std::memory_order_acquire);
        std::unique_lock<std::mutex> lk(job_mtx_);
        return !job_cv_.wait_for(lk, std::chrono::milliseconds(ms), [&]() {
            return worker_stop_.load(std::memory_order_acquire);
        });
    };

    while (!worker_stop_.load(std::memory_order_acquire)) {
        MacroJob job;
        {
            std::unique_lock<std::mutex> lk(job_mtx_);
            job_cv_.wait(lk, [&]() {
                return worker_stop_.load(std::memory_order_acquire) || !job_queue_.empty();
            });
            if (worker_stop_.load(std::memory_order_acquire)) break;
            job = std::move(job_queue_.front());
            job_queue_.pop();
        }

        const auto t0 = std::chrono::steady_clock::now();
        const int hold_ms = std::clamp(job.key_hold_ms, 10, 250);
        const int gap_ms = std::clamp(job.key_gap_ms, 10, 250);
        const int post_open_ms = std::clamp(job.post_open_delay_ms, 10, 300);

        const HardwareScanKey open_hk = VkToHardwareScanKey(job.open_key_vk);
        const HardwareScanKey dir_hks[4] = {
            VkToHardwareScanKey(job.dir_up_vk),
            VkToHardwareScanKey(job.dir_down_vk),
            VkToHardwareScanKey(job.dir_left_vk),
            VkToHardwareScanKey(job.dir_right_vk),
        };

        auto fg_allowed = [&]() -> bool {
            return !job.require_game_fg || IsForegroundHelldivers2();
        };

        bool ok = true;
        bool aborted_focus = false;
        DWORD gle = 0;
        bool open_key_pressed_by_us = false;

        auto ensure_release = [&]() {
            if (open_key_pressed_by_us) {
                DWORD ignored = 0;
                SendHardwareKey(open_hk, true, ignored);
                open_key_pressed_by_us = false;
            }
        };

        if (!fg_allowed()) {
            ok = false;
            aborted_focus = true;
        } else if (job.open_action == MacroOpenAction::HoldOpenKeyDuring) {
            if (!wait_ms(post_open_ms) || !fg_allowed()) {
                ok = false;
                aborted_focus = !worker_stop_.load(std::memory_order_acquire);
            } else if (SendHardwareKey(open_hk, false, gle)) {
                open_key_pressed_by_us = true;
                if (!wait_ms(post_open_ms)) ok = false;
            } else {
                ok = false;
            }
        } else if (job.open_action == MacroOpenAction::TapToggleOpenKey) {
            if (!wait_ms(post_open_ms) || !fg_allowed()) {
                ok = false;
                aborted_focus = !worker_stop_.load(std::memory_order_acquire);
            } else if (SendHardwareKey(open_hk, false, gle)) {
                wait_ms(hold_ms);
                SendHardwareKey(open_hk, true, gle);
                if (!wait_ms(post_open_ms)) ok = false;
            } else {
                ok = false;
            }
        }

        if (ok) {
            for (size_t i = 0; i < job.code.size(); ++i) {
                if (worker_stop_.load(std::memory_order_acquire)) {
                    ok = false;
                    break;
                }
                if (!fg_allowed()) {
                    ok = false;
                    aborted_focus = true;
                    break;
                }
                const size_t dir_idx = static_cast<size_t>(job.code[i]);
                if (dir_idx >= 4) {
                    ok = false;
                    gle = ERROR_INVALID_DATA;
                    break;
                }
                const HardwareScanKey& hk = dir_hks[dir_idx];
                if (!SendHardwareKey(hk, false, gle)) {
                    ok = false;
                    break;
                }
                wait_ms(hold_ms);
                if (!SendHardwareKey(hk, true, gle)) {
                    ok = false;
                    break;
                }
                if (i + 1 < job.code.size()) {
                    if (!wait_ms(gap_ms)) {
                        ok = false;
                        break;
                    }
                }
            }
        }

        if (open_key_pressed_by_us) {
            if (!worker_stop_.load(std::memory_order_acquire)) {
                wait_ms(gap_ms);
            }
            ensure_release();
        }

        const double ms = std::chrono::duration<double, std::milli>(
                              std::chrono::steady_clock::now() - t0).count();
        std::string status = ok ? "OK" : (aborted_focus ? "ABORT_FOCUS_LOST" : ("FAIL gle=" + std::to_string(gle)));
        std::string info = job.label + " [" + CodeToString(job.code) + "] " + status +
                           " (" + std::to_string(static_cast<int>(ms)) + "ms)";
        HD2_DLOG("MACRO", info);
        if (cb_.on_macro_done) {
            cb_.on_macro_done(ok, info);
        }
    }
}

bool InputEngine::IsForegroundHelldivers2(HWND* out_hwnd, std::wstring* out_exe_name) {
    HWND fg = GetForegroundWindow();
    if (out_hwnd) *out_hwnd = fg;
    if (out_exe_name) out_exe_name->clear();
    if (!fg || IsIconic(fg)) return false;

    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    if (pid == 0) return false;

    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) return false;

    wchar_t path_buf[MAX_PATH * 2]{};
    DWORD len = _countof(path_buf);
    const BOOL ok = QueryFullProcessImageNameW(proc, 0, path_buf, &len);
    CloseHandle(proc);
    if (!ok || len == 0) return false;

    const std::wstring exe = BasenameLower(std::wstring_view(path_buf, len));
    if (out_exe_name) *out_exe_name = exe;
    return exe == L"helldivers2.exe";
}

bool InputEngine::IsProcessElevated() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    TOKEN_ELEVATION elev{};
    DWORD len = 0;
    const BOOL ok = GetTokenInformation(token, TokenElevation, &elev, sizeof(elev), &len);
    CloseHandle(token);
    return ok && elev.TokenIsElevated != 0;
}

}  // namespace hd2
