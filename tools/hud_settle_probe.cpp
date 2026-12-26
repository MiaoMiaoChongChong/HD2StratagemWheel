#include "hud_settle_analyzer.hpp"

#include "capture.hpp"
#include "config.hpp"
#include "hd2_settings.hpp"
#include "hud_recognizer.hpp"
#include "input_engine.hpp"
#include "stratagem_db.hpp"
#include "types.hpp"

#include <nlohmann/json.hpp>
#include <windows.h>
#include <mmsystem.h>
#include <roapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

void DisableBackgroundTimerThrottling() {
    constexpr ULONG kControlExecutionSpeed = 0x1;
    constexpr ULONG kControlIgnoreTimerRes = 0x4;
    PROCESS_POWER_THROTTLING_STATE pts{};
    pts.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    pts.ControlMask = kControlExecutionSpeed | kControlIgnoreTimerRes;
    pts.StateMask = 0;
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &pts, sizeof(pts));
}

struct TimerResScope {
    bool active = false;
    TimerResScope() { active = (timeBeginPeriod(1) == TIMERR_NOERROR); }
    ~TimerResScope() {
        if (active) timeEndPeriod(1);
    }
    TimerResScope(const TimerResScope&) = delete;
    TimerResScope& operator=(const TimerResScope&) = delete;
};

struct RoMtaScope {
    HRESULT hr = E_FAIL;
    RoMtaScope() { hr = RoInitialize(RO_INIT_MULTITHREADED); }
    ~RoMtaScope() {
        if (SUCCEEDED(hr)) RoUninitialize();
    }
    RoMtaScope(const RoMtaScope&) = delete;
    RoMtaScope& operator=(const RoMtaScope&) = delete;
};

HANDLE CreateHighResWaitTimer() {
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
    constexpr DWORD kHighResFlag = 0x00000002;
#else
    constexpr DWORD kHighResFlag = CREATE_WAITABLE_TIMER_HIGH_RESOLUTION;
#endif
    HANDLE h = CreateWaitableTimerExW(nullptr, nullptr, kHighResFlag, TIMER_ALL_ACCESS);
    if (!h) {
        h = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    }
    return h;
}

bool WaitUntilPrecise(HANDLE timer,
                      Clock::time_point target,
                      const std::atomic<bool>& exit_flag,
                      const std::atomic<bool>* still_held_opt = nullptr) {
    while (true) {
        if (exit_flag.load(std::memory_order_acquire)) return false;
        if (still_held_opt && !still_held_opt->load(std::memory_order_acquire)) return false;
        const auto now = Clock::now();
        if (now >= target) return true;
        const auto rem_us = std::chrono::duration_cast<std::chrono::microseconds>(target - now).count();
        if (rem_us > 2500) {
            const int64_t sleep_us = std::min<int64_t>(rem_us - 1500, 15000);
            if (timer) {
                LARGE_INTEGER due{};
                due.QuadPart = -sleep_us * 10LL;
                if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
                    WaitForSingleObject(timer, 30);
                    continue;
                }
            }
            Sleep(static_cast<DWORD>(std::max<int64_t>(1, sleep_us / 1000)));
        } else if (rem_us > 400) {
            SwitchToThread();
        } else {
            YieldProcessor();
        }
    }
}

std::filesystem::path ResolveExeDir() {
    wchar_t buf[MAX_PATH * 4]{};
    const DWORD len = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(_countof(buf)));
    if (len == 0 || len >= _countof(buf)) {
        return std::filesystem::current_path();
    }
    return std::filesystem::path(buf).parent_path();
}

std::filesystem::path FindExistingFile(const std::vector<std::filesystem::path>& candidates) {
    for (const auto& p : candidates) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(p, ec) && !ec) {
            return p;
        }
    }
    return {};
}

std::string TimeStampCompact() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04u%02u%02u_%02u%02u%02u",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return buf;
}

std::string TimeStampHmsMs() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%02u:%02u:%02u.%03u",
                  st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    return buf;
}

bool IsMainPluginRunning() {
    HANDLE h = OpenMutexW(SYNCHRONIZE, FALSE, L"Local\\HD2StratagemWheelSingleInstanceMutex");
    if (h) {
        CloseHandle(h);
        return true;
    }
    return GetLastError() == ERROR_ACCESS_DENIED;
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

std::string VkNameSimple(UINT vk) {
    switch (vk) {
        case VK_LCONTROL: return "LCtrl";
        case VK_RCONTROL: return "RCtrl";
        case VK_CONTROL:  return "Ctrl";
        case VK_LSHIFT:   return "LShift";
        case VK_RSHIFT:   return "RShift";
        case VK_LMENU:    return "LAlt";
        case VK_RMENU:    return "RAlt";
        case VK_TAB:      return "Tab";
        case VK_CAPITAL:  return "CapsLock";
        case VK_SPACE:    return "Space";
        case VK_MBUTTON:  return "MMB";
        case VK_XBUTTON1: return "MouseX1";
        case VK_XBUTTON2: return "MouseX2";
        default: break;
    }
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) {
        return std::string(1, static_cast<char>(vk));
    }
    char buf[24];
    std::snprintf(buf, sizeof(buf), "VK_%u", vk);
    return buf;
}

void ComputeAdaptiveHudRoi(HWND fg_wnd, float hud_scale, float& roi_w, float& roi_h) {
    roi_w = 0.26f;
    roi_h = 0.66f;
    const float hud_sc = std::clamp(hud_scale, 0.50f, 1.50f);
    if (hud_sc > 1.05f) {
        roi_w = std::clamp(0.26f * hud_sc, 0.26f, 0.36f);
        roi_h = std::clamp(0.66f * hud_sc, 0.66f, 0.82f);
    }
    RECT cli{};
    if (fg_wnd && IsWindow(fg_wnd) && GetClientRect(fg_wnd, &cli)) {
        const int cw = cli.right - cli.left;
        const int ch = cli.bottom - cli.top;
        if (cw > 0 && ch > 0) {
            const float aspect = static_cast<float>(cw) / static_cast<float>(ch);
            if (aspect < 1.65f) {
                roi_w = std::max(roi_w, std::clamp(0.26f * (1.7778f / aspect), 0.28f, 0.36f));
            } else if (aspect > 2.6f) {
                roi_w = std::max(roi_w, 0.38f);
            }
        }
    }
}

struct CapturedRawFrame {
    bool is_gt_probe_frame = false;
    double t_call_ms = 0.0;
    double t_done_ms = 0.0;
    hd2::CaptureFrameResult cap;
};

struct ProbeEvent {
    enum class Kind {
        TriggerTrial,
        ToggleMode,
        ToggleHoldBehavior,
        ToggleBackend,
        ToggleSavePng,
        ToggleOnlyInGame,
        PrintSummary,
        ResetTrials,
        Quit,
    };
    Kind kind = Kind::TriggerTrial;
    Clock::time_point trigger_tp{};
};

class SettleProbeApp {
public:
    std::filesystem::path exe_dir;
    std::filesystem::path session_dir;
    std::filesystem::path frames_dir;
    hd2::AppConfig cfg = hd2::DefaultConfig();
    hd2::Hd2UserSettings hd2_settings{};
    hd2::StratagemDatabase db;

    std::atomic<UINT> open_key_vk{VK_LCONTROL};
    std::atomic<bool> hold_mode{true};
    std::atomic<bool> only_in_game{true};
    std::atomic<bool> save_pngs{true};
    std::atomic<hd2::bench::ProbeMode> probe_mode{hd2::bench::ProbeMode::BurstTimeline};
    std::atomic<hd2::CaptureBackend> backend{hd2::CaptureBackend::WgcHdr};

    int burst_duration_ms = 420;
    int min_valid_hold_ms = 300;
    int max_pngs_per_session = 60;
    std::vector<int> single_shot_delays = {40, 60, 80, 100, 120, 140, 160};
    size_t single_shot_cursor = 0;

