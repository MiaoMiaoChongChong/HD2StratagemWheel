#include "input_engine.hpp"

#include <mmsystem.h>

#include <chrono>
#include <cwctype>

namespace hd2 {

namespace {

constexpr wchar_t kInputMsgClass[] = L"HD2StratagemInputMsgWnd";
constexpr UINT kWmOpenKey = WM_APP + 10;
constexpr UINT kWmWheelConfirm = WM_APP + 11;
constexpr UINT kWmCustomSlot = WM_APP + 12;
constexpr UINT kWmLoadoutScan = WM_APP + 13;

struct HighResTimerScope {
    bool active = false;
    HighResTimerScope() { active = (timeBeginPeriod(1) == TIMERR_NOERROR); }
    ~HighResTimerScope() {
        if (active) timeEndPeriod(1);
    }
    HighResTimerScope(const HighResTimerScope&) = delete;
    HighResTimerScope& operator=(const HighResTimerScope&) = delete;
};

HANDLE CreateHighResWaitTimer() {
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
    constexpr DWORD kHighResFlag = 0x00000002;
#else
    constexpr DWORD kHighResFlag = CREATE_WAITABLE_TIMER_HIGH_RESOLUTION;
#endif
    HANDLE h = CreateWaitableTimerExW(nullptr, nullptr, kHighResFlag, TIMER_MODIFY_STATE | SYNCHRONIZE);
    return h;
}

void PreciseWaitMs(HANDLE timer, int ms) {
    if (ms <= 0) return;
    if (timer) {
        LARGE_INTEGER due{};
        due.QuadPart = -static_cast<LONGLONG>(ms) * 10000LL;
        if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
            WaitForSingleObject(timer, static_cast<DWORD>(ms + 50));
            return;
        }
    }
    Sleep(static_cast<DWORD>(ms));
}

std::wstring BasenameLower(std::wstring_view full_path) {
    const size_t slash = full_path.find_last_of(L"\\/");
    std::wstring base(slash == std::wstring_view::npos ? full_path : full_path.substr(slash + 1));
    for (wchar_t& c : base) c = static_cast<wchar_t>(std::towlower(c));
    return base;
}

}  // namespace

InputEngine::~InputEngine() {
    Shutdown();
}

bool InputEngine::Initialize(HINSTANCE hinst, InputCallbacks cb, std::string& err_out) {
    hinst_ = hinst;
    cb_ = std::move(cb);
    g_self_ = this;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &InputEngine::MsgWndProc;
    wc.hInstance = hinst_;
    wc.lpszClassName = kInputMsgClass;
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        err_out = "RegisterClassExW for input message window failed";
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

    mouse_hook_ = SetWindowsHookExW(WH_MOUSE_LL, &InputEngine::LowLevelMouseProc, hinst_, 0);
    if (!mouse_hook_) {
        err_out = "SetWindowsHookExW(WH_MOUSE_LL) failed, gle=" + std::to_string(GetLastError());
        Shutdown();
        return false;
    }

    kbd_hook_ = SetWindowsHookExW(WH_KEYBOARD_LL, &InputEngine::LowLevelKeyboardProc, hinst_, 0);
    if (!kbd_hook_) {
        err_out = "SetWindowsHookExW(WH_KEYBOARD_LL) failed, gle=" + std::to_string(GetLastError());
        Shutdown();
        return false;
    }

    worker_stop_.store(false, std::memory_order_release);
    worker_thread_ = std::thread(&InputEngine::WorkerLoop, this);
    return true;
}

void InputEngine::Shutdown() {
    SetWheelConfirmGate(false, TriggerMode::ReleaseOpenKey, 0, 0);

    worker_stop_.store(true, std::memory_order_release);
    job_cv_.notify_all();
    if (worker_thread_.joinable()) {
        worker_thread_.join();
    }

    if (kbd_hook_) {
        UnhookWindowsHookEx(kbd_hook_);
        kbd_hook_ = nullptr;
    }
    if (mouse_hook_) {
        UnhookWindowsHookEx(mouse_hook_);
        mouse_hook_ = nullptr;
    }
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
    if (g_self_ == this) g_self_ = nullptr;
}

void InputEngine::ApplyConfig(const AppConfig& cfg) {
    open_key_vk_.store(cfg.open_key_vk ? cfg.open_key_vk : VK_LCONTROL, std::memory_order_relaxed);
    open_key_down_.store(false, std::memory_order_relaxed);
    loadout_scan_vk_.store(cfg.loadout_scan_hotkey_vk, std::memory_order_relaxed);
    for (size_t i = 0; i < 6; ++i) {
        const UINT vk = cfg.custom_slots[i].hotkey_enabled ? cfg.custom_slots[i].hotkey_vk : 0;
        custom_slot_vks_[i].store(vk, std::memory_order_relaxed);
        custom_slot_down_[i].store(false, std::memory_order_relaxed);
    }
}

