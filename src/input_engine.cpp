#include "input_engine.hpp"

#include <mmsystem.h>

#include <algorithm>
#include <chrono>
#include <cwctype>
#include <future>
#include <memory>

namespace hd2 {

namespace {

constexpr wchar_t kInputMsgClass[] = L"HD2StratagemInputMsgWnd";
constexpr UINT kWmOpenKey = WM_APP + 10;
constexpr UINT kWmWheelConfirm = WM_APP + 11;
constexpr UINT kWmCustomSlot = WM_APP + 12;
constexpr UINT kWmLoadoutScan = WM_APP + 13;
constexpr UINT kWmCrosshairToggle = WM_APP + 14;
constexpr UINT kWmRepeatLast = WM_APP + 15;
constexpr UINT kWmLoadoutEquip = WM_APP + 16;
constexpr UINT kWmMacroDone = WM_APP + 17;
constexpr UINT kWmPickerKey = WM_APP + 19;
constexpr UINT kWmAutoEquipUserCancel = WM_APP + 20;
constexpr UINT kWmDisruptorDeferCancel = WM_APP + 21;

constexpr uint64_t kConfirmUpSwallowTimeoutMs = 2000u;
constexpr uint64_t kLlRawConfirmDedupMs = 50u;
constexpr uint64_t kLlRawOpenDedupMs = 120u;
constexpr uint64_t kFgFailureCacheTtlMs = 500u;

struct HighResTimerScope {
    bool active = false;
    explicit HighResTimerScope(bool enable = true) {
        if (enable) active = (timeBeginPeriod(1) == TIMERR_NOERROR);
    }
    ~HighResTimerScope() {
        if (active) timeEndPeriod(1);
    }
    HighResTimerScope(const HighResTimerScope&) = delete;
    HighResTimerScope& operator=(const HighResTimerScope&) = delete;
};

HANDLE CreateHighResWaitTimer(bool& out_high_res) {
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
    constexpr DWORD kHighResFlag = 0x00000002;
#else
    constexpr DWORD kHighResFlag = CREATE_WAITABLE_TIMER_HIGH_RESOLUTION;
#endif
    HANDLE h = CreateWaitableTimerExW(nullptr, nullptr, kHighResFlag, TIMER_MODIFY_STATE | SYNCHRONIZE);
    if (h) {
        out_high_res = true;
        return h;
    }
    out_high_res = false;
    return CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_MODIFY_STATE | SYNCHRONIZE);
}

// Interruptible high-resolution wait. Returns false immediately if stop_event is signaled.
bool PreciseWaitMs(HANDLE timer, HANDLE stop_event, int ms) {
    if (stop_event && WaitForSingleObject(stop_event, 0) == WAIT_OBJECT_0) {
        return false;
    }
    if (ms <= 0) return true;
    if (timer) {
        LARGE_INTEGER due{};
        due.QuadPart = -static_cast<LONGLONG>(ms) * 10000LL;
        if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
            if (stop_event) {
                HANDLE handles[2] = {stop_event, timer};
                const DWORD res = WaitForMultipleObjects(2, handles, FALSE, static_cast<DWORD>(ms + 50));
                if (res == WAIT_OBJECT_0) {
                    CancelWaitableTimer(timer);
                    return false;
                }
                return true;
            }
            WaitForSingleObject(timer, static_cast<DWORD>(ms + 50));
            return true;
        }
    }
    if (stop_event) {
        return WaitForSingleObject(stop_event, static_cast<DWORD>(ms)) != WAIT_OBJECT_0;
    }
    Sleep(static_cast<DWORD>(ms));
    return true;
}

bool WithinMs(uint64_t now, uint64_t then, uint64_t limit_ms) noexcept {
    if (then == 0) return false;
    return (now <= then) || ((now - then) <= limit_ms);
}

bool MatchesVk(UINT hook_vk, UINT bound_vk) noexcept {
    if (bound_vk == 0 || hook_vk == 0) return false;
    if (hook_vk == bound_vk) return true;
    switch (bound_vk) {
        case VK_CONTROL: return hook_vk == VK_LCONTROL || hook_vk == VK_RCONTROL;
        case VK_SHIFT:   return hook_vk == VK_LSHIFT || hook_vk == VK_RSHIFT;
        case VK_MENU:    return hook_vk == VK_LMENU || hook_vk == VK_RMENU;
        default:         return false;
    }
}

int WasdVkToIndex(UINT vk) noexcept {
    switch (vk) {
        case 'W': return 0;
        case 'A': return 1;
        case 'S': return 2;
        case 'D': return 3;
        default:  return -1;
    }
}

bool DecodeMouseButtonMsg(WPARAM wp, DWORD mouse_data, UINT& out_vk, bool& out_down, bool& out_up) noexcept {
    out_vk = 0;
    out_down = false;
    out_up = false;
    switch (wp) {
        case WM_LBUTTONDOWN: out_vk = VK_LBUTTON; out_down = true; return true;
        case WM_LBUTTONUP:   out_vk = VK_LBUTTON; out_up = true;   return true;
        case WM_RBUTTONDOWN: out_vk = VK_RBUTTON; out_down = true; return true;
        case WM_RBUTTONUP:   out_vk = VK_RBUTTON; out_up = true;   return true;
        case WM_MBUTTONDOWN: out_vk = VK_MBUTTON; out_down = true; return true;
        case WM_MBUTTONUP:   out_vk = VK_MBUTTON; out_up = true;   return true;
        case WM_XBUTTONDOWN: {
            const WORD xbtn = HIWORD(mouse_data);
            out_vk = (xbtn == XBUTTON1) ? VK_XBUTTON1 : ((xbtn == XBUTTON2) ? VK_XBUTTON2 : 0);
            out_down = (out_vk != 0);
            return out_down;
        }
        case WM_XBUTTONUP: {
            const WORD xbtn = HIWORD(mouse_data);
            out_vk = (xbtn == XBUTTON1) ? VK_XBUTTON1 : ((xbtn == XBUTTON2) ? VK_XBUTTON2 : 0);
            out_up = (out_vk != 0);
            return out_up;
        }
        default:
            return false;
    }
}

bool DecodeRawMouseOpenFlags(USHORT bf, UINT open_vk, bool& out_down, bool& out_up) noexcept {
    out_down = false;
    out_up = false;
    switch (open_vk) {
        case VK_MBUTTON:
            out_down = (bf & RI_MOUSE_MIDDLE_BUTTON_DOWN) != 0;
            out_up = (bf & RI_MOUSE_MIDDLE_BUTTON_UP) != 0;
            return out_down || out_up;
        case VK_XBUTTON1:
            out_down = (bf & RI_MOUSE_BUTTON_4_DOWN) != 0;
            out_up = (bf & RI_MOUSE_BUTTON_4_UP) != 0;
            return out_down || out_up;
        case VK_XBUTTON2:
            out_down = (bf & RI_MOUSE_BUTTON_5_DOWN) != 0;
            out_up = (bf & RI_MOUSE_BUTTON_5_UP) != 0;
            return out_down || out_up;
        default:
            return false;
    }
}

std::wstring BasenameLower(std::wstring_view full_path) {
    const size_t slash = full_path.find_last_of(L"\\/");
    std::wstring base(slash == std::wstring_view::npos ? full_path : full_path.substr(slash + 1));
    for (wchar_t& c : base) c = static_cast<wchar_t>(std::towlower(c));
    return base;
}

struct UnicodeStringNt {
    USHORT Length;
    USHORT MaximumLength;
    PWSTR Buffer;
};

struct SystemProcessIdInformationNt {
    PVOID ProcessId;
    UnicodeStringNt ImageName;
};

// Queries NT device image path by PID without OpenProcess (immune to GameGuard
// ObRegisterCallbacks and cross-elevation ERROR_ACCESS_DENIED).
bool QueryProcessImagePathNt(DWORD pid, std::wstring& out_path) {
    using NtQuerySystemInformationFn = LONG(NTAPI*)(ULONG, PVOID, ULONG, PULONG);
    static const NtQuerySystemInformationFn fn = []() -> NtQuerySystemInformationFn {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        if (!ntdll) return nullptr;
        return reinterpret_cast<NtQuerySystemInformationFn>(
            GetProcAddress(ntdll, "NtQuerySystemInformation"));
    }();
    if (!fn) return false;

    constexpr ULONG kSystemProcessIdInformation = 88;
    constexpr LONG kStatusInfoLengthMismatch = static_cast<LONG>(0xC0000004UL);

    std::wstring buf(512, L'\0');
    SystemProcessIdInformationNt info{};
    info.ProcessId = reinterpret_cast<PVOID>(static_cast<uintptr_t>(pid));
    info.ImageName.Length = 0;
    info.ImageName.MaximumLength = static_cast<USHORT>(buf.size() * sizeof(wchar_t));
    info.ImageName.Buffer = buf.data();

    LONG st = fn(kSystemProcessIdInformation, &info, static_cast<ULONG>(sizeof(info)), nullptr);
    if (st == kStatusInfoLengthMismatch && info.ImageName.MaximumLength > 0) {
        const size_t needed_chars =
            (static_cast<size_t>(info.ImageName.MaximumLength) + sizeof(wchar_t) - 1) / sizeof(wchar_t);
        if (needed_chars > 0 && needed_chars <= 32767u) {
            buf.assign(needed_chars, L'\0');
            info.ImageName.Length = 0;
            info.ImageName.MaximumLength = static_cast<USHORT>(buf.size() * sizeof(wchar_t));
            info.ImageName.Buffer = buf.data();
            st = fn(kSystemProcessIdInformation, &info, static_cast<ULONG>(sizeof(info)), nullptr);
        }
    }
    if (st >= 0 && info.ImageName.Buffer && info.ImageName.Length >= sizeof(wchar_t)) {
        const size_t char_count = std::min<size_t>(
            static_cast<size_t>(info.ImageName.Length) / sizeof(wchar_t),
            buf.size());
        if (char_count > 0) {
            out_path.assign(info.ImageName.Buffer, char_count);
            return true;
        }
    }
    return false;
}

}  // namespace