    std::atomic<bool> exit_flag{false};
    std::atomic<bool> open_key_held{false};
    std::atomic<bool> trial_busy{false};
    std::atomic<DWORD> hook_thread_id{0};

    std::mutex ev_mtx;
    std::condition_variable ev_cv;
    std::deque<ProbeEvent> ev_queue;

    std::mutex key_tp_mtx;
    Clock::time_point last_release_tp{};
    bool has_last_release = false;

    std::vector<hd2::bench::TrialRecord> trials;
    int saved_png_count = 0;
    int next_trial_id = 1;
    bool has_prev_trial_tp = false;
    Clock::time_point prev_trial_tp{};

    static inline std::atomic<SettleProbeApp*> g_instance{nullptr};

    void PushEvent(ProbeEvent ev) {
        {
            std::lock_guard<std::mutex> lk(ev_mtx);
            ev_queue.push_back(ev);
        }
        ev_cv.notify_one();
    }

    static BOOL WINAPI ConsoleCtrlHandler(DWORD ctrl_type) {
        if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_BREAK_EVENT || ctrl_type == CTRL_CLOSE_EVENT) {
            if (auto* self = g_instance.load(std::memory_order_acquire)) {
                self->exit_flag.store(true, std::memory_order_release);
                self->PushEvent({ProbeEvent::Kind::Quit, Clock::now()});
                const DWORD tid = self->hook_thread_id.load(std::memory_order_acquire);
                if (tid != 0) PostThreadMessageW(tid, WM_QUIT, 0, 0);
            }
            return TRUE;
        }
        return FALSE;
    }

    static LRESULT CALLBACK KeyboardHookProc(int code, WPARAM wp, LPARAM lp) {
        auto* self = g_instance.load(std::memory_order_acquire);
        if (code == HC_ACTION && self && lp != 0) {
            const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lp);
            if ((kb->flags & LLKHF_INJECTED) == 0) {
                const bool is_down = (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN);
                const bool is_up = (wp == WM_KEYUP || wp == WM_SYSKEYUP);
                const UINT vk = kb->vkCode;
                const UINT target_vk = self->open_key_vk.load(std::memory_order_relaxed);

                if (!hd2::IsBindableMouseButtonVk(target_vk) && MatchesVk(vk, target_vk)) {
                    if (is_down) {
                        if (!self->open_key_held.exchange(true, std::memory_order_acq_rel)) {
                            self->PushEvent({ProbeEvent::Kind::TriggerTrial, Clock::now()});
                        }
                    } else if (is_up) {
                        if (self->open_key_held.exchange(false, std::memory_order_acq_rel)) {
                            std::lock_guard<std::mutex> lk(self->key_tp_mtx);
                            self->last_release_tp = Clock::now();
                            self->has_last_release = true;
                        }
                    }
                } else if (is_down) {
                    const bool repeat = (vk == self->last_ctrl_hk_vk_.load(std::memory_order_relaxed));
                    if (!repeat) {
                        switch (vk) {
                            case VK_F4:  self->last_ctrl_hk_vk_.store(vk, std::memory_order_relaxed); self->PushEvent({ProbeEvent::Kind::ToggleMode, {}}); break;
                            case VK_F5:  self->last_ctrl_hk_vk_.store(vk, std::memory_order_relaxed); self->PushEvent({ProbeEvent::Kind::ToggleHoldBehavior, {}}); break;
                            case VK_F6:  self->last_ctrl_hk_vk_.store(vk, std::memory_order_relaxed); self->PushEvent({ProbeEvent::Kind::ToggleBackend, {}}); break;
                            case VK_F7:  self->last_ctrl_hk_vk_.store(vk, std::memory_order_relaxed); self->PushEvent({ProbeEvent::Kind::ToggleSavePng, {}}); break;
                            case VK_F8:  self->last_ctrl_hk_vk_.store(vk, std::memory_order_relaxed); self->PushEvent({ProbeEvent::Kind::ToggleOnlyInGame, {}}); break;
                            case VK_F9:  self->last_ctrl_hk_vk_.store(vk, std::memory_order_relaxed); self->PushEvent({ProbeEvent::Kind::PrintSummary, {}}); break;
                            case VK_F10: self->last_ctrl_hk_vk_.store(vk, std::memory_order_relaxed); self->PushEvent({ProbeEvent::Kind::ResetTrials, {}}); break;
                            case VK_F12:
                                self->last_ctrl_hk_vk_.store(vk, std::memory_order_relaxed);
                                self->exit_flag.store(true, std::memory_order_release);
                                self->PushEvent({ProbeEvent::Kind::Quit, {}});
                                PostQuitMessage(0);
                                break;
                            default: break;
                        }
                    }
                } else if (is_up) {
                    if (vk == self->last_ctrl_hk_vk_.load(std::memory_order_relaxed)) {
                        self->last_ctrl_hk_vk_.store(0, std::memory_order_relaxed);
                    }
                }
            }
        }
        return CallNextHookEx(nullptr, code, wp, lp);
    }

    static LRESULT CALLBACK MouseHookProc(int code, WPARAM wp, LPARAM lp) {
        auto* self = g_instance.load(std::memory_order_acquire);
        if (code == HC_ACTION && self && lp != 0) {
            const UINT target_vk = self->open_key_vk.load(std::memory_order_relaxed);
            if (hd2::IsBindableMouseButtonVk(target_vk)) {
                const auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lp);
                if ((ms->flags & LLMHF_INJECTED) == 0) {
                    UINT btn_vk = 0;
                    bool is_down = false;
                    bool is_up = false;
                    switch (wp) {
                        case WM_MBUTTONDOWN: btn_vk = VK_MBUTTON; is_down = true; break;
                        case WM_MBUTTONUP:   btn_vk = VK_MBUTTON; is_up = true; break;
                        case WM_XBUTTONDOWN:
                            btn_vk = (HIWORD(ms->mouseData) == XBUTTON1) ? VK_XBUTTON1 : VK_XBUTTON2;
                            is_down = true;
                            break;
                        case WM_XBUTTONUP:
                            btn_vk = (HIWORD(ms->mouseData) == XBUTTON1) ? VK_XBUTTON1 : VK_XBUTTON2;
                            is_up = true;
                            break;
                        default: break;
                    }
                    if (btn_vk == target_vk) {
                        if (is_down) {
                            if (!self->open_key_held.exchange(true, std::memory_order_acq_rel)) {
                                self->PushEvent({ProbeEvent::Kind::TriggerTrial, Clock::now()});
                            }
                        } else if (is_up) {
                            if (self->open_key_held.exchange(false, std::memory_order_acq_rel)) {
                                std::lock_guard<std::mutex> lk(self->key_tp_mtx);
                                self->last_release_tp = Clock::now();
                                self->has_last_release = true;
                            }
                        }
                    }
                }
            }
        }
        return CallNextHookEx(nullptr, code, wp, lp);
    }

    void HookThreadLoop() {
        hook_thread_id.store(GetCurrentThreadId(), std::memory_order_release);
        HHOOK kb_hook = SetWindowsHookExW(WH_KEYBOARD_LL, KeyboardHookProc, GetModuleHandleW(nullptr), 0);
        HHOOK ms_hook = SetWindowsHookExW(WH_MOUSE_LL, MouseHookProc, GetModuleHandleW(nullptr), 0);
        if (!kb_hook) {
            std::printf("[错误] 安装 WH_KEYBOARD_LL 失败 (gle=%lu)\n", GetLastError());
            exit_flag.store(true, std::memory_order_release);
            PushEvent({ProbeEvent::Kind::Quit, {}});
            return;
        }
        MSG msg{};
        while (!exit_flag.load(std::memory_order_acquire) && GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (ms_hook) UnhookWindowsHookEx(ms_hook);
        UnhookWindowsHookEx(kb_hook);
        hook_thread_id.store(0, std::memory_order_release);
    }

    std::string BuildHeaderMetaString() const {
        std::ostringstream oss;
        oss << "游戏配置  : " << hd2_settings.Summary() << "\n";
        oss << "监听开栏键: " << VkNameSimple(open_key_vk.load())
            << " (" << (hold_mode.load() ? "长按 Hold" : "点按 Toggle") << ")\n";
        oss << "当前配置值: config.json 中 hud_settle_delay_ms=" << cfg.hud_settle_delay_ms
            << "ms, capture_backend=" << hd2::CaptureBackendToString(cfg.capture_backend) << "\n";
        oss << "管理员权限: " << (hd2::InputEngine::IsProcessElevated() ? "是" : "否") << "\n";
        oss << "输出目录  : " << hd2::WideToUtf8(session_dir.wstring()) << "\n";
        return oss.str();
    }

    nlohmann::json BuildEnvJson() const {
        return {
            {"hd2_summary", hd2_settings.Summary()},
            {"screen_w", hd2_settings.screen_w},
            {"screen_h", hd2_settings.screen_h},
            {"hdr_enabled", hd2_settings.hdr_enabled},
            {"hud_scale", hd2_settings.hud_scale},
            {"open_key", VkNameSimple(open_key_vk.load())},
            {"hold_mode", hold_mode.load()},
            {"config_hud_settle_delay_ms", cfg.hud_settle_delay_ms},
            {"config_backend", hd2::CaptureBackendToString(cfg.capture_backend)},
            {"elevated", hd2::InputEngine::IsProcessElevated()},
            {"burst_duration_ms", burst_duration_ms},
            {"single_shot_delays", single_shot_delays},
        };
    }

    void ExportReports(bool print_to_console) const {
        const std::string txt = hd2::bench::FormatReportText(trials, BuildHeaderMetaString());
        if (print_to_console) {
            std::printf("\n%s\n", txt.c_str());
            std::fflush(stdout);
        }
        std::error_code ec;
        std::filesystem::create_directories(session_dir, ec);
        {
            std::ofstream ofs(session_dir / L"report.txt", std::ios::binary | std::ios::trunc);
            if (ofs) {
                // Write UTF-8 BOM so Windows Notepad displays Chinese cleanly.
                ofs.write("\xEF\xBB\xBF", 3);
                ofs.write(txt.data(), static_cast<std::streamsize>(txt.size()));
            }
        }
        {
            const auto j = hd2::bench::BuildReportJson(trials, BuildEnvJson());
            std::ofstream ofs(session_dir / L"report.json", std::ios::binary | std::ios::trunc);
            if (ofs) {
                ofs << j.dump(2);
            }
        }
    }

    void PrintBanner() const {
        std::printf("====================================================================================\n");
        std::printf("  HD2 战备栏展开延迟实机压测探针 (HD2HudSettleProbe)\n");
        std::printf("====================================================================================\n");
        std::printf("  游戏配置  : %s\n", hd2_settings.Summary().c_str());
        std::printf("  战备数据库: 已加载 %zu 条 | 开栏按键: [%s] (%s)\n",
                    db.Entries().size(),
                    VkNameSimple(open_key_vk.load()).c_str(),
                    hold_mode.load() ? "长按 Hold" : "点按 Toggle");
        std::printf("  当前状态  : 模式=%s | 后端=%s | 仅HD2窗口=%s | 保存关键帧PNG=%s\n",
                    probe_mode.load() == hd2::bench::ProbeMode::BurstTimeline
                        ? "连拍时间轴 (Burst 0~420ms)"
                        : "单点精确验证 (Single-Shot)",
                    backend.load() == hd2::CaptureBackend::WgcHdr ? "WGC HDR" : "GDI Safe",
                    only_in_game.load() ? "ON" : "OFF",
                    save_pngs.load() ? "ON" : "OFF");
        std::printf("  报告目录  : %s\n", hd2::WideToUtf8(session_dir.wstring()).c_str());
        if (IsMainPluginRunning()) {
            std::printf("\n  [!! 提示 !!] 检测到 HD2StratagemWheel.exe 正在运行！\n");
            std::printf("               建议测试前先暂时退出主程序，避免轮盘或并发抓帧干扰实测结果。\n");
        }
        std::printf("\n  快捷键 (全程纯只读监听，不拦截任何游戏输入):\n");
        std::printf("    [%s]  在游戏里正常按住约 0.5 秒打开战备栏，自动采集并实时分析！\n",
                    VkNameSimple(open_key_vk.load()).c_str());
        std::printf("    [F4]   切换模式: 连拍时间轴 (测完整延迟曲线) <-> 单点精确验证 (零连拍复核)\n");
        std::printf("    [F5]   切换开栏方式: 长按 Hold <-> 点按 Toggle\n");
        std::printf("    [F6]   切换抓帧后端: WGC HDR <-> GDI Safe (报告自动分后端对比)\n");
        std::printf("    [F7]   开关关键过渡帧 PNG 自动保存 (上限 %d 张)\n", max_pngs_per_session);
        std::printf("    [F8]   切换前台过滤: 仅 HD2 游戏窗口 <-> 任意窗口\n");
        std::printf("    [F9]   立即打印完整统计表并刷新保存 report.txt / report.json\n");
        std::printf("    [F10]  清空当前累计试次，重新开始一轮测试\n");
        std::printf("    [F12]  导出最终报告并安全退出 (也支持 Ctrl+C)\n");
        std::printf("------------------------------------------------------------------------------------\n");
        std::printf("  建议玩法: 先在默认 [连拍模式] 下进任务按 15~25 次 %s (包含正常开和刚扔完球开)，\n",
                    VkNameSimple(open_key_vk.load()).c_str());
        std::printf("            按 F9 看曲线；如想测 GDI 对比可按 F6 切 GDI 再按 15 次；\n");
        std::printf("            最后可按 F4 切 [单点验证] 对关键档位做无连拍复核。\n");
        std::printf("====================================================================================\n\n");
        std::fflush(stdout);
    }

    void WorkerLoop() {
        RoMtaScope ro_mta;
        hd2::FastScreenCapturer capturer;
        HANDLE wait_timer = CreateHighResWaitTimer();
        bool wgc_warmed = false;

        auto maybe_warmup_wgc = [&]() {
            if (wgc_warmed || backend.load(std::memory_order_relaxed) != hd2::CaptureBackend::WgcHdr) return;
            HWND fg = nullptr;
            bool ok_win = false;
            if (only_in_game.load(std::memory_order_relaxed)) {
                ok_win = hd2::InputEngine::IsForegroundHelldivers2(&fg);
            } else {
                fg = GetForegroundWindow();
                ok_win = (fg != nullptr);
            }
            if (!ok_win || !fg) return;

            float roi_w = 0.26f, roi_h = 0.66f;
            ComputeAdaptiveHudRoi(fg, hd2_settings.hud_scale, roi_w, roi_h);
            const auto warm = capturer.CaptureHudRoi(fg, roi_w, roi_h, hd2::CaptureBackend::WgcHdr);
            if (warm.ok) {
                wgc_warmed = true;
                std::printf("[%s] [预热] %s 抓帧会话已就绪 (首帧=%.1fms, ROI=%dx%d / 窗口=%dx%d)，可开始按 %s 测试！\n",
                            TimeStampHmsMs().c_str(),
                            warm.used_hdr ? "WGC HDR" : "GDI(回退)",
                            warm.elapsed_ms, warm.image.width, warm.image.height,
                            warm.full_width, warm.full_height,
                            VkNameSimple(open_key_vk.load()).c_str());
                std::fflush(stdout);
            }
        };

        while (!exit_flag.load(std::memory_order_acquire)) {
            ProbeEvent ev{};
            bool has_ev = false;
            {
                std::unique_lock<std::mutex> lk(ev_mtx);
                ev_cv.wait_for(lk, std::chrono::milliseconds(400), [&]() {
                    return exit_flag.load(std::memory_order_acquire) || !ev_queue.empty();
                });
                if (!ev_queue.empty()) {
                    ev = ev_queue.front();
                    ev_queue.pop_front();
                    has_ev = true;
                }
            }

            if (!has_ev) {
                maybe_warmup_wgc();
                continue;
            }

            if (ev.kind == ProbeEvent::Kind::Quit) {
                break;
            }
            if (ev.kind == ProbeEvent::Kind::ToggleMode) {
                const auto next = (probe_mode.load() == hd2::bench::ProbeMode::BurstTimeline)
                                      ? hd2::bench::ProbeMode::SingleShot
                                      : hd2::bench::ProbeMode::BurstTimeline;
                probe_mode.store(next);
                std::printf("[%s] [F4] 已切换模式 -> %s\n",
                            TimeStampHmsMs().c_str(),
                            next == hd2::bench::ProbeMode::BurstTimeline
                                ? "连拍时间轴 (Burst 0~420ms)"
                                : "单点精确验证 (Single-Shot 循环测试各目标延迟)");
                std::fflush(stdout);
                continue;
            }
            if (ev.kind == ProbeEvent::Kind::ToggleHoldBehavior) {
                const bool next = !hold_mode.load();
                hold_mode.store(next);
                std::printf("[%s] [F5] 已切换开栏方式 -> %s\n",
                            TimeStampHmsMs().c_str(), next ? "长按 Hold" : "点按 Toggle");
                std::fflush(stdout);
                continue;
            }
            if (ev.kind == ProbeEvent::Kind::ToggleBackend) {
                const auto next = (backend.load() == hd2::CaptureBackend::WgcHdr)
                                      ? hd2::CaptureBackend::GdiSafe
                                      : hd2::CaptureBackend::WgcHdr;
                backend.store(next);
                if (next == hd2::CaptureBackend::GdiSafe) {
                    capturer.ReleaseCaptureSession();
                    wgc_warmed = false;
                }
                std::printf("[%s] [F6] 已切换抓帧后端 -> %s\n",
                            TimeStampHmsMs().c_str(),
                            next == hd2::CaptureBackend::WgcHdr ? "WGC HDR" : "GDI Safe");
                std::fflush(stdout);
                continue;
            }
            if (ev.kind == ProbeEvent::Kind::ToggleSavePng) {
                const bool next = !save_pngs.load();
                save_pngs.store(next);
                std::printf("[%s] [F7] 关键过渡帧 PNG 自动保存 -> %s\n",
                            TimeStampHmsMs().c_str(), next ? "ON" : "OFF");
                std::fflush(stdout);
                continue;
            }
            if (ev.kind == ProbeEvent::Kind::ToggleOnlyInGame) {
                const bool next = !only_in_game.load();
                only_in_game.store(next);
                std::printf("[%s] [F8] 仅 HD2 游戏前台生效 -> %s\n",
                            TimeStampHmsMs().c_str(), next ? "ON" : "OFF");
                std::fflush(stdout);
                continue;
            }
            if (ev.kind == ProbeEvent::Kind::PrintSummary) {
                ExportReports(true);
                std::printf("[%s] [F9] 报告已刷新保存至 %s\n",
                            TimeStampHmsMs().c_str(), hd2::WideToUtf8(session_dir.wstring()).c_str());
                std::fflush(stdout);
                continue;
            }
            if (ev.kind == ProbeEvent::Kind::ResetTrials) {
                trials.clear();
                next_trial_id = 1;
                has_prev_trial_tp = false;
                single_shot_cursor = 0;
                std::printf("[%s] [F10] 已清空统计数据，可开始新一轮采集。\n", TimeStampHmsMs().c_str());
                std::fflush(stdout);
                continue;
            }

            if (ev.kind != ProbeEvent::Kind::TriggerTrial) continue;

            // Check target window
            HWND fg = nullptr;
            if (only_in_game.load(std::memory_order_relaxed)) {
                if (!hd2::InputEngine::IsForegroundHelldivers2(&fg)) {
                    continue;
                }
            } else {
                fg = GetForegroundWindow();
                if (!fg) continue;
            }

            // Ignore stale queued triggers if user already released open key long ago.
            const double trigger_lag_ms = std::chrono::duration<double, std::milli>(Clock::now() - ev.trigger_tp).count();
            if (trigger_lag_ms > 15.0) {
                continue;
            }

            RunSingleTrial(capturer, wait_timer, fg, ev.trigger_tp, wgc_warmed);
        }

        if (wait_timer) CloseHandle(wait_timer);
        capturer.ReleaseCaptureSession();
        capturer.ReleaseGdiCache();
    }

    void RunSingleTrial(hd2::FastScreenCapturer& capturer,
                        HANDLE wait_timer,
                        HWND fg,
                        Clock::time_point t0,
                        bool& wgc_warmed) {
        trial_busy.store(true, std::memory_order_release);

        const auto mode = probe_mode.load(std::memory_order_relaxed);
        const auto req_backend = backend.load(std::memory_order_relaxed);
        const bool is_hold = hold_mode.load(std::memory_order_relaxed);

        float roi_w = 0.26f, roi_h = 0.66f;
        ComputeAdaptiveHudRoi(fg, hd2_settings.hud_scale, roi_w, roi_h);

        hd2::bench::TrialRecord trial{};
        trial.trial_id = next_trial_id++;
        trial.timestamp = TimeStampHmsMs();
        trial.mode = mode;
        trial.requested_backend = hd2::CaptureBackendToString(req_backend);
        trial.actual_backend = (req_backend == hd2::CaptureBackend::WgcHdr) ? "wgc_hdr" : "gdi";
        trial.hud_scale = hd2_settings.hud_scale;
        if (has_prev_trial_tp) {
            trial.gap_since_prev_trial_ms = std::chrono::duration<double, std::milli>(t0 - prev_trial_tp).count();
        }
        prev_trial_tp = t0;
        has_prev_trial_tp = true;

        std::vector<CapturedRawFrame> raw_frames;
        raw_frames.reserve(32);

        const auto* held_ptr = is_hold ? &open_key_held : nullptr;
        bool aborted_early = false;

        if (mode == hd2::bench::ProbeMode::BurstTimeline) {
            constexpr int kMaxBurstFrames = 32;
            constexpr double kMinGdiStepMs = 16.0;
            double next_gdi_call_ms = 0.0;

            for (int fi = 0; fi < kMaxBurstFrames; ++fi) {
                if (exit_flag.load(std::memory_order_acquire)) break;
                if (is_hold && !open_key_held.load(std::memory_order_acquire)) {
                    aborted_early = true;
                    break;
                }
                const double now_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
                if (now_ms >= static_cast<double>(burst_duration_ms)) break;

                if (req_backend == hd2::CaptureBackend::GdiSafe && now_ms < next_gdi_call_ms) {
                    const auto target = t0 + std::chrono::microseconds(static_cast<int64_t>(next_gdi_call_ms * 1000.0));
                    if (!WaitUntilPrecise(wait_timer, target, exit_flag, held_ptr)) {
                        aborted_early = true;
                        break;
                    }
                }

                const double t_call = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
                if (t_call >= static_cast<double>(burst_duration_ms) + 20.0) break;

                auto cap = capturer.CaptureHudRoi(fg, roi_w, roi_h, req_backend);
                const double t_done = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();

                if (cap.ok && cap.used_hdr) wgc_warmed = true;
                if (trial.full_width == 0 && cap.ok) {
                    trial.actual_backend = cap.used_hdr ? "wgc_hdr" : "gdi";
                    trial.full_width = cap.full_width;
                    trial.full_height = cap.full_height;
                }

                CapturedRawFrame rf{};
                rf.is_gt_probe_frame = false;
                rf.t_call_ms = t_call;
                rf.t_done_ms = t_done;
                rf.cap = std::move(cap);
                raw_frames.push_back(std::move(rf));

                if (!raw_frames.back().cap.used_hdr) {
                    next_gdi_call_ms = std::max(t_call + kMinGdiStepMs, t_done + 1.0);
                }
            }
        } else {
            // Single-Shot Verification Mode: 1 exact test capture at target_delay_ms + 2 steady-state GT captures at 340/380ms.
            const int target_d = single_shot_delays[single_shot_cursor % single_shot_delays.size()];
            ++single_shot_cursor;
            trial.target_delay_ms = target_d;

            auto capture_at = [&](int delay_ms, bool is_gt) -> bool {
                const auto target = t0 + std::chrono::milliseconds(delay_ms);
                if (!WaitUntilPrecise(wait_timer, target, exit_flag, held_ptr)) {
                    return false;
                }
                const double t_call = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
                auto cap = capturer.CaptureHudRoi(fg, roi_w, roi_h, req_backend);
                const double t_done = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
                if (cap.ok && cap.used_hdr) wgc_warmed = true;
                if (trial.full_width == 0 && cap.ok) {
                    trial.actual_backend = cap.used_hdr ? "wgc_hdr" : "gdi";
                    trial.full_width = cap.full_width;
                    trial.full_height = cap.full_height;
                }
                CapturedRawFrame rf{};
                rf.is_gt_probe_frame = is_gt;
                rf.t_call_ms = t_call;
                rf.t_done_ms = t_done;
                rf.cap = std::move(cap);
                raw_frames.push_back(std::move(rf));
                return true;
            };

            if (!capture_at(target_d, false)) {
                aborted_early = true;
            } else {
                const int gt1_ms = std::max(target_d + 160, 340);
                const int gt2_ms = gt1_ms + 45;
                if (!capture_at(gt1_ms, true)) {
                    aborted_early = true;
                } else {
                    capture_at(gt2_ms, true);  // Best-effort second GT frame for consensus
                }
            }
        }

        // Compute how long the key was held (or burst span if still held).
        bool key_released_during_capture = false;
        {
            const auto now = Clock::now();
            double held = std::chrono::duration<double, std::milli>(now - t0).count();
            if (is_hold && !open_key_held.load(std::memory_order_acquire)) {
                std::lock_guard<std::mutex> lk(key_tp_mtx);
                if (has_last_release && last_release_tp >= t0) {
                    held = std::chrono::duration<double, std::milli>(last_release_tp - t0).count();
                    key_released_during_capture = true;
                }
            }
            trial.held_ms = held;
        }

        // Trim any trailing frame that completed after Ctrl was released in Hold mode
        // so closing-animation frames never pollute Ground Truth consensus.
        if (is_hold && key_released_during_capture) {
            while (!raw_frames.empty() && raw_frames.back().t_done_ms > trial.held_ms + 5.0) {
                raw_frames.pop_back();
            }
        }

        // Reject trials released before steady-state GT could be observed.
        if (aborted_early && trial.held_ms < static_cast<double>(min_valid_hold_ms)) {
            trial.valid_gt = false;
            trial.invalid_reason = "released_too_early";
            std::printf("[%s] #%02d 跳过: 按住时间仅 %.0fms (< %dms)，未等到稳态真值帧，请按住约 0.5 秒。\n",
                        trial.timestamp.c_str(), trial.trial_id, trial.held_ms, min_valid_hold_ms);
            std::fflush(stdout);
            trials.push_back(std::move(trial));
            trial_busy.store(false, std::memory_order_release);
            return;
        }

        // Offline Pass 1: Cold recognizer on every frame (completely independent, zero last_grid_ leakage).
        trial.frames.resize(raw_frames.size());
        std::vector<std::vector<hd2::BgraImage>> frame_icons(raw_frames.size());
        int tail_seed_idx = -1;

        for (size_t i = 0; i < raw_frames.size(); ++i) {
            auto& f = trial.frames[i];
            const auto& rf = raw_frames[i];
            f.frame_index = static_cast<int>(i);
            f.is_gt_probe_frame = rf.is_gt_probe_frame;
            f.t_call_ms = rf.t_call_ms;
            f.t_done_ms = rf.t_done_ms;
            f.cap_ms = rf.cap.elapsed_ms;
            f.cap_ok = rf.cap.ok && !rf.cap.image.Empty();
            f.used_hdr = rf.cap.used_hdr;
            f.cap_error = rf.cap.error;

            if (f.cap_ok) {
                hd2::HudStratagemRecognizer cold_rec;
                auto res = cold_rec.Recognize(rf.cap.image, rf.cap.full_width, rf.cap.full_height, db, false);
                f.rec_ms_cold = res.elapsed_ms;
                f.item_count_cold = static_cast<int>(res.items.size());
                f.blobs_cold = res.detected_arrow_blobs;
                f.p90_lum = res.p90_lum;
                f.disruptor_cold = res.disruptor_detected;
                f.has_col0_x_cold = !res.items.empty() &&
                                    hd2::bench::EstimateCol0X(res.debug_blobs, rf.cap.full_height, f.col0_x_cold);
                f.items_cold = hd2::bench::ExtractSignatures(res.items);

                float min_sc = 1.0f;
                frame_icons[i].reserve(res.items.size());
                for (auto& it : res.items) {
                    min_sc = std::min(min_sc, it.min_arrow_score);
                    frame_icons[i].push_back(std::move(it.icon));
                }
                f.min_arrow_score_cold = res.items.empty() ? 0.0f : min_sc;

                const bool is_tail = (mode == hd2::bench::ProbeMode::SingleShot)
                                         ? rf.is_gt_probe_frame
                                         : (rf.t_call_ms >= 240.0);
                if (is_tail && !f.items_cold.empty()) {
                    tail_seed_idx = static_cast<int>(i);
                }
            }
        }

        // Offline Pass 2: Warm recognizer seeded with steady-state tail frame's last_grid_, copied cleanly per frame.
        if (tail_seed_idx >= 0) {
            hd2::HudStratagemRecognizer warm_proto;
            const auto& seed_rf = raw_frames[static_cast<size_t>(tail_seed_idx)];
            warm_proto.Recognize(seed_rf.cap.image, seed_rf.cap.full_width, seed_rf.cap.full_height, db, false);

            for (size_t i = 0; i < raw_frames.size(); ++i) {
                auto& f = trial.frames[i];
                const auto& rf = raw_frames[i];
                if (!f.cap_ok) continue;
                hd2::HudStratagemRecognizer warm_rec = warm_proto;
                auto res_w = warm_rec.Recognize(rf.cap.image, rf.cap.full_width, rf.cap.full_height, db, false);
                f.rec_ms_warm = res_w.elapsed_ms;
                f.item_count_warm = static_cast<int>(res_w.items.size());
                f.items_warm = hd2::bench::ExtractSignatures(res_w.items);
            }
        }

        hd2::bench::FinalizeTrialAnalysis(trial, &frame_icons, 240.0);

        // Save informative transition PNGs if enabled and within budget.
        if (save_pngs.load(std::memory_order_relaxed) && trial.valid_gt && saved_png_count < max_pngs_per_session) {
            SaveInterestingFrames(capturer, trial, raw_frames);
        }

        PrintTrialLiveSummary(trial);
        trials.push_back(std::move(trial));

        // Periodically auto-save report.json/report.txt every 5 trials so data is never lost on crash/kill.
        if ((trials.size() % 5u) == 0u) {
            ExportReports(false);
        }

        trial_busy.store(false, std::memory_order_release);
    }

    void SaveInterestingFrames(hd2::FastScreenCapturer& capturer,
                               hd2::bench::TrialRecord& trial,
                               const std::vector<CapturedRawFrame>& raw_frames) {
        int valid_same_backend = 0;
        for (const auto& t : trials) {
            if (t.valid_gt && t.actual_backend == trial.actual_backend && t.mode == trial.mode) {
                ++valid_same_backend;
            }
        }

        std::vector<size_t> to_save;
        auto mark = [&](size_t idx) {
            if (idx < raw_frames.size() && raw_frames[idx].cap.ok && !raw_frames[idx].cap.image.Empty()) {
                if (std::find(to_save.begin(), to_save.end(), idx) == to_save.end()) {
                    to_save.push_back(idx);
                }
            }
        };

        if (trial.mode == hd2::bench::ProbeMode::BurstTimeline) {
            const bool interesting = (valid_same_backend < 2) ||
                                     trial.had_partial_frame ||
                                     trial.had_wrong_frame ||
                                     (trial.first_exact_call_ms > 130.0);
            if (!interesting) return;

            size_t last_miss_before_hit = raw_frames.size();
            size_t first_exact_idx = raw_frames.size();
            size_t first_settled_idx = raw_frames.size();
            int bad_saved = 0;
            for (size_t i = 0; i < trial.frames.size(); ++i) {
                const auto& f = trial.frames[i];
                if (first_exact_idx == raw_frames.size() && f.grade_cold == hd2::bench::MatchGrade::Miss) {
                    last_miss_before_hit = i;
                }
                if ((f.grade_cold == hd2::bench::MatchGrade::Partial || f.grade_cold == hd2::bench::MatchGrade::Wrong) &&
                    bad_saved < 3) {
                    mark(i);
                    ++bad_saved;
                }
                if (first_exact_idx == raw_frames.size() && f.grade_cold == hd2::bench::MatchGrade::Exact) {
                    first_exact_idx = i;
                }
                if (first_settled_idx == raw_frames.size() && f.settled_cold) {
                    first_settled_idx = i;
                }
            }
            if (last_miss_before_hit < raw_frames.size()) mark(last_miss_before_hit);
            if (first_exact_idx < raw_frames.size()) mark(first_exact_idx);
            if (first_settled_idx < raw_frames.size()) mark(first_settled_idx);
            if (!trial.frames.empty()) mark(trial.frames.size() - 1);
        } else {
            if (trial.frames.empty()) return;
            const auto g = trial.frames.front().grade_cold;
            if (g == hd2::bench::MatchGrade::Partial || g == hd2::bench::MatchGrade::Wrong || valid_same_backend < 3) {
                mark(0);
                if (trial.frames.size() >= 2) mark(trial.frames.size() - 1);
            }
        }

        std::error_code ec;
        std::filesystem::create_directories(frames_dir, ec);
        for (size_t idx : to_save) {
            if (saved_png_count >= max_pngs_per_session) break;
            const auto& f = trial.frames[idx];
            char fname[160];
            std::snprintf(fname, sizeof(fname),
                          "t%02d_%s_f%02d_call%03dms_done%03dms_%s_n%d_dx%+d.png",
                          trial.trial_id,
                          trial.actual_backend.c_str(),
                          f.frame_index,
                          static_cast<int>(std::lround(f.t_call_ms)),
                          static_cast<int>(std::lround(f.t_done_ms)),
                          hd2::bench::MatchGradeToString(f.grade_cold),
                          f.item_count_cold,
                          f.dx_valid ? static_cast<int>(std::lround(f.dx_from_gt_px)) : 0);
            std::string err;
            if (capturer.SavePng(raw_frames[idx].cap.image, frames_dir / fname, err)) {
                trial.frames[idx].saved_png_rel = std::string("frames/") + fname;
                ++saved_png_count;
            }
        }
    }

    void PrintTrialLiveSummary(const hd2::bench::TrialRecord& trial) const {
        if (!trial.valid_gt) {
            std::printf("[%s] #%02d [%s] 跳过: %s (未检测到稳态战备栏，可能不在战斗中/被干扰/菜单关闭操作)\n",
                        trial.timestamp.c_str(), trial.trial_id, trial.actual_backend.c_str(),
                        trial.invalid_reason.c_str());
            std::fflush(stdout);
            return;
        }

        if (trial.mode == hd2::bench::ProbeMode::BurstTimeline) {
            std::printf("[%s] #%02d [%s] BURST %zu帧 | GT=%zu项 (col0=%.0fpx) | held=%.0fms\n",
                        trial.timestamp.c_str(), trial.trial_id, trial.actual_backend.c_str(),
                        trial.frames.size(), trial.gt_items.size(), trial.gt_col0_x, trial.held_ms);
            if (!trial.frames.empty() && trial.frames.front().t_call_ms < 8.0 &&
                trial.frames.front().t_done_ms < 25.0 && trial.frames.front().settled_cold) {
                std::printf("    [提示] 第0帧 (done=%.1fms) 已处于完全展开态，确认游戏内战备栏是否设为始终显示。\n",
                            trial.frames.front().t_done_ms);
            }
            // Compact frame timeline bar
            std::printf("    时间轴: ");
            for (const auto& f : trial.frames) {
                const char tag = (f.grade_cold == hd2::bench::MatchGrade::Exact)
                                     ? (f.settled_cold ? 'S' : 'E')
                                     : (f.grade_cold == hd2::bench::MatchGrade::Partial
                                            ? 'P'
                                            : (f.grade_cold == hd2::bench::MatchGrade::Wrong ? 'W' : '.'));
                std::printf("%.0f:%c ", f.t_call_ms, tag);
            }
            std::printf("  (图例: .=空 P=漏行 W=错码 E=全对 S=全对+停稳)\n");
            std::printf("    里程碑: 首次非空 call@%.0fms | 首次全对 call@%.0fms (出结果=%.0fms) | 动画停稳 call@%.0fms\n",
                        trial.first_any_call_ms,
                        trial.first_exact_call_ms,
                        trial.first_exact_total_ms,
                        trial.first_settled_call_ms);
        } else {
            const auto& tf = trial.frames.front();
            std::printf("[%s] #%02d [%s] SINGLE 目标=%dms (实测call=%.1fms) | GT=%zu项 -> %s (%d项, dx=%+.1fpx, cap=%.1fms, rec=%.1fms, 总=%.1fms)\n",
                        trial.timestamp.c_str(), trial.trial_id, trial.actual_backend.c_str(),
                        trial.target_delay_ms, tf.t_call_ms, trial.gt_items.size(),
                        hd2::bench::MatchGradeToString(tf.grade_cold), tf.item_count_cold,
                        tf.dx_valid ? tf.dx_from_gt_px : 0.0f,
                        tf.cap_ms, tf.rec_ms_cold, tf.t_done_ms + tf.rec_ms_cold);
        }
        std::fflush(stdout);
    }

private:
    std::atomic<UINT> last_ctrl_hk_vk_{0};
};