void InputEngine::SetWheelConfirmGate(bool active, TriggerMode mode, UINT custom_vk, uint64_t max_duration_ms) {
    if (active) {
        const uint64_t clamped = std::min<uint64_t>(max_duration_ms, 15000);
        wheel_gate_deadline_ms_.store(GetTickCount64() + clamped, std::memory_order_release);
    } else {
        wheel_gate_deadline_ms_.store(0, std::memory_order_release);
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
    InputEngine* self = g_self_;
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
    InputEngine* self = g_self_;
    if (code == HC_ACTION && self && lp != 0) {
        const auto* info = reinterpret_cast<const MSLLHOOKSTRUCT*>(lp);
        if ((info->flags & LLMHF_INJECTED) == 0 && self->msg_hwnd_) {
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
                // 1. Surgical swallow ONLY for the configured confirm mouse button while wheel is open!
                if (self->wheel_gate_active_.load(std::memory_order_acquire) &&
                    GetTickCount64() < self->wheel_gate_deadline_ms_.load(std::memory_order_acquire)) {
                    const auto tm = static_cast<TriggerMode>(self->wheel_trigger_mode_.load(std::memory_order_relaxed));
                    const bool is_confirm_btn =
                        (tm == TriggerMode::MouseLeft && btn_vk == VK_LBUTTON) ||
                        (tm == TriggerMode::MouseRight && btn_vk == VK_RBUTTON) ||
                        (tm == TriggerMode::MouseMiddle && btn_vk == VK_MBUTTON) ||
                        (tm == TriggerMode::MouseX1 && btn_vk == VK_XBUTTON1) ||
                        (tm == TriggerMode::MouseX2 && btn_vk == VK_XBUTTON2);
                    if (is_confirm_btn) {
                        PostMessageW(self->msg_hwnd_, kWmWheelConfirm, 0, 0);
                        return 1;  // Swallow click so it doesn't fire weapon / ADS
                    }
                } else {
                    // 2. Check custom slot hotkeys bound to mouse side/middle buttons (never swallow)
                    for (size_t i = 0; i < 6; ++i) {
                        if (self->custom_slot_vks_[i].load(std::memory_order_relaxed) == btn_vk) {
                            PostMessageW(self->msg_hwnd_, kWmCustomSlot, static_cast<WPARAM>(i), 0);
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
    InputEngine* self = g_self_;
    if (code == HC_ACTION && self && lp != 0) {
        const auto* info = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lp);
        if ((info->flags & LLKHF_INJECTED) == 0 && self->msg_hwnd_) {
            const bool is_down = (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN);
            const bool is_up = (wp == WM_KEYUP || wp == WM_SYSKEYUP);
            const UINT vk = info->vkCode;

            // Open-wheel key (e.g. Left Ctrl) — NEVER swallow so game opens/closes its own stratagem list naturally!
            if (vk == self->open_key_vk_.load(std::memory_order_relaxed)) {
                if (is_down && !self->open_key_down_.exchange(true, std::memory_order_acq_rel)) {
                    PostMessageW(self->msg_hwnd_, kWmOpenKey, 1, 0);
                } else if (is_up && self->open_key_down_.exchange(false, std::memory_order_acq_rel)) {
                    PostMessageW(self->msg_hwnd_, kWmOpenKey, 0, 0);
                }
            } else if (is_down &&
                       self->wheel_gate_active_.load(std::memory_order_acquire) &&
                       GetTickCount64() < self->wheel_gate_deadline_ms_.load(std::memory_order_acquire) &&
                       static_cast<TriggerMode>(self->wheel_trigger_mode_.load(std::memory_order_relaxed)) == TriggerMode::CustomKey &&
                       vk == self->wheel_custom_vk_.load(std::memory_order_relaxed) && vk != 0) {
                PostMessageW(self->msg_hwnd_, kWmWheelConfirm, 0, 0);
                // Don't swallow movement keys; swallow only dedicated non-WASD confirm keys if desired -> safe to observe only.
            } else {
                // Loadout scan hotkey (default F8)
                const UINT scan_vk = self->loadout_scan_vk_.load(std::memory_order_relaxed);
                if (scan_vk != 0 && vk == scan_vk) {
                    if (is_down && !self->loadout_key_down_.exchange(true, std::memory_order_acq_rel)) {
                        PostMessageW(self->msg_hwnd_, kWmLoadoutScan, 0, 0);
                    } else if (is_up) {
                        self->loadout_key_down_.store(false, std::memory_order_release);
                    }
                }
                // 6 custom slot direct hotkeys (observe only, never swallow movement!)
                for (size_t i = 0; i < 6; ++i) {
                    const UINT cvk = self->custom_slot_vks_[i].load(std::memory_order_relaxed);
                    if (cvk != 0 && vk == cvk) {
                        if (is_down && !self->custom_slot_down_[i].exchange(true, std::memory_order_acq_rel)) {
                            PostMessageW(self->msg_hwnd_, kWmCustomSlot, static_cast<WPARAM>(i), 0);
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
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    HANDLE wait_timer = CreateHighResWaitTimer();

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

        HighResTimerScope hi_res;
        const auto t0 = std::chrono::steady_clock::now();
        const HardwareScanKey open_hk = VkToHardwareScanKey(job.open_key_vk);
        const HardwareScanKey dir_hks[4] = {
            VkToHardwareScanKey(job.dir_up_vk),
            VkToHardwareScanKey(job.dir_down_vk),
            VkToHardwareScanKey(job.dir_left_vk),
            VkToHardwareScanKey(job.dir_right_vk),
        };

        bool ok = true;
        DWORD gle = 0;
        bool open_key_pressed_by_us = false;

        auto ensure_release = [&]() {
            if (open_key_pressed_by_us) {
                DWORD ignored = 0;
                SendHardwareKey(open_hk, true, ignored);
                open_key_pressed_by_us = false;
            }
        };

        if (job.open_action == MacroOpenAction::HoldOpenKeyDuring) {
            PreciseWaitMs(wait_timer, job.post_open_delay_ms);
            if (SendHardwareKey(open_hk, false, gle)) {
                open_key_pressed_by_us = true;
                PreciseWaitMs(wait_timer, job.post_open_delay_ms);
            } else {
                ok = false;
            }
        } else if (job.open_action == MacroOpenAction::TapToggleOpenKey) {
            PreciseWaitMs(wait_timer, job.post_open_delay_ms);
            if (SendHardwareKey(open_hk, false, gle)) {
                PreciseWaitMs(wait_timer, job.key_hold_ms);
                SendHardwareKey(open_hk, true, gle);
                PreciseWaitMs(wait_timer, job.post_open_delay_ms);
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
                const HardwareScanKey& hk = dir_hks[static_cast<size_t>(job.code[i])];
                if (!SendHardwareKey(hk, false, gle)) {
                    ok = false;
                    break;
                }
                PreciseWaitMs(wait_timer, job.key_hold_ms);
                if (!SendHardwareKey(hk, true, gle)) {
                    ok = false;
                    break;
                }
                if (i + 1 < job.code.size()) {
                    PreciseWaitMs(wait_timer, job.key_gap_ms);
                }
            }
        }

        if (open_key_pressed_by_us) {
            PreciseWaitMs(wait_timer, job.key_gap_ms);
            ensure_release();
        }

        const double ms = std::chrono::duration<double, std::milli>(
                              std::chrono::steady_clock::now() - t0).count();
        if (cb_.on_macro_done) {
            std::string info = job.label + " [" + CodeToString(job.code) + "] " +
                               (ok ? "OK" : ("FAIL gle=" + std::to_string(gle))) +
                               " (" + std::to_string(static_cast<int>(ms)) + "ms)";
            cb_.on_macro_done(ok, info);
        }
    }

    if (wait_timer) CloseHandle(wait_timer);
}

bool InputEngine::IsForegroundHelldivers2(HWND* out_hwnd, std::wstring* out_exe_name) {
    HWND fg = GetForegroundWindow();
    if (out_hwnd) *out_hwnd = fg;
    if (out_exe_name) out_exe_name->clear();
    if (!fg || IsIconic(fg)) return false;

    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    if (pid == 0) return false;

    // Cache foreground (HWND, PID) -> process name so 62.5Hz timer ticks do NOT spam
    // OpenProcess() against EAC-protected helldivers2.exe while focus stays unchanged.
    struct FgCache {
        std::mutex mtx;
        HWND hwnd = nullptr;
        DWORD pid = 0;
        std::wstring exe_name;
        bool is_hd2 = false;
    };
    static FgCache cache;

    {
        std::lock_guard<std::mutex> lk(cache.mtx);
        if (cache.hwnd == fg && cache.pid == pid && !cache.exe_name.empty()) {
            if (out_exe_name) *out_exe_name = cache.exe_name;
            return cache.is_hd2;
        }
    }

    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) return false;

    wchar_t path_buf[MAX_PATH * 2]{};
    DWORD len = _countof(path_buf);
    const BOOL ok = QueryFullProcessImageNameW(proc, 0, path_buf, &len);
    CloseHandle(proc);
    if (!ok || len == 0) return false;

    const std::wstring exe = BasenameLower(std::wstring_view(path_buf, len));
    const bool is_hd2 = (exe == L"helldivers2.exe");
    {
        std::lock_guard<std::mutex> lk(cache.mtx);
        cache.hwnd = fg;
        cache.pid = pid;
        cache.exe_name = exe;
        cache.is_hd2 = is_hd2;
    }
    if (out_exe_name) *out_exe_name = exe;
    return is_hd2;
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