bool OpenKeyHold::Press() noexcept {
    uint64_t state = state_.load();
    for (;;) {
        const auto phase = state & kPhaseMask;
        if (phase == Down || phase == Armed || phase == MacroDown) return false;  // typematic repeat
        const auto next = (state & ~kPhaseMask) + kGenerationStep;
        if (state_.compare_exchange_weak(state, next | Down)) return true;
    }
}

uint64_t OpenKeyHold::Generation() const noexcept {
    return state_.load() & ~kPhaseMask;
}

void OpenKeyHold::Arm(uint64_t generation) noexcept {
    auto expected = generation | Down;
    state_.compare_exchange_strong(expected, generation | Armed);
}

OpenKeyHold::Release OpenKeyHold::Lift(bool defer_for_wheel) noexcept {
    uint64_t state = state_.load();
    for (;;) {
        const auto phase = state & kPhaseMask;
        if (phase != Down && phase != Armed && phase != MacroDown) return Release::NoEdge;
        const bool macro = phase == MacroDown;
        const bool wheel = phase == Armed && defer_for_wheel;
        const auto next = macro ? MacroReleased : (wheel ? WheelReleased : Idle);
        if (state_.compare_exchange_weak(state, (state & ~kPhaseMask) | next)) {
            if (macro) return Release::DeferToMacro;
            return wheel ? Release::DeferToWheel : Release::Pass;
        }
    }
}

bool OpenKeyHold::BeginSyntheticHold() noexcept {
    uint64_t state = state_.load();
    return (state & kPhaseMask) == Idle &&
           state_.compare_exchange_strong(state, (state + kGenerationStep) | WheelReleased);
}

bool OpenKeyHold::WheelHeld() const noexcept {
    return (state_.load() & kPhaseMask) == WheelReleased;
}

bool OpenKeyHold::Engaged() const noexcept {
    return (state_.load() & kPhaseMask) != Idle;
}

uint64_t OpenKeyHold::TransferToMacro(uint64_t generation) noexcept {
    uint64_t state = state_.load();
    for (;;) {
        const auto phase = state & kPhaseMask;
        if ((state & ~kPhaseMask) != generation || (phase != Armed && phase != WheelReleased)) return 0;
        const auto next = phase == Armed ? MacroDown : MacroReleased;
        if (state_.compare_exchange_weak(state, generation | next)) return generation;
    }
}

bool OpenKeyHold::Finish(uint64_t token) noexcept {
    uint64_t state = state_.load();
    for (;;) {
        const auto phase = state & kPhaseMask;
        const auto generation = state & ~kPhaseMask;
        if (token == 0) {
            if (phase != WheelReleased && phase != Armed) return false;
        } else if (generation != token || (phase != MacroDown && phase != MacroReleased)) {
            return false;
        }
        const auto next = (phase == MacroDown || phase == Armed) ? Down : Idle;
        if (state_.compare_exchange_weak(state, generation | next)) return next == Idle;
    }
}

bool OpenKeyHold::Reset() noexcept {
    const auto phase = state_.fetch_and(~kPhaseMask) & kPhaseMask;
    return phase == WheelReleased || phase == MacroReleased;
}

InputEngine::~InputEngine() {
    Shutdown();
}

bool InputEngine::Initialize(HINSTANCE hinst, InputCallbacks cb, std::string& err_out) {
    Shutdown();

    hinst_ = hinst;
    cb_ = std::move(cb);
    g_self_.store(this, std::memory_order_release);

    stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!stop_event_) {
        err_out = "CreateEventW for stop_event failed, gle=" + std::to_string(GetLastError());
        Shutdown();
        return false;
    }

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

    // Install WH_MOUSE_LL and WH_KEYBOARD_LL on a dedicated bare-GetMessageW thread
    // so main-thread UI/WebView2/D2D/disk work can never cause LowLevelHooksTimeout eviction.
    struct HookInitResult {
        bool ok = false;
        std::string error;
    };
    auto init_promise = std::make_shared<std::promise<HookInitResult>>();
    std::future<HookInitResult> init_future = init_promise->get_future();
    hook_tid_.store(0, std::memory_order_release);
    hook_thread_ = std::thread([this, init_promise]() {
        HookThreadLoop([&](bool ok, std::string err) {
            init_promise->set_value(HookInitResult{ok, std::move(err)});
        });
    });

    const HookInitResult hook_res = init_future.get();
    if (!hook_res.ok) {
        err_out = hook_res.error;
        Shutdown();
        return false;
    }

    worker_stop_.store(false, std::memory_order_release);
    worker_thread_ = std::thread(&InputEngine::WorkerLoop, this);
    return true;
}

void InputEngine::HookThreadLoop(const std::function<void(bool ok, std::string err)>& on_ready) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

    // Ensure this thread's message queue exists BEFORE exposing hook_tid_ and signaling ready,
    // so PostThreadMessageW(hook_tid_, WM_QUIT, 0, 0) in Shutdown() always succeeds.
    MSG dummy{};
    PeekMessageW(&dummy, nullptr, 0, 0, PM_NOREMOVE);

    HHOOK mouse_hook = SetWindowsHookExW(WH_MOUSE_LL, &InputEngine::LowLevelMouseProc, hinst_, 0);
    if (!mouse_hook) {
        on_ready(false, "SetWindowsHookExW(WH_MOUSE_LL) failed, gle=" + std::to_string(GetLastError()));
        return;
    }

    HHOOK kbd_hook = SetWindowsHookExW(WH_KEYBOARD_LL, &InputEngine::LowLevelKeyboardProc, hinst_, 0);
    if (!kbd_hook) {
        const DWORD gle = GetLastError();
        UnhookWindowsHookEx(mouse_hook);
        on_ready(false, "SetWindowsHookExW(WH_KEYBOARD_LL) failed, gle=" + std::to_string(gle));
        return;
    }

    hook_tid_.store(GetCurrentThreadId(), std::memory_order_release);
    on_ready(true, {});

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        DispatchMessageW(&msg);
    }

    UnhookWindowsHookEx(kbd_hook);
    UnhookWindowsHookEx(mouse_hook);
    hook_tid_.store(0, std::memory_order_release);
}