// ---------------- Built-in Self-Test & Offline Replay Verification ----------------

int RunSelfTest(const std::filesystem::path& exe_dir) {
    int passed = 0;
    int failed = 0;
    auto check = [&](bool cond, const char* msg) {
        if (cond) {
            ++passed;
        } else {
            ++failed;
            std::printf("[FAIL] %s\n", msg);
        }
    };

    // 1. ClassifyAgainstGroundTruth tests
    std::vector<hd2::bench::ItemSignature> gt = {
        {"reinforce", "增援", "UDRLU", hd2::StratagemColor::Yellow, true, false, false, 0.95f},
        {"resupply", "重新补给", "DDUR", hd2::StratagemColor::Yellow, true, false, false, 0.94f},
        {"eagle_strafing_run", "机枪扫射", "URR", hd2::StratagemColor::Red, true, false, false, 0.96f},
    };
    check(hd2::bench::ClassifyAgainstGroundTruth({}, gt) == hd2::bench::MatchGrade::Miss, "Empty -> Miss");
    check(hd2::bench::ClassifyAgainstGroundTruth(gt, gt) == hd2::bench::MatchGrade::Exact, "Identical -> Exact");
    check(hd2::bench::ClassifyAgainstGroundTruth({gt[0], gt[2]}, gt) == hd2::bench::MatchGrade::Partial,
          "Ordered subset -> Partial");
    check(hd2::bench::ClassifyAgainstGroundTruth({gt[2], gt[0]}, gt) == hd2::bench::MatchGrade::Wrong,
          "Reordered subset -> Wrong");
    auto bad_code = gt;
    bad_code[1].code = "DDDD";
    check(hd2::bench::ClassifyAgainstGroundTruth(bad_code, gt) == hd2::bench::MatchGrade::Wrong,
          "Changed code -> Wrong");
    auto extra = gt;
    extra.push_back(gt[0]);
    check(hd2::bench::ClassifyAgainstGroundTruth(extra, gt) == hd2::bench::MatchGrade::Wrong,
          "Extra item -> Wrong");

    // 2. EstimateCol0X test with 2 rows + 1 noise blob
    std::vector<hd2::HudDebugBlob> blobs = {
        {240, 300, 268, 328, hd2::Direction::Up, 0.95f, 0.8f},
        {284, 300, 312, 328, hd2::Direction::Right, 0.95f, 0.8f},
        {328, 300, 356, 328, hd2::Direction::Right, 0.95f, 0.8f},
        {238, 410, 266, 438, hd2::Direction::Down, 0.94f, 0.8f},
        {282, 410, 310, 438, hd2::Direction::Down, 0.94f, 0.8f},
        {50, 900, 72, 922, hd2::Direction::Left, 0.70f, 0.3f},  // single noise blob -> ignored because row count=1
    };
    float est_x = 0.0f;
    check(hd2::bench::EstimateCol0X(blobs, 2160, est_x) && std::fabs(est_x - 239.0f) < 1.5f,
          "EstimateCol0X ignores single noise blob and returns ~239px");

    // 3. Synthetic Burst trials + aggregation + early-stop simulation
    std::vector<hd2::bench::TrialRecord> trials;
    for (int tid = 1; tid <= 4; ++tid) {
        hd2::bench::TrialRecord tr{};
        tr.trial_id = tid;
        tr.timestamp = "19:00:00.000";
        tr.mode = hd2::bench::ProbeMode::BurstTimeline;
        tr.actual_backend = "wgc_hdr";
        tr.full_width = 3840;
        tr.full_height = 2160;
        tr.held_ms = 420.0;
        const double offset = (tid == 4) ? 20.0 : 0.0;  // trial #4 opens 20ms slower
        for (int k = 0; k < 16; ++k) {
            hd2::bench::FrameEvalSummary f{};
            f.frame_index = k;
            f.t_call_ms = k * 20.0;
            f.cap_ms = 18.0;
            f.t_done_ms = f.t_call_ms + f.cap_ms;
            f.cap_ok = true;
            f.used_hdr = true;
            f.rec_ms_cold = 4.0;
            f.rec_ms_warm = 3.8;
            if (f.t_call_ms < 60.0 + offset) {
                // Miss
            } else if (f.t_call_ms < 80.0 + offset) {
                f.items_cold = {gt[0], gt[2]};
                f.items_warm = f.items_cold;
                f.item_count_cold = 2;
                f.item_count_warm = 2;
                f.has_col0_x_cold = true;
                f.col0_x_cold = 210.0f;  // dx = -30px
            } else if (f.t_call_ms < 100.0 + offset) {
                f.items_cold = gt;
                f.items_warm = gt;
                f.item_count_cold = 3;
                f.item_count_warm = 3;
                f.has_col0_x_cold = true;
                f.col0_x_cold = 230.0f;  // dx = -10px (Exact but not yet settled)
            } else {
                f.items_cold = gt;
                f.items_warm = gt;
                f.item_count_cold = 3;
                f.item_count_warm = 3;
                f.has_col0_x_cold = true;
                f.col0_x_cold = 240.0f;  // dx = 0px (Settled)
            }
            tr.frames.push_back(std::move(f));
        }
        hd2::bench::FinalizeTrialAnalysis(tr, nullptr, 240.0);
        check(tr.valid_gt && tr.gt_items.size() == 3, "Synthetic trial GT resolved to 3 items");
        check(std::fabs(tr.first_exact_call_ms - (80.0 + offset)) < 0.5, "Synthetic trial first_exact_call_ms accurate");
        check(std::fabs(tr.first_settled_call_ms - (100.0 + offset)) < 0.5, "Synthetic trial first_settled_call_ms accurate");
        check(tr.had_partial_frame && !tr.had_wrong_frame, "Synthetic trial detected Partial transition frame");
        trials.push_back(std::move(tr));
    }

    const auto rep = hd2::bench::BuildBackendAggregateReport(trials, "wgc_hdr");
    check(rep.burst_trials == 4, "Aggregate burst_trials == 4");
    check(rep.burst_trials_with_partial == 4, "All 4 trials recorded Partial transition");

    // Check D=80ms conservative sweep: 3/4 Exact (75%), 1/4 Partial (25%)
    bool found80 = false, found100 = false;
    for (const auto& bs : rep.conservative_sweep) {
        if (bs.target_delay_ms == 80) {
            found80 = true;
            check(bs.exact_cold == 3 && bs.partial_cold == 1, "Sweep D=80ms: 3 Exact, 1 Partial");
        }
        if (bs.target_delay_ms == 100) {
            found100 = true;
            check(bs.exact_cold == 4 && bs.settled_cold == 3, "Sweep D=100ms: 4 Exact, 3 Settled");
        }
    }
    check(found80 && found100, "Sweep buckets 80ms and 100ms present");

    // Check Early-Stop simulation: 1-frame hits Partial (0% Exact!), 2-frame-matching hits 100% Exact!
    bool checked_b1 = false, checked_b2 = false;
    for (const auto& es : rep.early_stop_sim) {
        if (es.start_delay_ms == 40 && !es.require_two_matching) {
            checked_b1 = true;
            check(es.partial == 4 && es.exact == 0, "EarlyStop 1-frame catches Partial hazard properly");
        }
        if (es.start_delay_ms == 40 && es.require_two_matching) {
            checked_b2 = true;
            check(es.exact == 4 && es.partial == 0, "EarlyStop 2-frame-confirm eliminates Partial hazard -> 100% Exact");
        }
    }
    check(checked_b1 && checked_b2, "EarlyStop strategies simulated");

    const std::string txt = hd2::bench::FormatReportText(trials, "Self-test synthetic run\n");
    const auto j = hd2::bench::BuildReportJson(trials, {{"self_test", true}});
    check(!txt.empty() && txt.find("100.0%") != std::string::npos, "Report text formatted");
    check(j.contains("summaries") && j["summaries"].contains("wgc_hdr"), "Report JSON structured");

    // 4. Verify stratagems.json loads cleanly
    const auto db_path = FindExistingFile({
        exe_dir / L"data" / L"stratagems.json",
        exe_dir.parent_path() / L"data" / L"stratagems.json",
    });
    if (!db_path.empty()) {
        hd2::StratagemDatabase db;
        std::string err;
        check(db.LoadFromFile(db_path, err) && !db.Entries().empty(), "StratagemDatabase loads cleanly");
    }

    std::printf("[SELF-TEST] passed=%d failed=%d\n", passed, failed);
    if (failed == 0) {
        std::printf("\n--- Sample Formatted Report (Synthetic Data) ---\n%s\n", txt.c_str());
    }
    return failed == 0 ? 0 : 1;
}

int RunOfflineReplayDir(const std::filesystem::path& exe_dir, const std::filesystem::path& dir) {
    RoMtaScope ro_mta;
    hd2::FastScreenCapturer loader;
    hd2::StratagemDatabase db;
    const auto db_path = FindExistingFile({
        exe_dir / L"data" / L"stratagems.json",
        exe_dir.parent_path() / L"data" / L"stratagems.json",
    });
    std::string err;
    if (db_path.empty() || !db.LoadFromFile(db_path, err)) {
        std::printf("[错误] 找不到 data/stratagems.json: %s\n", err.c_str());
        return 1;
    }

    std::vector<std::filesystem::path> pngs;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->is_regular_file(ec) && !ec && it->path().extension() == L".png") {
            const auto fn = it->path().filename().wstring();
            if (fn.rfind(L"hud_", 0) == 0) pngs.push_back(it->path());
        }
    }
    std::sort(pngs.begin(), pngs.end());
    std::printf("[REPLAY] 目录=%s | 找到 %zu 张 hud_*.png\n",
                hd2::WideToUtf8(dir.wstring()).c_str(), pngs.size());

    int ok_count = 0;
    std::vector<double> rec_times;
    for (const auto& p : pngs) {
        hd2::BgraImage img;
        if (!loader.LoadPng(p, img, err)) continue;
        // Infer full resolution from companion JSON if available, else default 3840x2160.
        int fw = 3840, fh = 2160;
        auto jp = p;
        jp.replace_extension(L".json");
        if (std::filesystem::exists(jp, ec)) {
            try {
                std::ifstream ifs(jp, std::ios::binary);
                nlohmann::json meta;
                ifs >> meta;
                fw = meta.value("full_width", fw);
                fh = meta.value("full_height", fh);
            } catch (...) {
            }
        }
        hd2::HudStratagemRecognizer rec;
        const auto res = rec.Recognize(img, fw, fh, db, false);
        float col0 = 0.0f;
        const bool has_c0 = hd2::bench::EstimateCol0X(res.debug_blobs, fh, col0);
        rec_times.push_back(res.elapsed_ms);
        if (!res.items.empty()) ++ok_count;
        std::printf("  %-52s items=%2zu blobs=%2d rec=%4.1fms col0=%s\n",
                    hd2::WideToUtf8(p.filename().wstring()).c_str(),
                    res.items.size(), res.detected_arrow_blobs, res.elapsed_ms,
                    has_c0 ? (std::to_string(static_cast<int>(std::lround(col0))) + "px").c_str() : "N/A");
    }
    if (!rec_times.empty()) {
        const auto dist = hd2::bench::SummarizeDistribution(rec_times);
        std::printf("[REPLAY] 完成: %d/%zu 含战备 | rec_ms P50=%.2fms P90=%.2fms Max=%.2fms\n",
                    ok_count, pngs.size(), dist.p50, dist.p90, dist.max_v);
    }
    return 0;
}