void InputEngine::Shutdown() {
    SetWheelConfirmGate(false, TriggerMode::ReleaseOpenKey, 0, 0);
    SetLoadoutPickerGate(false, 0);
    SetAutoEquipCancelGate(false, 0, 0);
    SetDisruptorCancelGate(false, false, 0);
    wheel_hold_deadline_ms_.store(0);

    // 1. Stop & join the dedicated hook thread FIRST so both LL hooks are unhooked cleanly
    //    before tearing down worker state or destroying msg_hwnd_.
    const DWORD tid = hook_tid_.exchange(0, std::memory_order_acq_rel);
    if (hook_thread_.joinable()) {
        if (tid != 0) {
            PostThreadMessageW(tid, WM_QUIT, 0, 0);
        }
        hook_thread_.join();
    }

    // 2. Wake & join the macro worker thread immediately (stop_event_ interrupts PreciseWaitMs).
    worker_stop_.store(true, std::memory_order_release);
    if (stop_event_) {
        SetEvent(stop_event_);
    }
    job_cv_.notify_all();
    if (worker_thread_.joinable()) {
        worker_thread_.join();
    }

    swallowed_custom_confirm_vk_.store(0, std::memory_order_release);
    swallowed_custom_confirm_tick_ms_.store(0, std::memory_order_release);
    swallowed_mouse_confirm_btn_.store(0, std::memory_order_release);
    swallowed_mouse_confirm_tick_ms_.store(0, std::memory_order_release);
    last_ll_confirm_tick_ms_.store(0, std::memory_order_release);
    last_ll_mouse_open_tick_ms_.store(0, std::memory_order_release);
    last_ll_disruptor_cancel_tick_ms_.store(0, std::memory_order_release);
    swallowed_disruptor_esc_up_.store(false, std::memory_order_release);
    swallowed_disruptor_esc_tick_ms_.store(0, std::memory_order_release);
    last_confirmed_gen_ = 0;
    ResetTransientKeyStates();

    if (stop_event_) {
        CloseHandle(stop_event_);
        stop_event_ = nullptr;
    }

    {
        std::lock_guard<std::mutex> lk(job_mtx_);
        while (!job_queue_.empty()) job_queue_.pop();
    }
    {
        std::lock_guard<std::mutex> lk(done_mtx_);
        while (!done_queue_.empty()) done_queue_.pop();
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
    InputEngine* expected = this;
    g_self_.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
}

void InputEngine::ApplyConfig(const AppConfig& cfg) {
    // Only reset a *_key_down_ flag when its bound VK actually changed, so saving config
    // or toggling crosshair while holding a key never clobbers its held edge state.
    const UINT next_open_vk =
        (cfg.open_key_vk != 0 && cfg.open_key_vk != VK_LBUTTON && cfg.open_key_vk != VK_RBUTTON)
            ? cfg.open_key_vk
            : VK_LCONTROL;
    if (open_key_vk_.load() != next_open_vk) {
        ResetOpenKey();
        open_key_vk_.store(next_open_vk);
        last_ll_mouse_open_tick_ms_.store(0, std::memory_order_release);
    }
    if (loadout_scan_vk_.exchange(cfg.loadout_scan_hotkey_vk, std::memory_order_acq_rel) != cfg.loadout_scan_hotkey_vk) {
        loadout_key_down_.store(false, std::memory_order_release);
    }
    if (loadout_equip_vk_.exchange(cfg.loadout_equip_hotkey_vk, std::memory_order_acq_rel) != cfg.loadout_equip_hotkey_vk) {
        loadout_equip_down_.store(false, std::memory_order_release);
    }
    if (crosshair_toggle_vk_.exchange(cfg.crosshair.toggle_hotkey_vk, std::memory_order_acq_rel) != cfg.crosshair.toggle_hotkey_vk) {
        crosshair_key_down_.store(false, std::memory_order_release);
    }
    if (repeat_last_vk_.exchange(cfg.repeat_last_hotkey_vk, std::memory_order_acq_rel) != cfg.repeat_last_hotkey_vk) {
        repeat_key_down_.store(false, std::memory_order_release);
    }
    crosshair_observe_aim_.store(
        cfg.crosshair.enabled && cfg.crosshair.display_mode == CrosshairDisplayMode::AimOnly,
        std::memory_order_release);
    crosshair_hide_on_mmb_.store(cfg.crosshair.hide_on_mmb_ads, std::memory_order_relaxed);
    for (size_t i = 0; i < 6; ++i) {
        const UINT vk = cfg.custom_slots[i].hotkey_enabled ? cfg.custom_slots[i].hotkey_vk : 0;
        if (custom_slot_vks_[i].exchange(vk, std::memory_order_acq_rel) != vk) {
            custom_slot_down_[i].store(false, std::memory_order_release);
        }
    }
}

void InputEngine::ResetTransientKeyStates() {
    SetDisruptorCancelGate(false, false, 0);
    ResetOpenKey();
    loadout_key_down_.store(false, std::memory_order_release);
    loadout_equip_down_.store(false, std::memory_order_release);
    crosshair_key_down_.store(false, std::memory_order_release);
    repeat_key_down_.store(false, std::memory_order_release);
    for (size_t i = 0; i < 6; ++i) {
        custom_slot_down_[i].store(false, std::memory_order_release);
    }
    for (size_t i = 0; i < 4; ++i) {
        physical_wasd_down_[i].store(false, std::memory_order_release);
    }
    swallowed_custom_confirm_vk_.store(0, std::memory_order_release);
    swallowed_picker_vk_.store(0, std::memory_order_release);
    swallowed_mouse_confirm_btn_.store(0, std::memory_order_release);
    last_ll_mouse_open_tick_ms_.store(0, std::memory_order_release);
    macro_suppress_wasd_mask_.store(0, std::memory_order_release);
    macro_suppress_deadline_ms_.store(0, std::memory_order_release);
}

void InputEngine::SetWheelConfirmGate(bool active, TriggerMode mode, UINT custom_vk, uint64_t max_duration_ms) {
    if (active) {
        const uint64_t clamped = std::min<uint64_t>(max_duration_ms, 15000);
        wheel_gate_deadline_ms_.store(GetTickCount64() + clamped, std::memory_order_release);
        if (wheel_gate_gen_.fetch_add(1, std::memory_order_acq_rel) + 1 == 0) {
            wheel_gate_gen_.fetch_add(1, std::memory_order_acq_rel);
        }
        wheel_trigger_mode_.store(static_cast<int>(mode), std::memory_order_relaxed);
        wheel_custom_vk_.store(custom_vk, std::memory_order_relaxed);
        wheel_gate_active_.store(true, std::memory_order_release);
    } else {
        wheel_gate_active_.store(false, std::memory_order_release);
        wheel_gate_deadline_ms_.store(0, std::memory_order_release);
        wheel_trigger_mode_.store(static_cast<int>(mode), std::memory_order_relaxed);
        wheel_custom_vk_.store(custom_vk, std::memory_order_relaxed);
    }
}

void InputEngine::SetLoadoutPickerGate(bool active, uint64_t max_duration_ms) {
    if (active) {
        const uint64_t clamped = std::min<uint64_t>(max_duration_ms, 25000);
        picker_gate_deadline_ms_.store(GetTickCount64() + clamped, std::memory_order_release);
        picker_gate_active_.store(true, std::memory_order_release);
    } else {
        picker_gate_active_.store(false, std::memory_order_release);
        picker_gate_deadline_ms_.store(0, std::memory_order_release);
    }
}

bool InputEngine::ShouldPreserveAutoEquipIgnoreKey(UINT ignore_vk,
                                                   bool async_key_down,
                                                   UINT swallowed_picker_vk,
                                                   uint64_t swallowed_picker_tick_ms,
                                                   uint64_t now_ms) noexcept {
    if (ignore_vk == 0) return false;
    if (async_key_down) return true;
    // Swallowed picker confirm keys (Enter/Space/1-9) never set GetAsyncKeyState's high bit,
    // so check whether the hook is still holding the paired swallowed KEYUP for this key.
    return swallowed_picker_vk != 0 &&
           MatchesVk(swallowed_picker_vk, ignore_vk) &&
           WithinMs(now_ms, swallowed_picker_tick_ms, kConfirmUpSwallowTimeoutMs);
}

void InputEngine::SetAutoEquipCancelGate(bool active, UINT ignore_vk_until_up, uint64_t max_duration_ms) {
    if (active) {
        const uint64_t now = GetTickCount64();
        UINT eff_ignore = ignore_vk_until_up;
        if (eff_ignore != 0) {
            const bool async_down = (::GetAsyncKeyState(static_cast<int>(eff_ignore)) & 0x8000) != 0;
            const UINT sw_pk = swallowed_picker_vk_.load(std::memory_order_acquire);
            const uint64_t sw_tick = swallowed_picker_tick_ms_.load(std::memory_order_acquire);
            if (!ShouldPreserveAutoEquipIgnoreKey(eff_ignore, async_down, sw_pk, sw_tick, now)) {
                eff_ignore = 0;
            }
        }
        const uint64_t clamped = std::min<uint64_t>(max_duration_ms, 120000);
        auto_equip_ignore_vk_.store(eff_ignore, std::memory_order_release);
        auto_equip_cancel_gate_deadline_ms_.store(now + clamped, std::memory_order_release);
        auto_equip_cancel_gate_active_.store(true, std::memory_order_release);
    } else {
        auto_equip_cancel_gate_active_.store(false, std::memory_order_release);
        auto_equip_cancel_gate_deadline_ms_.store(0, std::memory_order_release);
        auto_equip_ignore_vk_.store(0, std::memory_order_release);
    }
}

void InputEngine::SetWheelHoldGuard(bool active) {
    // Expire the guard if the UI stalls. Disarming must preserve a release
    // already held by the hook until the main thread handles its message.
    wheel_hold_deadline_ms_.store(active ? GetTickCount64() + 1200 : 0);
    if (active) open_hold_.Arm(wheel_press_);
}

bool InputEngine::HasHeldOpenKey() const {
    return open_hold_.WheelHeld();
}

uint64_t InputEngine::TransferWheelHoldToMacro() {
    const auto token = open_hold_.TransferToMacro(wheel_press_);
    wheel_hold_deadline_ms_.store(0);
    return token;
}

bool InputEngine::BeginSyntheticDisruptorHoldDown(UINT open_vk) {
    if (!open_hold_.BeginSyntheticHold()) return false;
    wheel_press_ = open_hold_.Generation();
    DWORD gle = 0;
    const HardwareScanKey hk =
        IsBindableMouseButtonVk(open_vk) ? HardwareScanKey{} : VkToHardwareScanKey(open_vk);
    if (SendOpenKey(open_vk, hk, false, gle)) return true;
    open_hold_.Finish(0);
    return false;
}

void InputEngine::ReleaseOpenKeyIfIdle(UINT open_vk) {
    if (open_vk == open_key_vk_.load() && open_hold_.Engaged()) return;
    DWORD ignored = 0;
    const HardwareScanKey hk =
        IsBindableMouseButtonVk(open_vk) ? HardwareScanKey{} : VkToHardwareScanKey(open_vk);
    SendOpenKey(open_vk, hk, true, ignored);
}

void InputEngine::ResetOpenKey() {
    wheel_hold_deadline_ms_.store(0);
    if (open_hold_.Reset()) ReleaseOpenKeyIfIdle(open_key_vk_.load());
}

void InputEngine::ReleaseWheelHold() {
    wheel_hold_deadline_ms_.store(0);
    if (open_hold_.Finish(0)) ReleaseOpenKeyIfIdle(open_key_vk_.load());
}

bool InputEngine::HandleOpenKeyEdge(bool down) {
    if (down) {
        if (open_hold_.Press()) {
            PostMessageW(msg_hwnd_, kWmOpenKey, 1, static_cast<LPARAM>(open_hold_.Generation()));
        }
        return false;
    }
    const bool armed = GetTickCount64() < wheel_hold_deadline_ms_.exchange(0);
    const auto release = open_hold_.Lift(armed);
    if (release == OpenKeyHold::Release::NoEdge) return false;
    if (release == OpenKeyHold::Release::DeferToMacro) return true;
    if (!PostMessageW(msg_hwnd_, kWmOpenKey, 0, 0)) {
        open_hold_.Finish(0);
        return false;
    }
    return release == OpenKeyHold::Release::DeferToWheel;
}

void InputEngine::SetDisruptorCancelGate(bool active, bool allow_rmb, uint64_t max_duration_ms) {
    if (active) {
        const uint64_t clamped = std::min<uint64_t>(max_duration_ms, 5000u);
        disruptor_cancel_allow_rmb_.store(allow_rmb, std::memory_order_release);
        disruptor_cancel_gate_deadline_ms_.store(GetTickCount64() + clamped, std::memory_order_release);
        disruptor_cancel_gate_active_.store(true, std::memory_order_release);
    } else {
        disruptor_cancel_gate_active_.store(false, std::memory_order_release);
        disruptor_cancel_allow_rmb_.store(false, std::memory_order_release);
        disruptor_cancel_gate_deadline_ms_.store(0, std::memory_order_release);
    }
}

bool InputEngine::ShouldAcceptMacroJob(const MacroJob& job) noexcept {
    if (!job.code.empty()) return true;
    // Allow code-less ToggleCancelClose tap so cancelling in Toggle mode closes the in-game list in sync.
    return job.open_action == MacroOpenAction::TapToggleOpenKey;
}

void InputEngine::EnqueueMacro(MacroJob job) {
    if (!ShouldAcceptMacroJob(job)) return;
    job.queued_tick = GetTickCount64();
    MacroJob dropped;
    {
        std::lock_guard<std::mutex> lk(job_mtx_);
        // Keep only the latest pending call. The running job owns its own hold token.
        if (!job_queue_.empty()) {
            dropped = std::move(job_queue_.front());
            job_queue_.pop();
        }
        job_queue_.push(std::move(job));
    }
    if (dropped.hold_token && open_hold_.Finish(dropped.hold_token)) {
        ReleaseOpenKeyIfIdle(dropped.open_key_vk);
    }
    if (dropped.queued_tick && cb_.on_macro_done) {
        MacroResult result;
        result.error_code = ERROR_CANCELLED;
        result.info = dropped.label + " ABORT(superseded) session=" + std::to_string(dropped.wheel_session) +
                      " call=" + std::to_string(dropped.call_id);
        result.finished_tick = GetTickCount64();
        result.job = std::move(dropped);
        cb_.on_macro_done(result);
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
            if (self && self->cb_.on_open_key_edge) {
                if (wp) self->wheel_press_ = static_cast<uint64_t>(lp);
                self->cb_.on_open_key_edge(wp != 0);
            }
            return 0;
        case kWmWheelConfirm:
            if (self && self->cb_.on_wheel_confirm_trigger) {
                const uint32_t gen = static_cast<uint32_t>(wp);
                if (gen == 0 || gen != self->last_confirmed_gen_) {
                    if (gen != 0) self->last_confirmed_gen_ = gen;
                    self->cb_.on_wheel_confirm_trigger();
                }
            }
            return 0;
        case kWmCustomSlot:
            if (self && self->cb_.on_custom_hotkey) self->cb_.on_custom_hotkey(static_cast<int>(wp));
            return 0;
        case kWmLoadoutScan:
            if (self && self->cb_.on_loadout_scan_hotkey) self->cb_.on_loadout_scan_hotkey();
            return 0;
        case kWmLoadoutEquip:
            if (self && self->cb_.on_loadout_equip_hotkey) self->cb_.on_loadout_equip_hotkey();
            return 0;
        case kWmPickerKey:
            if (self && self->cb_.on_picker_key) self->cb_.on_picker_key(static_cast<UINT>(wp));
            return 0;
        case kWmAutoEquipUserCancel:
            if (self && self->cb_.on_auto_equip_user_cancel) {
                self->cb_.on_auto_equip_user_cancel(static_cast<AutoEquipUserCancelReason>(wp));
            }
            return 0;
        case kWmDisruptorDeferCancel:
            if (self && self->cb_.on_disruptor_defer_cancel) {
                self->cb_.on_disruptor_defer_cancel(wp != 0);
            }
            return 0;
        case kWmCrosshairToggle:
            if (self && self->cb_.on_crosshair_toggle_hotkey) self->cb_.on_crosshair_toggle_hotkey();
            return 0;
        case kWmRepeatLast:
            if (self && self->cb_.on_repeat_last_hotkey) self->cb_.on_repeat_last_hotkey();
            return 0;
        case kWmMacroDone:
            if (self) {
                std::queue<MacroResult> drained;
                {
                    std::lock_guard<std::mutex> lk(self->done_mtx_);
                    drained.swap(self->done_queue_);
                }
                while (!drained.empty()) {
                    if (self->cb_.on_macro_done) self->cb_.on_macro_done(drained.front());
                    drained.pop();
                }
            }
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

void InputEngine::HandleRawInput(HRAWINPUT hraw) {
    alignas(RAWINPUT) uint8_t buf[1024];
    UINT size = sizeof(buf);
    const UINT got = GetRawInputData(hraw, RID_INPUT, buf, &size, sizeof(RAWINPUTHEADER));
    if (got == static_cast<UINT>(-1) || got < sizeof(RAWINPUTHEADER)) {
        return;
    }

    const auto* raw = reinterpret_cast<const RAWINPUT*>(buf);
    if (raw->header.dwType != RIM_TYPEMOUSE) return;
    const RAWMOUSE& m = raw->data.mouse;

    // 1. Relative mouse deltas for radial wheel selection.
    if ((m.usFlags & MOUSE_MOVE_ABSOLUTE) == 0 && (m.lLastX != 0 || m.lLastY != 0)) {
        if (cb_.on_raw_mouse_delta) {
            cb_.on_raw_mouse_delta(static_cast<int>(m.lLastX), static_cast<int>(m.lLastY));
        }
    }

    // 2. Raw HID mouse button edges (100% reliable in Helldivers 2 / GameGuard even when WH_MOUSE_LL is filtered!).
    const USHORT bf = m.usButtonFlags;
    if (bf == 0) return;

    const uint64_t now = GetTickCount64();
    const UINT open_vk = open_key_vk_.load(std::memory_order_relaxed);
    const bool gate_active = wheel_gate_active_.load(std::memory_order_acquire) &&
                             now < wheel_gate_deadline_ms_.load(std::memory_order_acquire);
    const auto gate_tm = static_cast<TriggerMode>(wheel_trigger_mode_.load(std::memory_order_relaxed));
    const UINT gate_custom_vk = wheel_custom_vk_.load(std::memory_order_relaxed);

    const UINT recent_sw_btn = swallowed_mouse_confirm_btn_.load(std::memory_order_acquire);
    const uint64_t recent_sw_tick = swallowed_mouse_confirm_tick_ms_.load(std::memory_order_acquire);
    const bool recent_sw_fresh = (recent_sw_btn != 0) && WithinMs(now, recent_sw_tick, 100u);

    // Raw Input fallback for RMB cancel during deferred Cognitive Disruptor call (never swallowed -> instant ADS!).
    if ((bf & RI_MOUSE_RIGHT_BUTTON_DOWN) != 0 &&
        disruptor_cancel_gate_active_.load(std::memory_order_acquire) &&
        disruptor_cancel_allow_rmb_.load(std::memory_order_acquire) &&
        now < disruptor_cancel_gate_deadline_ms_.load(std::memory_order_acquire)) {
        const uint64_t ll_tick = last_ll_disruptor_cancel_tick_ms_.load(std::memory_order_acquire);
        if (!WithinMs(now, ll_tick, kLlRawConfirmDedupMs) &&
            disruptor_cancel_gate_active_.exchange(false, std::memory_order_acq_rel)) {
            if (cb_.on_disruptor_defer_cancel) {
                cb_.on_disruptor_defer_cancel(true);
            }
        }
    }

    if (crosshair_observe_aim_.load(std::memory_order_acquire) && cb_.on_aim_mouse_event) {
        if ((bf & RI_MOUSE_RIGHT_BUTTON_DOWN) != 0) {
            // Suppress AimOnly crosshair flash when RMB is being used to confirm the wheel.
            const bool suppress_rmb =
                (gate_active && MatchesMouseConfirmTrigger(gate_tm, gate_custom_vk, VK_RBUTTON)) ||
                (recent_sw_fresh && recent_sw_btn == VK_RBUTTON);
            if (!suppress_rmb) {
                cb_.on_aim_mouse_event(AimMouseEvent::RmbDown);
            }
        }
        if ((bf & RI_MOUSE_RIGHT_BUTTON_UP) != 0) {
            cb_.on_aim_mouse_event(AimMouseEvent::RmbUp);
        }
        if ((bf & RI_MOUSE_MIDDLE_BUTTON_DOWN) != 0 && crosshair_hide_on_mmb_.load(std::memory_order_relaxed)) {
            const bool suppress_mmb =
                (gate_active && MatchesMouseConfirmTrigger(gate_tm, gate_custom_vk, VK_MBUTTON)) ||
                (recent_sw_fresh && recent_sw_btn == VK_MBUTTON) ||
                (open_vk == VK_MBUTTON);
            if (!suppress_mmb) {
                cb_.on_aim_mouse_event(AimMouseEvent::MmbDown);
            }
        }
    }

    // Raw Input fallback for open_key_vk bound to MMB / X1 / X2 if GameGuard ever filters WH_MOUSE_LL.
    // Ignore SendInput-injected mouse packets (hDevice == nullptr) and yield whenever WH_MOUSE_LL recently fired.
    if (IsBindableMouseButtonVk(open_vk) && raw->header.hDevice != nullptr) {
        bool raw_open_down = false;
        bool raw_open_up = false;
        if (DecodeRawMouseOpenFlags(bf, open_vk, raw_open_down, raw_open_up)) {
            const uint64_t ll_open_tick = last_ll_mouse_open_tick_ms_.load(std::memory_order_acquire);
            if (!WithinMs(now, ll_open_tick, kLlRawOpenDedupMs)) {
                if (raw_open_down && open_hold_.Press()) {
                    wheel_press_ = open_hold_.Generation();
                    if (cb_.on_open_key_edge) cb_.on_open_key_edge(true);
                }
                // Raw input observes an UP that already reached the game.
                if (raw_open_up && open_hold_.Lift(false) == OpenKeyHold::Release::Pass) {
                    if (cb_.on_open_key_edge) cb_.on_open_key_edge(false);
                }
            }
        }
    }

    if (gate_active) {
        // Raw Input fallback for mouse confirm clicks if GameGuard ever filters WH_MOUSE_LL.
        const bool raw_confirm_hit =
            (MatchesMouseConfirmTrigger(gate_tm, gate_custom_vk, VK_LBUTTON) && (bf & RI_MOUSE_LEFT_BUTTON_DOWN) != 0) ||
            (MatchesMouseConfirmTrigger(gate_tm, gate_custom_vk, VK_RBUTTON) && (bf & RI_MOUSE_RIGHT_BUTTON_DOWN) != 0) ||
            (MatchesMouseConfirmTrigger(gate_tm, gate_custom_vk, VK_MBUTTON) && open_vk != VK_MBUTTON && (bf & RI_MOUSE_MIDDLE_BUTTON_DOWN) != 0) ||
            (MatchesMouseConfirmTrigger(gate_tm, gate_custom_vk, VK_XBUTTON1) && open_vk != VK_XBUTTON1 && (bf & RI_MOUSE_BUTTON_4_DOWN) != 0) ||
            (MatchesMouseConfirmTrigger(gate_tm, gate_custom_vk, VK_XBUTTON2) && open_vk != VK_XBUTTON2 && (bf & RI_MOUSE_BUTTON_5_DOWN) != 0);
        if (raw_confirm_hit && cb_.on_wheel_confirm_trigger) {
            const uint64_t ll_tick = last_ll_confirm_tick_ms_.load(std::memory_order_acquire);
            const uint32_t gen = wheel_gate_gen_.load(std::memory_order_acquire);
            if (!WithinMs(now, ll_tick, kLlRawConfirmDedupMs) &&
                (gen == 0 || gen != last_confirmed_gen_)) {
                if (gen != 0) last_confirmed_gen_ = gen;
                cb_.on_wheel_confirm_trigger();
            }
        }
    } else {
        // Map Raw Input button-down flags to VK for non-swallowed hotkeys (MMB / X1 / X2).
        auto dispatch_mouse_vk = [&](UINT btn_vk) {
            if (btn_vk == open_vk) return;
            if (recent_sw_fresh && recent_sw_btn == btn_vk) return;
            const UINT ch_vk = crosshair_toggle_vk_.load(std::memory_order_relaxed);
            if (ch_vk != 0 && btn_vk == ch_vk && cb_.on_crosshair_toggle_hotkey) {
                cb_.on_crosshair_toggle_hotkey();
            }
            const UINT rep_vk = repeat_last_vk_.load(std::memory_order_relaxed);
            if (rep_vk != 0 && btn_vk == rep_vk && cb_.on_repeat_last_hotkey) {
                cb_.on_repeat_last_hotkey();
            }
            const UINT equip_vk = loadout_equip_vk_.load(std::memory_order_relaxed);
            if (equip_vk != 0 && btn_vk == equip_vk && cb_.on_loadout_equip_hotkey) {
                cb_.on_loadout_equip_hotkey();
            }
            for (size_t i = 0; i < 6; ++i) {
                if (custom_slot_vks_[i].load(std::memory_order_relaxed) == btn_vk) {
                    if (cb_.on_custom_hotkey) cb_.on_custom_hotkey(static_cast<int>(i));
                    break;
                }
            }
        };
        if ((bf & RI_MOUSE_MIDDLE_BUTTON_DOWN) != 0) dispatch_mouse_vk(VK_MBUTTON);
        if ((bf & RI_MOUSE_BUTTON_4_DOWN) != 0) dispatch_mouse_vk(VK_XBUTTON1);
        if ((bf & RI_MOUSE_BUTTON_5_DOWN) != 0) dispatch_mouse_vk(VK_XBUTTON2);
    }
}

LRESULT CALLBACK InputEngine::LowLevelMouseProc(int code, WPARAM wp, LPARAM lp) {
    // Fast-path pass-through for high-polling-rate (1K-8KHz) mouse movement packets.
    if (wp == WM_MOUSEMOVE) {
        return CallNextHookEx(nullptr, code, wp, lp);
    }
    InputEngine* self = g_self_.load(std::memory_order_acquire);
    if (code == HC_ACTION && self && lp != 0) {
        const auto* info = reinterpret_cast<const MSLLHOOKSTRUCT*>(lp);
        if ((info->flags & LLMHF_INJECTED) == 0 && self->msg_hwnd_) {
            UINT btn_vk = 0;
            bool is_down = false;
            bool is_up = false;
            if (DecodeMouseButtonMsg(wp, info->mouseData, btn_vk, is_down, is_up)) {
                // Physical mouse right-click during Hellpod auto-equip cancels immediately
                // (moving the mouse or clicking LMB never cancels).
                if (is_down && btn_vk == VK_RBUTTON &&
                    self->auto_equip_cancel_gate_active_.load(std::memory_order_acquire)) {
                    if (GetTickCount64() < self->auto_equip_cancel_gate_deadline_ms_.load(std::memory_order_acquire)) {
                        if (self->auto_equip_cancel_gate_active_.exchange(false, std::memory_order_acq_rel)) {
                            PostMessageW(self->msg_hwnd_, kWmAutoEquipUserCancel,
                                         static_cast<WPARAM>(AutoEquipUserCancelReason::RightClick), 0);
                        }
                    } else {
                        self->auto_equip_cancel_gate_active_.store(false, std::memory_order_release);
                    }
                }

                // Physical mouse right-click during deferred Cognitive Disruptor wait cancels immediately
                // and passes straight through to HD2 so the player enters ADS with zero delay.
                if (is_down && btn_vk == VK_RBUTTON &&
                    self->disruptor_cancel_gate_active_.load(std::memory_order_acquire) &&
                    self->disruptor_cancel_allow_rmb_.load(std::memory_order_acquire)) {
                    const uint64_t now_ms = GetTickCount64();
                    if (now_ms < self->disruptor_cancel_gate_deadline_ms_.load(std::memory_order_acquire)) {
                        self->last_ll_disruptor_cancel_tick_ms_.store(now_ms, std::memory_order_release);
                        if (self->disruptor_cancel_gate_active_.exchange(false, std::memory_order_acq_rel)) {
                            PostMessageW(self->msg_hwnd_, kWmDisruptorDeferCancel, 1, 0);
                        }
                    } else {
                        self->disruptor_cancel_gate_active_.store(false, std::memory_order_release);
                    }
                }

                // Swallow the paired button-up of a swallowed confirm click even after
                // wheel_gate_active_ has been disarmed (with 2000ms safety timeout).
                if (is_up) {
                    const UINT sw_btn = self->swallowed_mouse_confirm_btn_.load(std::memory_order_acquire);
                    if (sw_btn != 0 && btn_vk == sw_btn) {
                        const uint64_t sw_tick = self->swallowed_mouse_confirm_tick_ms_.load(std::memory_order_acquire);
                        self->swallowed_mouse_confirm_btn_.store(0, std::memory_order_release);
                        if (WithinMs(GetTickCount64(), sw_tick, kConfirmUpSwallowTimeoutMs)) {
                            return 1;
                        }
                    }
                }

                const UINT open_vk = self->open_key_vk_.load(std::memory_order_relaxed);
                if (IsBindableMouseButtonVk(open_vk) && btn_vk == open_vk) {
                    self->last_ll_mouse_open_tick_ms_.store(GetTickCount64(), std::memory_order_release);
                    if (self->HandleOpenKeyEdge(is_down)) return 1;
                } else if (is_down && self->wheel_gate_active_.load(std::memory_order_acquire)) {
                    // Surgical swallow ONLY for the configured wheel-confirm mouse button while wheel is open.
                    const uint64_t now = GetTickCount64();
                    if (now < self->wheel_gate_deadline_ms_.load(std::memory_order_acquire)) {
                        const auto tm = static_cast<TriggerMode>(
                            self->wheel_trigger_mode_.load(std::memory_order_relaxed));
                        const UINT custom_vk = self->wheel_custom_vk_.load(std::memory_order_relaxed);
                        if (MatchesMouseConfirmTrigger(tm, custom_vk, btn_vk)) {
                            self->swallowed_mouse_confirm_tick_ms_.store(now, std::memory_order_release);
                            self->swallowed_mouse_confirm_btn_.store(btn_vk, std::memory_order_release);
                            self->last_ll_confirm_tick_ms_.store(now, std::memory_order_release);
                            const uint32_t gen = self->wheel_gate_gen_.load(std::memory_order_acquire);
                            PostMessageW(self->msg_hwnd_, kWmWheelConfirm, static_cast<WPARAM>(gen), 0);
                            return 1;  // Swallow click so it doesn't fire weapon / ADS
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
        if ((info->flags & LLKHF_INJECTED) == 0 && self->msg_hwnd_) {
            const bool is_down = (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN);
            const bool is_up = (wp == WM_KEYUP || wp == WM_SYSKEYUP);
            const UINT vk = info->vkCode;

            // Always track non-injected physical WASD state BEFORE any swallow/return path so
            // physical ground truth never goes stale, and suppress physical WASD typematic repeats
            // during active WASD stratagem macro playback (never swallowing KEYUP so keys cannot stick).
            const int wasd_idx = WasdVkToIndex(vk);
            if (wasd_idx >= 0) {
                if (is_down) {
                    self->physical_wasd_down_[wasd_idx].store(true, std::memory_order_release);
                    const uint8_t sup_mask = self->macro_suppress_wasd_mask_.load(std::memory_order_acquire);
                    if ((sup_mask & static_cast<uint8_t>(1u << wasd_idx)) != 0) {
                        if (GetTickCount64() < self->macro_suppress_deadline_ms_.load(std::memory_order_acquire)) {
                            return 1;
                        }
                        self->macro_suppress_wasd_mask_.store(0, std::memory_order_release);
                    }
                } else if (is_up) {
                    self->physical_wasd_down_[wasd_idx].store(false, std::memory_order_release);
                }
            }

            // Swallow the paired KEYUP of a swallowed custom confirm key or picker nav key even after
            // CloseWheel()/CloseLoadoutPicker() has disarmed the gate (with 2000ms safety timeout).
            if (is_up) {
                const UINT ign_ae = self->auto_equip_ignore_vk_.load(std::memory_order_acquire);
                if (ign_ae != 0 && MatchesVk(vk, ign_ae)) {
                    self->auto_equip_ignore_vk_.store(0, std::memory_order_release);
                }
                const UINT sw_vk = self->swallowed_custom_confirm_vk_.load(std::memory_order_acquire);
                if (sw_vk != 0 && vk == sw_vk) {
                    const uint64_t sw_tick = self->swallowed_custom_confirm_tick_ms_.load(std::memory_order_acquire);
                    self->swallowed_custom_confirm_vk_.store(0, std::memory_order_release);
                    if (WithinMs(GetTickCount64(), sw_tick, kConfirmUpSwallowTimeoutMs)) {
                        return 1;
                    }
                }
                const UINT sw_pk = self->swallowed_picker_vk_.load(std::memory_order_acquire);
                if (sw_pk != 0 && vk == sw_pk) {
                    const uint64_t sw_tick = self->swallowed_picker_tick_ms_.load(std::memory_order_acquire);
                    self->swallowed_picker_vk_.store(0, std::memory_order_release);
                    if (WithinMs(GetTickCount64(), sw_tick, kConfirmUpSwallowTimeoutMs)) {
                        return 1;
                    }
                }
                if (vk == VK_ESCAPE && self->swallowed_disruptor_esc_up_.exchange(false, std::memory_order_acq_rel)) {
                    const uint64_t sw_tick = self->swallowed_disruptor_esc_tick_ms_.load(std::memory_order_acquire);
                    if (WithinMs(GetTickCount64(), sw_tick, kConfirmUpSwallowTimeoutMs)) {
                        return 1;
                    }
                }
            }

            // Esc cancels a pending deferred Cognitive Disruptor call without opening HD2's pause menu.
            if (is_down && vk == VK_ESCAPE &&
                self->disruptor_cancel_gate_active_.load(std::memory_order_acquire)) {
                const uint64_t now_ms = GetTickCount64();
                if (now_ms < self->disruptor_cancel_gate_deadline_ms_.load(std::memory_order_acquire)) {
                    if (self->disruptor_cancel_gate_active_.exchange(false, std::memory_order_acq_rel)) {
                        self->swallowed_disruptor_esc_tick_ms_.store(now_ms, std::memory_order_release);
                        self->swallowed_disruptor_esc_up_.store(true, std::memory_order_release);
                        PostMessageW(self->msg_hwnd_, kWmDisruptorDeferCancel, 0, 0);
                        return 1;
                    }
                } else {
                    self->disruptor_cancel_gate_active_.store(false, std::memory_order_release);
                }
            }

            // While Hellpod auto-equip is running, any non-injected physical keyboard press cancels immediately
            // (ignoring key-repeats of the key that launched auto-equip until it is released).
            if (self->auto_equip_cancel_gate_active_.load(std::memory_order_acquire)) {
                const uint64_t now_ms = GetTickCount64();
                if (now_ms < self->auto_equip_cancel_gate_deadline_ms_.load(std::memory_order_acquire)) {
                    const UINT ign = self->auto_equip_ignore_vk_.load(std::memory_order_acquire);
                    if (is_up && ign != 0 && MatchesVk(vk, ign)) {
                        self->auto_equip_ignore_vk_.store(0, std::memory_order_release);
                    } else if (is_down && ign != 0 && MatchesVk(vk, ign)) {
                        // If this held launch key's initial press was swallowed by the picker (Enter/Space/1-9),
                        // keep swallowing its typematic repeats and refresh the paired KEYUP window so held
                        // Enter/Space never leaks into Helldivers 2's Hellpod UI and interferes with clicks.
                        const UINT sw_pk = self->swallowed_picker_vk_.load(std::memory_order_acquire);
                        if (sw_pk != 0 && MatchesVk(sw_pk, ign)) {
                            self->swallowed_picker_tick_ms_.store(now_ms, std::memory_order_release);
                            return 1;
                        }
                    } else if (is_down && !(ign != 0 && MatchesVk(vk, ign))) {
                        if (self->auto_equip_cancel_gate_active_.exchange(false, std::memory_order_acq_rel)) {
                            const auto reason = (vk == VK_ESCAPE)
                                                    ? AutoEquipUserCancelReason::Escape
                                                    : AutoEquipUserCancelReason::Keyboard;
                            PostMessageW(self->msg_hwnd_, kWmAutoEquipUserCancel,
                                         static_cast<WPARAM>(reason), 0);
                            // If this key is also the auto-equip hotkey (e.g. F9), consume edge so we don't double-toggle.
                            const UINT equip_vk = self->loadout_equip_vk_.load(std::memory_order_relaxed);
                            if (MatchesVk(vk, equip_vk)) {
                                self->loadout_equip_down_.store(true, std::memory_order_release);
                            }
                            return CallNextHookEx(nullptr, code, wp, lp);
                        }
                    }
                } else {
                    self->auto_equip_cancel_gate_active_.store(false, std::memory_order_release);
                }
            }

            // While the in-game Loadout Quick-Pick overlay is open, swallow navigation/confirm/cancel keys
            // (1-9, Numpad 1-9, Up/Down, PageUp/PageDown, Enter/Space, Esc) so they never switch weapons or open pause menu.
            if (is_down && self->picker_gate_active_.load(std::memory_order_acquire)) {
                const uint64_t now = GetTickCount64();
                if (now < self->picker_gate_deadline_ms_.load(std::memory_order_acquire)) {
                    const bool is_picker_nav =
                        vk == VK_ESCAPE || vk == VK_RETURN || vk == VK_SPACE ||
                        vk == VK_UP || vk == VK_DOWN || vk == VK_PRIOR || vk == VK_NEXT ||
                        (vk >= '1' && vk <= '9') ||
                        (vk >= VK_NUMPAD1 && vk <= VK_NUMPAD9);
                    if (is_picker_nav) {
                        self->swallowed_picker_tick_ms_.store(now, std::memory_order_release);
                        self->swallowed_picker_vk_.store(vk, std::memory_order_release);
                        PostMessageW(self->msg_hwnd_, kWmPickerKey, static_cast<WPARAM>(vk), 0);
                        return 1;
                    }
                }
            }

            if (MatchesVk(vk, self->open_key_vk_.load(std::memory_order_relaxed))) {
                if (self->HandleOpenKeyEdge(is_down)) return 1;
            } else if (is_down &&
                       self->wheel_gate_active_.load(std::memory_order_acquire) &&
                       static_cast<TriggerMode>(self->wheel_trigger_mode_.load(std::memory_order_relaxed)) == TriggerMode::CustomKey &&
                       MatchesVk(vk, self->wheel_custom_vk_.load(std::memory_order_relaxed))) {
                const uint64_t now = GetTickCount64();
                if (now < self->wheel_gate_deadline_ms_.load(std::memory_order_acquire)) {
                    const UINT prev_sw = self->swallowed_custom_confirm_vk_.load(std::memory_order_acquire);
                    const uint64_t prev_tick = self->swallowed_custom_confirm_tick_ms_.load(std::memory_order_acquire);
                    const bool is_repeat = (prev_sw == vk) && WithinMs(now, prev_tick, kConfirmUpSwallowTimeoutMs);
                    self->swallowed_custom_confirm_tick_ms_.store(now, std::memory_order_release);
                    self->swallowed_custom_confirm_vk_.store(vk, std::memory_order_release);
                    if (!is_repeat) {
                        const uint32_t gen = self->wheel_gate_gen_.load(std::memory_order_acquire);
                        PostMessageW(self->msg_hwnd_, kWmWheelConfirm, static_cast<WPARAM>(gen), 0);
                    }
                    // Swallow custom confirm key (and paired KEYUP above) so Ctrl+Space IME toggle / dive / melee never leaks into HD2.
                    return 1;
                }
            } else {
                // Loadout scan hotkey (default F8, clearable)
                const UINT scan_vk = self->loadout_scan_vk_.load(std::memory_order_relaxed);
                if (MatchesVk(vk, scan_vk)) {
                    if (is_down && !self->loadout_key_down_.exchange(true, std::memory_order_acq_rel)) {
                        PostMessageW(self->msg_hwnd_, kWmLoadoutScan, 0, 0);
                    } else if (is_up) {
                        self->loadout_key_down_.store(false, std::memory_order_release);
                    }
                }
                // Hellpod loadout auto-equip / quick-pick hotkey (default F9, clearable)
                const UINT equip_vk = self->loadout_equip_vk_.load(std::memory_order_relaxed);
                if (MatchesVk(vk, equip_vk)) {
                    if (is_down) {
                        const bool gate_active =
                            self->wheel_gate_active_.load(std::memory_order_acquire) &&
                            GetTickCount64() < self->wheel_gate_deadline_ms_.load(std::memory_order_acquire);
                        if (!gate_active && !self->loadout_equip_down_.exchange(true, std::memory_order_acq_rel)) {
                            PostMessageW(self->msg_hwnd_, kWmLoadoutEquip, 0, 0);
                        }
                    } else if (is_up) {
                        self->loadout_equip_down_.store(false, std::memory_order_release);
                    }
                }
                // Optional crosshair toggle hotkey (default 0 = unbound)
                const UINT ch_vk = self->crosshair_toggle_vk_.load(std::memory_order_relaxed);
                if (MatchesVk(vk, ch_vk)) {
                    if (is_down && !self->crosshair_key_down_.exchange(true, std::memory_order_acq_rel)) {
                        PostMessageW(self->msg_hwnd_, kWmCrosshairToggle, 0, 0);
                    } else if (is_up) {
                        self->crosshair_key_down_.store(false, std::memory_order_release);
                    }
                }
                // Optional repeat-last-stratagem hotkey (default 0 = unbound)
                const UINT rep_vk = self->repeat_last_vk_.load(std::memory_order_relaxed);
                if (MatchesVk(vk, rep_vk)) {
                    if (is_down && !self->repeat_key_down_.exchange(true, std::memory_order_acq_rel)) {
                        PostMessageW(self->msg_hwnd_, kWmRepeatLast, 0, 0);
                    } else if (is_up) {
                        self->repeat_key_down_.store(false, std::memory_order_release);
                    }
                }
                // 6 custom slot direct hotkeys (observe only, never swallow movement!)
                for (size_t i = 0; i < 6; ++i) {
                    const UINT cvk = self->custom_slot_vks_[i].load(std::memory_order_relaxed);
                    if (MatchesVk(vk, cvk)) {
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
    return CallNextHookEx(nullptr, code, wp, lp);
}

bool InputEngine::MatchesMouseConfirmTrigger(TriggerMode tm, UINT custom_vk, UINT btn_vk) noexcept {
    if (tm == TriggerMode::CustomKey) {
        return IsBindableMouseButtonVk(custom_vk) && btn_vk == custom_vk;
    }
    return (tm == TriggerMode::MouseLeft && btn_vk == VK_LBUTTON) ||
           (tm == TriggerMode::MouseRight && btn_vk == VK_RBUTTON) ||
           (tm == TriggerMode::MouseMiddle && btn_vk == VK_MBUTTON) ||
           (tm == TriggerMode::MouseX1 && btn_vk == VK_XBUTTON1) ||
           (tm == TriggerMode::MouseX2 && btn_vk == VK_XBUTTON2);
}

bool InputEngine::BuildMouseButtonInput(UINT btn_vk, bool button_up, INPUT& out_input) noexcept {
    out_input = {};
    out_input.type = INPUT_MOUSE;
    switch (btn_vk) {
        case VK_MBUTTON:
            out_input.mi.dwFlags = button_up ? MOUSEEVENTF_MIDDLEUP : MOUSEEVENTF_MIDDLEDOWN;
            return true;
        case VK_XBUTTON1:
            out_input.mi.dwFlags = button_up ? MOUSEEVENTF_XUP : MOUSEEVENTF_XDOWN;
            out_input.mi.mouseData = XBUTTON1;
            return true;
        case VK_XBUTTON2:
            out_input.mi.dwFlags = button_up ? MOUSEEVENTF_XUP : MOUSEEVENTF_XDOWN;
            out_input.mi.mouseData = XBUTTON2;
            return true;
        default:
            out_input = {};
            return false;
    }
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

bool InputEngine::SendMouseButton(UINT btn_vk, bool button_up, DWORD& err_out) {
    INPUT in{};
    if (!BuildMouseButtonInput(btn_vk, button_up, in)) {
        err_out = ERROR_INVALID_PARAMETER;
        return false;
    }
    if (SendInput(1, &in, sizeof(INPUT)) != 1) {
        err_out = GetLastError();
        return false;
    }
    return true;
}

bool InputEngine::SendOpenKey(UINT open_vk, const HardwareScanKey& open_hk, bool key_up, DWORD& err_out) {
    if (IsBindableMouseButtonVk(open_vk)) {
        return SendMouseButton(open_vk, key_up, err_out);
    }
    return SendHardwareKey(open_hk, key_up, err_out);
}

void InputEngine::WorkerLoop() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    bool timer_is_high_res = false;
    HANDLE wait_timer = CreateHighResWaitTimer(timer_is_high_res);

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

        // Only raise global OS timer resolution when Win10 1803+ high-res waitable timers are unavailable.
        HighResTimerScope hi_res(!timer_is_high_res);
        const auto t0 = std::chrono::steady_clock::now();
        const HardwareScanKey open_hk =
            IsBindableMouseButtonVk(job.open_key_vk) ? HardwareScanKey{} : VkToHardwareScanKey(job.open_key_vk);
        const UINT dir_vks[4] = {
            job.dir_up_vk,
            job.dir_down_vk,
            job.dir_left_vk,
            job.dir_right_vk,
        };
        const HardwareScanKey dir_hks[4] = {
            VkToHardwareScanKey(dir_vks[0]),
            VkToHardwareScanKey(dir_vks[1]),
            VkToHardwareScanKey(dir_vks[2]),
            VkToHardwareScanKey(dir_vks[3]),
        };

        bool ok = true;
        bool aborted_focus = false;
        bool aborted_stop = false;
        bool all_directions_sent = false;
        DWORD gle = 0;
        bool open_key_pressed_by_us = false;
        bool toggle_menu_opened_by_us = false;
        uint8_t wasd_dir_mask = 0;
        if (!job.code.empty()) {
            for (size_t d = 0; d < 4; ++d) {
                const int widx = WasdVkToIndex(dir_vks[d]);
                if (widx >= 0) wasd_dir_mask |= static_cast<uint8_t>(1u << widx);
            }
        }
        struct WasdSuppressGuard {
            InputEngine* eng = nullptr;
            bool armed = false;
            void Disarm() noexcept {
                if (armed && eng) {
                    eng->macro_suppress_wasd_mask_.store(0, std::memory_order_release);
                    eng->macro_suppress_deadline_ms_.store(0, std::memory_order_release);
                    armed = false;
                }
            }
            ~WasdSuppressGuard() { Disarm(); }
        } wasd_suppress{this, false};

        auto is_stopped = [&]() -> bool {
            return worker_stop_.load(std::memory_order_acquire);
        };

        auto is_fg_allowed = [&]() -> bool {
            return !job.only_in_game || IsForegroundHelldivers2();
        };

        const uint64_t queued_ms = GetTickCount64() - job.queued_tick;
        size_t sent_count = 0;
        uint64_t first_direction_tick = 0;
        const char* release_status = "none";
        {
            if (job.open_action == MacroOpenAction::HoldOpenKeyDuring) {
                if (job.pre_open_delay_ms > 0) {
                    if (!PreciseWaitMs(wait_timer, stop_event_, job.pre_open_delay_ms)) {
                        ok = false;
                        aborted_stop = true;
                    }
                }
                if (ok && !is_fg_allowed()) {
                    ok = false;
                    aborted_focus = true;
                }
                if (ok) {
                    if (SendOpenKey(job.open_key_vk, open_hk, false, gle)) {
                        open_key_pressed_by_us = true;
                        if (!PreciseWaitMs(wait_timer, stop_event_, job.post_open_delay_ms)) {
                            ok = false;
                            aborted_stop = true;
                        }
                    } else {
                        ok = false;
                    }
                }
            } else if (job.open_action == MacroOpenAction::TapToggleOpenKey) {
                if (job.pre_open_delay_ms > 0) {
                    if (!PreciseWaitMs(wait_timer, stop_event_, job.pre_open_delay_ms)) {
                        ok = false;
                        aborted_stop = true;
                    }
                }
                if (ok && !is_fg_allowed()) {
                    ok = false;
                    aborted_focus = true;
                }
                if (ok) {
                    if (SendOpenKey(job.open_key_vk, open_hk, false, gle)) {
                        PreciseWaitMs(wait_timer, stop_event_, job.key_hold_ms);
                        if (!SendOpenKey(job.open_key_vk, open_hk, true, gle)) {
                            ok = false;
                        } else {
                            // Only treat this tap as having OPENED the menu when directions follow;
                            // an empty-code ToggleCancelClose tap already closed the menu and must never double-tap.
                            toggle_menu_opened_by_us = !job.code.empty();
                            if (is_stopped()) {
                                ok = false;
                                aborted_stop = true;
                            } else if (!PreciseWaitMs(wait_timer, stop_event_, job.post_open_delay_ms)) {
                                ok = false;
                                aborted_stop = true;
                            }
                        }
                    } else {
                        ok = false;
                    }
                }
            }

            if (ok && !job.code.empty() && wasd_dir_mask != 0) {
                // Arm physical WASD repeat suppression across the entire macro and pre-release every
                // currently held WASD direction key up front so e.g. holding W never auto-repeats into
                // an S/D/A stratagem sequence (zero effect in Arrows mode where wasd_dir_mask == 0).
                macro_suppress_deadline_ms_.store(GetTickCount64() + 2500ULL, std::memory_order_release);
                macro_suppress_wasd_mask_.store(wasd_dir_mask, std::memory_order_release);
                wasd_suppress.armed = true;

                bool released_any_wasd = false;
                for (size_t d = 0; d < 4; ++d) {
                    const int widx = WasdVkToIndex(dir_vks[d]);
                    if (widx < 0) continue;
                    const bool phys_down = physical_wasd_down_[widx].load(std::memory_order_acquire);
                    const bool async_down = (GetAsyncKeyState(static_cast<int>(dir_vks[d])) & 0x8000) != 0;
                    if (phys_down || async_down) {
                        DWORD ignored = 0;
                        SendHardwareKey(dir_hks[d], true, ignored);
                        released_any_wasd = true;
                    }
                }
                if (released_any_wasd) {
                    if (!PreciseWaitMs(wait_timer, stop_event_, 12)) {
                        ok = false;
                        aborted_stop = true;
                    } else if (!is_fg_allowed()) {
                        ok = false;
                        aborted_focus = true;
                    }
                }
            }

            if (ok) {
                all_directions_sent = true;
                for (size_t i = 0; i < job.code.size(); ++i) {
                    if (is_stopped()) {
                        ok = false;
                        aborted_stop = true;
                        all_directions_sent = false;
                        break;
                    }
                    if (!is_fg_allowed()) {
                        ok = false;
                        aborted_focus = true;
                        all_directions_sent = false;
                        break;
                    }

                    const size_t dir_idx = static_cast<size_t>(job.code[i]);
                    if (dir_idx >= 4) {
                        ok = false;
                        all_directions_sent = false;
                        gle = ERROR_INVALID_PARAMETER;
                        break;
                    }
                    const HardwareScanKey& hk = dir_hks[dir_idx];

                    if (!SendHardwareKey(hk, false, gle)) {
                        ok = false;
                        all_directions_sent = false;
                        break;
                    }
                    if (i == 0) first_direction_tick = GetTickCount64();
                    const bool hold_ok = PreciseWaitMs(wait_timer, stop_event_, job.key_hold_ms);
                    if (!SendHardwareKey(hk, true, gle)) {
                        ok = false;
                        all_directions_sent = false;
                        break;
                    }
                    ++sent_count;
                    if (!hold_ok) {
                        ok = false;
                        aborted_stop = true;
                        all_directions_sent = false;
                        break;
                    }
                    if (i + 1 < job.code.size()) {
                        if (!PreciseWaitMs(wait_timer, stop_event_, job.key_gap_ms)) {
                            ok = false;
                            aborted_stop = true;
                            all_directions_sent = false;
                            break;
                        }
                    }
                }
            }

            if (open_key_pressed_by_us || job.hold_token) {
                if (ok) PreciseWaitMs(wait_timer, stop_event_, job.key_gap_ms);
                const bool owes_up = open_key_pressed_by_us || open_hold_.Finish(job.hold_token);
                if (!owes_up || (job.open_key_vk == open_key_vk_.load() && open_hold_.Engaged())) {
                    release_status = "preserved";
                } else if (SendOpenKey(job.open_key_vk, open_hk, true, gle)) {
                    release_status = "sent";
                } else {
                    ok = false;
                    release_status = "failed";
                }
            } else if (toggle_menu_opened_by_us && !all_directions_sent) {
                // Close the toggle-mode stratagem menu cleanly if direction playback aborted early
                // while Helldivers 2 is still foreground (never tap into another app after Alt-Tab).
                if (is_fg_allowed()) {
                    DWORD ignored = 0;
                    if (SendOpenKey(job.open_key_vk, open_hk, false, ignored)) {
                        if (is_stopped()) {
                            Sleep(15);
                        } else {
                            PreciseWaitMs(wait_timer, stop_event_, job.key_hold_ms);
                        }
                        SendOpenKey(job.open_key_vk, open_hk, true, ignored);
                    }
                }
            }
        }

        // Release physical WASD suppression BEFORE restoring movement, then re-assert ONLY keys
        // that LowLevelKeyboardProc still confirms are physically held (never poisoned by prior synthetic restores).
        wasd_suppress.Disarm();
        if (wasd_dir_mask != 0 && !is_stopped() && is_fg_allowed()) {
            bool any_phys_wasd = false;
            for (size_t d = 0; d < 4; ++d) {
                const int widx = WasdVkToIndex(dir_vks[d]);
                if (widx >= 0 && physical_wasd_down_[widx].load(std::memory_order_acquire)) {
                    any_phys_wasd = true;
                    break;
                }
            }
            if (any_phys_wasd && PreciseWaitMs(wait_timer, stop_event_, 12) && !is_stopped() && is_fg_allowed()) {
                for (size_t d = 0; d < 4; ++d) {
                    const int widx = WasdVkToIndex(dir_vks[d]);
                    if (widx < 0) continue;
                    if (physical_wasd_down_[widx].load(std::memory_order_acquire)) {
                        DWORD ignored = 0;
                        SendHardwareKey(dir_hks[d], false, ignored);
                        // Guard against a microsecond race where physical KEYUP arrived right during SendInput.
                        if (!physical_wasd_down_[widx].load(std::memory_order_acquire)) {
                            SendHardwareKey(dir_hks[d], true, ignored);
                        }
                    }
                }
            }
        }

        const double elapsed_ms = std::chrono::duration<double, std::milli>(
                                      std::chrono::steady_clock::now() - t0).count();
        if (!aborted_stop && cb_.on_macro_done && msg_hwnd_) {
            MacroResult payload{};
            payload.finished_tick = GetTickCount64();
            payload.ok = ok;
            payload.error_code = ok ? 0 : gle;
            std::string status_str;
            if (ok) {
                status_str = "OK";
            } else if (aborted_focus) {
                status_str = "ABORT(focus lost)";
            } else {
                status_str = "FAIL gle=" + std::to_string(gle);
            }
            const char* menu = "already-open";
            if (job.hold_token) menu = "extended";
            else if (job.open_action == MacroOpenAction::HoldOpenKeyDuring) menu = "hold";
            else if (job.open_action == MacroOpenAction::TapToggleOpenKey) menu = "toggle";
            payload.info = job.label + " [" + CodeToString(job.code) + "] " + status_str +
                           " session=" + std::to_string(job.wheel_session) + " menu=" + menu +
                           " sent=" + std::to_string(sent_count) + "/" + std::to_string(job.code.size()) +
                           " hold=" + std::to_string(job.key_hold_ms) + "ms gap=" + std::to_string(job.key_gap_ms) +
                           "ms queue=" + std::to_string(queued_ms) +
                           "ms elapsed=" +
                           std::to_string(static_cast<int>(elapsed_ms)) + "ms key_up=" + release_status +
                           " call=" + std::to_string(job.call_id);
            if (job.selected_tick && first_direction_tick >= job.selected_tick) {
                payload.info += " selection_to_first_key=" + std::to_string(first_direction_tick - job.selected_tick) + "ms";
            }
            payload.job = std::move(job);
            {
                std::lock_guard<std::mutex> lk(done_mtx_);
                done_queue_.push(std::move(payload));
            }
            PostMessageW(msg_hwnd_, kWmMacroDone, 0, 0);
        }
    }

    if (wait_timer) CloseHandle(wait_timer);
}

bool InputEngine::IsForegroundHelldivers2(HWND* out_hwnd, std::wstring* out_exe_name) {
    HWND fg = GetForegroundWindow();
    if (out_hwnd) *out_hwnd = fg;
    if (out_exe_name) out_exe_name->clear();
    if (!fg || IsIconic(fg)) {
        g_last_fg_access_denied_.store(false, std::memory_order_release);
        return false;
    }

    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    if (pid == 0) {
        g_last_fg_access_denied_.store(false, std::memory_order_release);
        return false;
    }

    // Cache foreground (HWND, PID) -> process name (positive, negative, and failed/access-denied
    // lookups with a short TTL) so 200ms timer ticks never spam syscalls.
    struct FgCache {
        std::mutex mtx;
        HWND hwnd = nullptr;
        DWORD pid = 0;
        std::wstring exe_name;
        bool is_hd2 = false;
        bool query_failed = false;
        bool access_denied = false;
        uint64_t cached_tick_ms = 0;
        bool valid = false;
    };
    static FgCache cache;

    const uint64_t now = GetTickCount64();
    {
        std::lock_guard<std::mutex> lk(cache.mtx);
        if (cache.valid && cache.hwnd == fg && cache.pid == pid) {
            const bool expired = cache.query_failed && !WithinMs(now, cache.cached_tick_ms, kFgFailureCacheTtlMs);
            if (!expired) {
                g_last_fg_access_denied_.store(cache.access_denied, std::memory_order_release);
                if (out_exe_name) *out_exe_name = cache.exe_name;
                return cache.is_hd2;
            }
        }
    }

    std::wstring full_path;
    bool resolved = QueryProcessImagePathNt(pid, full_path);
    bool access_denied = false;

    if (!resolved) {
        HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!proc) {
            access_denied = (GetLastError() == ERROR_ACCESS_DENIED);
        } else {
            wchar_t path_buf[MAX_PATH * 2]{};
            DWORD len = _countof(path_buf);
            const BOOL ok = QueryFullProcessImageNameW(proc, 0, path_buf, &len);
            const DWORD gle = ok ? 0 : GetLastError();
            CloseHandle(proc);
            if (ok && len > 0) {
                full_path.assign(path_buf, len);
                resolved = true;
            } else if (gle == ERROR_ACCESS_DENIED) {
                access_denied = true;
            }
        }
    }

    std::wstring exe;
    bool is_hd2 = false;
    if (resolved && !full_path.empty()) {
        exe = BasenameLower(full_path);
        is_hd2 = (exe == L"helldivers2.exe");
    }

    g_last_fg_access_denied_.store(access_denied, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(cache.mtx);
        cache.hwnd = fg;
        cache.pid = pid;
        cache.exe_name = exe;
        cache.is_hd2 = is_hd2;
        cache.query_failed = !resolved;
        cache.access_denied = access_denied;
        cache.cached_tick_ms = now;
        cache.valid = true;
    }
    if (out_exe_name) *out_exe_name = exe;
    return is_hd2;
}

bool InputEngine::WasLastForegroundAccessDenied() {
    return g_last_fg_access_denied_.load(std::memory_order_acquire);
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