std::vector<int> ParseDelayList(const std::string& csv) {
    std::vector<int> out;
    std::stringstream ss(csv);
    std::string tok;
    while (std::getline(ss, tok, ',')) {
        const int v = std::atoi(tok.c_str());
        if (v >= 10 && v <= 400) out.push_back(v);
    }
    return out;
}

}  // namespace

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    DisableBackgroundTimerThrottling();
    TimerResScope timer_res;

    const auto exe_dir = ResolveExeDir();

    // Parse optional CLI flags
    bool cli_self_test = false;
    std::string cli_replay_dir;
    std::string cli_backend;
    std::string cli_mode;
    std::string cli_delays;
    int cli_burst_ms = 0;
    bool cli_any_window = false;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--self-test") {
            cli_self_test = true;
        } else if (arg == "--replay-dir" && i + 1 < argc) {
            cli_replay_dir = argv[++i];
        } else if (arg == "--backend" && i + 1 < argc) {
            cli_backend = argv[++i];
        } else if (arg == "--mode" && i + 1 < argc) {
            cli_mode = argv[++i];
        } else if (arg == "--delays" && i + 1 < argc) {
            cli_delays = argv[++i];
        } else if (arg == "--burst-ms" && i + 1 < argc) {
            cli_burst_ms = std::atoi(argv[++i]);
        } else if (arg == "--any-window") {
            cli_any_window = true;
        }
    }

    if (cli_self_test) {
        return RunSelfTest(exe_dir);
    }
    if (!cli_replay_dir.empty()) {
        return RunOfflineReplayDir(exe_dir, std::filesystem::path(hd2::Utf8ToWide(cli_replay_dir)));
    }

    SettleProbeApp app;
    app.exe_dir = exe_dir;
    app.session_dir = exe_dir / L"hud_settle_bench" / hd2::Utf8ToWide("session_" + TimeStampCompact());
    app.frames_dir = app.session_dir / L"frames";
    app.hd2_settings = hd2::ReadHd2UserSettings();

    // Load config.json (next to exe or workspace root)
    const auto cfg_path = FindExistingFile({
        exe_dir / L"config.json",
        exe_dir.parent_path() / L"config.json",
    });
    if (!cfg_path.empty()) {
        std::string cfg_err;
        hd2::LoadConfigFile(cfg_path, app.cfg, cfg_err);
    }

    // Load data/stratagems.json
    const auto db_path = FindExistingFile({
        exe_dir / L"data" / L"stratagems.json",
        exe_dir.parent_path() / L"data" / L"stratagems.json",
    });
    std::string db_err;
    if (db_path.empty() || !app.db.LoadFromFile(db_path, db_err)) {
        std::printf("[错误] 无法加载战备数据库 data/stratagems.json (%s)\n", db_err.c_str());
        return 1;
    }

    app.open_key_vk.store(app.cfg.open_key_vk != 0 ? app.cfg.open_key_vk : VK_LCONTROL);
    app.hold_mode.store(app.cfg.open_key_behavior != hd2::OpenKeyBehavior::Toggle);
    const hd2::Hd2UserSettings probe_hd2 = hd2::ReadHd2UserSettings();
    const hd2::CaptureBackend init_backend =
        (app.cfg.capture_backend == hd2::CaptureBackend::Auto)
            ? ((probe_hd2.found && probe_hd2.hdr_enabled) ? hd2::CaptureBackend::WgcHdr : hd2::CaptureBackend::GdiSafe)
            : app.cfg.capture_backend;
    app.backend.store(init_backend);
    app.only_in_game.store(!cli_any_window);

    if (cli_backend == "gdi") app.backend.store(hd2::CaptureBackend::GdiSafe);
    else if (cli_backend == "hdr" || cli_backend == "wgc") app.backend.store(hd2::CaptureBackend::WgcHdr);
    else if (cli_backend == "auto") {
        app.backend.store((probe_hd2.found && probe_hd2.hdr_enabled) ? hd2::CaptureBackend::WgcHdr
                                                                     : hd2::CaptureBackend::GdiSafe);
    }

    if (cli_mode == "single") app.probe_mode.store(hd2::bench::ProbeMode::SingleShot);
    else if (cli_mode == "burst") app.probe_mode.store(hd2::bench::ProbeMode::BurstTimeline);

    if (!cli_delays.empty()) {
        auto parsed = ParseDelayList(cli_delays);
        if (!parsed.empty()) app.single_shot_delays = std::move(parsed);
    }
    if (cli_burst_ms >= 280 && cli_burst_ms <= 800) {
        app.burst_duration_ms = cli_burst_ms;
    }

    SettleProbeApp::g_instance.store(&app, std::memory_order_release);
    SetConsoleCtrlHandler(SettleProbeApp::ConsoleCtrlHandler, TRUE);

    app.PrintBanner();

    std::thread hook_thr([&]() { app.HookThreadLoop(); });
    app.WorkerLoop();

    app.exit_flag.store(true, std::memory_order_release);
    const DWORD tid = app.hook_thread_id.load(std::memory_order_acquire);
    if (tid != 0) PostThreadMessageW(tid, WM_QUIT, 0, 0);
    if (hook_thr.joinable()) hook_thr.join();

    app.ExportReports(true);
    std::printf("\n[退出] 最终报告已导出:\n  - %s\n  - %s\n",
                hd2::WideToUtf8((app.session_dir / L"report.txt").wstring()).c_str(),
                hd2::WideToUtf8((app.session_dir / L"report.json").wstring()).c_str());
    std::fflush(stdout);

    SetConsoleCtrlHandler(SettleProbeApp::ConsoleCtrlHandler, FALSE);
    SettleProbeApp::g_instance.store(nullptr, std::memory_order_release);
    return 0;
}
