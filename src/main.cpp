#include "capture.hpp"
#include "config.hpp"
#include "crosshair_overlay.hpp"
#include "gamepad_engine.hpp"
#include "hd2_settings.hpp"
#include "hud_recognizer.hpp"
#include "input_engine.hpp"
#include "loadout_auto_equip.hpp"
#include "loadout_recognizer.hpp"
#include "settings_window.hpp"
#include "status_banner_overlay.hpp"
#include "stratagem_db.hpp"
#include "tray_icon.hpp"
#include "types.hpp"
#include "updater.hpp"
#include "version.hpp"
#include "wheel_overlay.hpp"
#include "wiki_icon_fetcher.hpp"

#include <nlohmann/json.hpp>
#include <windows.h>
#include <mmsystem.h>
#include <roapi.h>
#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr UINT kWmWikiSyncDone = WM_APP + 60;
constexpr UINT kWmHudScanDone = WM_APP + 61;
constexpr UINT kWmDebugSaveDone = WM_APP + 62;
constexpr UINT kWmLoadoutScanDone = WM_APP + 63;
constexpr UINT kWmWikiIconsDone = WM_APP + 64;
constexpr UINT kWmWikiIconsProgress = WM_APP + 65;
constexpr UINT kWmFgChanged = WM_APP + 66;
constexpr UINT kWmGamepadEvent = WM_APP + 67;
constexpr UINT kWmAutoEquipProgress = WM_APP + 68;
constexpr UINT kWmAutoEquipDone = WM_APP + 69;
constexpr UINT kWmUpdateCheckDone = WM_APP + 70;
constexpr UINT kWmUpdateProgress = WM_APP + 71;
constexpr UINT kWmUpdateStageDone = WM_APP + 72;
constexpr UINT_PTR kTimerMainTick = 1;
constexpr UINT_PTR kTimerHudPoll = 2;

void DisableBackgroundTimerThrottling() {
    // Opt out of Windows 11 background timer-resolution throttling & EcoQoS so
    // macro key timings and the open-wheel tick stay crisp while Helldivers 2 is foreground.
    constexpr ULONG kControlExecutionSpeed = 0x1;
    constexpr ULONG kControlIgnoreTimerRes = 0x4;
    PROCESS_POWER_THROTTLING_STATE pts{};
    pts.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    pts.ControlMask = kControlExecutionSpeed | kControlIgnoreTimerRes;
    pts.StateMask = 0;
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &pts, sizeof(pts));
}

struct ComScope {
    HRESULT hr = E_FAIL;
    ComScope() { hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED); }
    ~ComScope() {
        if (SUCCEEDED(hr)) CoUninitialize();
    }
    ComScope(const ComScope&) = delete;
    ComScope& operator=(const ComScope&) = delete;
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

HANDLE CreateHudHighResWaitTimer() {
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

std::filesystem::path ResolveBaseDir() {
    wchar_t buf[MAX_PATH]{};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::filesystem::path exe_dir = std::filesystem::path(buf).parent_path();
    // Support running directly from build/ during development as well as packaged root folder.
    if (std::filesystem::exists(exe_dir / L"ui" / L"index.html")) return exe_dir;
    if (std::filesystem::exists(exe_dir.parent_path() / L"ui" / L"index.html")) return exe_dir.parent_path();
    return exe_dir;
}

std::string TimeStampHms() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%02u:%02u:%02u", st.wHour, st.wMinute, st.wSecond);
    return std::string(buf);
}

std::string TimeStampFullMs() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04u-%02u-%02u %02u:%02u:%02u.%03u",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    return std::string(buf);
}

std::string TimeStampFileCompact() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04u%02u%02u_%02u%02u%02u_%03u",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    return std::string(buf);
}

wchar_t g_crash_log_path[MAX_PATH]{};
std::atomic<bool> g_crash_log_enabled{false};

LONG WINAPI UnhandledCrashFilter(EXCEPTION_POINTERS* ep) {
    if (g_crash_log_enabled.load(std::memory_order_acquire) && g_crash_log_path[0] != L'\0') {
        HANDLE h = CreateFileW(g_crash_log_path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            SYSTEMTIME st{};
            GetLocalTime(&st);
            const DWORD code = (ep && ep->ExceptionRecord) ? ep->ExceptionRecord->ExceptionCode : 0u;
            const void* addr = (ep && ep->ExceptionRecord) ? ep->ExceptionRecord->ExceptionAddress : nullptr;
            char line[192];
            const int n = std::snprintf(line, sizeof(line),
                                        "[%04u-%02u-%02u %02u:%02u:%02u.%03u] FATAL unhandled exception code=0x%08lX addr=%p\r\n",
                                        st.wYear, st.wMonth, st.wDay,
                                        st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                                        static_cast<unsigned long>(code),
                                        addr);
            if (n > 0) {
                DWORD written = 0;
                WriteFile(h, line, static_cast<DWORD>(n), &written, nullptr);
            }
            CloseHandle(h);
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

struct WikiSyncSharedState {
    std::atomic<bool> alive{true};
    std::atomic<bool> cancel{false};
    std::mutex mtx;
    hd2::WikiSyncResult res;
    hd2::StratagemDatabase db_snapshot;
};

struct WikiIconFetchSharedState {
    std::atomic<bool> alive{true};
    std::atomic<bool> cancel{false};
    std::atomic<int> progress_done{0};
    std::atomic<int> progress_total{0};
    std::mutex mtx;
    hd2::WikiIconFetchResult res;
};

struct AutoEquipSharedState {
    std::atomic<bool> alive{true};
    std::atomic<bool> cancel{false};
    std::atomic<int> step_done{0};
    std::atomic<int> step_total{0};
    std::mutex mtx;
    std::string status_text;
    std::string preset_name;
    HWND target_wnd = nullptr;
    hd2::AutoEquipResult res;
};

struct UpdateSharedState {
    std::atomic<bool> alive{true};
    std::atomic<bool> cancel{false};
    std::atomic<int> phase{0};
    std::atomic<uint64_t> downloaded_bytes{0};
    std::atomic<uint64_t> total_bytes{0};
    std::mutex mtx;
    bool manual_check = false;
    bool from_tray = false;
    hd2::UpdateCheckResult check_res;
    hd2::UpdateStageResult stage_res;
};

struct LoadoutScanRequest {
    HWND fg_wnd = nullptr;
    hd2::CaptureBackend backend = hd2::CaptureBackend::GdiSafe;
    hd2::RectI anchor_rect{};
    hd2::UiLanguage language = hd2::UiLanguage::ZhCn;
    std::shared_ptr<const hd2::StratagemDatabase> db;
    std::shared_ptr<const hd2::LoadoutRecognizer> loadout_rec;
};

struct LoadoutScanResponse {
    bool cap_ok = false;
    std::string cap_error;
    hd2::LoadoutScanResult res;
};

struct IconSaveJob {
    std::filesystem::path path;
    hd2::BgraImage image;
    uint64_t cache_gen = 0;
};

std::string SafeJsonString(const nlohmann::json& j, const char* key, const std::string& fallback = "") {
    if (!j.is_object()) return fallback;
    auto it = j.find(key);
    return (it != j.end() && it->is_string()) ? it->get<std::string>() : fallback;
}

float SafeJsonFloat(const nlohmann::json& j, const char* key, float fallback) {
    if (!j.is_object()) return fallback;
    auto it = j.find(key);
    if (it == j.end() || !it->is_number()) return fallback;
    const double v = it->get<double>();
    return std::isfinite(v) ? static_cast<float>(v) : fallback;
}

constexpr uint64_t kMinBitBltGapMs = 260;
constexpr uint64_t kSyncPulseDurationMs = 260;
constexpr uint64_t kUnverifiedRecoveryPollMs = 600;
constexpr int kMaxUnverifiedRecoveryScans = 15;

struct DiscoveredUnknown {
    std::string code;
    hd2::StratagemColor color = hd2::StratagemColor::Yellow;
};

struct HudScanRequest {
    uint64_t wheel_session_id = 0;
    uint64_t wheel_opened_tick = 0;
    bool has_wheel_opened_tp = false;
    std::chrono::steady_clock::time_point wheel_opened_tp{};
    bool has_capture_not_before = false;
    std::chrono::steady_clock::time_point capture_not_before{};
    HWND fg_wnd = nullptr;
    hd2::CaptureBackend backend = hd2::CaptureBackend::GdiSafe;
    bool from_wheel_open = false;
    bool only_in_game = true;
    int attempt_num = 0;
    bool save_debug_capture = false;
    bool force_disruptor_mode = false;
    float roi_w = 0.26f;
    float roi_h = 0.66f;
    int hud_settle_delay_ms = 125;
    std::shared_ptr<const hd2::StratagemDatabase> db;
};

struct HudScanResponse {
    uint64_t wheel_session_id = 0;
    bool from_wheel_open = false;
    bool cancelled = false;
    bool capture_attempted = false;
    uint64_t capture_start_tick = 0;
    std::chrono::steady_clock::time_point capture_start_tp{};
    double settle_waited_ms = 0.0;
    int attempt_num = 0;
    bool used_hdr = false;
    bool cap_ok = false;
    double cap_elapsed_ms = 0.0;
    std::string cap_error;
    hd2::HudRecognitionResult rec;
};

struct DebugItemSummary {
    std::string id;
    std::string name_zh;
    std::string name_en;
    std::string code;
    std::string color;
    bool db_verified = false;
    bool fuzzy_repaired = false;
    bool unknown_new = false;
    float min_arrow_score = 0.0f;
};

struct DebugCaptureJob {
    bool from_wheel_open = false;
    bool used_hdr = false;
    hd2::CaptureBackend configured_backend = hd2::CaptureBackend::GdiSafe;
    int full_width = 0;
    int full_height = 0;
    double capture_ms = 0.0;
    double recognize_ms = 0.0;
    int hud_settle_delay_ms = 125;
    uint64_t wheel_held_ms = 0;
    int scan_pixels = 0;
    int mask_pixels = 0;
    float mean_lum = 0.0f;
    int p50_lum = 0;
    int p90_lum = 0;
    int p99_lum = 0;
    int detected_arrow_blobs = 0;
    int candidate_rows = 0;
    hd2::BgraImage image;
    std::vector<DebugItemSummary> items;
    std::vector<hd2::HudDebugBlob> debug_blobs;
};

struct DebugSaveDoneEvent {
    std::string backend_tag;
    size_t item_count = 0;
    int detected_blobs = 0;
    double mask_ratio = 0.0;
    int p90_lum = 0;
    std::string stem;
    int total_debug_files = 0;
};

class Application {
public:
    std::filesystem::path base_dir;
    std::filesystem::path exe_path;
    std::filesystem::path config_path;
    std::filesystem::path log_path;
    std::filesystem::path db_path;
    std::filesystem::path icon_cache_dir;
    std::filesystem::path wiki_icons_dir;
    std::filesystem::path debug_capture_dir;
    std::filesystem::path html_path;

    hd2::AppConfig cfg;
    hd2::StratagemDatabase db;
    std::shared_ptr<const hd2::StratagemDatabase> db_snapshot;
    hd2::FastScreenCapturer capturer;
    hd2::LoadoutRecognizer loadout_rec;
    std::shared_ptr<const hd2::LoadoutRecognizer> loadout_snapshot;
    hd2::WheelOverlay overlay;
    hd2::CrosshairOverlay crosshair;
    hd2::StatusBannerOverlay status_banner;
    hd2::InputEngine input;
    hd2::GamepadEngine gamepad;
    hd2::SettingsWindow settings_wnd;
    hd2::TrayIcon tray;
    hd2::RadialWheelTracker tracker;

    bool is_elevated = false;
    bool fg_access_denied = false;
    bool fg_access_denied_logged = false;
    hd2::Hd2UserSettings hd2_settings{};
    std::string config_load_warning;
    bool wheel_active = false;
    bool wheel_preview_mode = false;
    float preview_wheel_scale = 1.0f;
    float preview_wheel_opacity = 0.88f;
    float preview_wheel_deadzone = 30.0f;
    hd2::WheelSourceMode preview_wheel_mode = hd2::WheelSourceMode::DynamicHud;
    bool crosshair_preview_mode = false;
    hd2::CrosshairConfig preview_crosshair_cfg{};
    uint64_t wheel_session_id = 0;
    uint64_t wheel_opened_tick = 0;
    std::chrono::steady_clock::time_point wheel_opened_tp{};
    uint64_t preview_end_tick = 0;
    uint64_t crosshair_preview_end_tick = 0;
    uint64_t status_banner_hide_tick = 0;
    bool aim_rmb_held = false;
    bool aim_mmb_suppressed = false;
    bool gp_aim_lt_held = false;
    bool wheel_opened_by_gamepad = false;
    float gp_last_valid_vx = 0.0f;
    float gp_last_valid_vy = 0.0f;
    uint64_t gp_last_valid_stick_tick = 0;
    bool pending_hud_refresh = false;
    bool hud_scan_in_flight = false;
    bool loadout_scan_in_flight = false;
    bool wheel_hidden_for_scan = false;
    int hud_scan_attempts = 0;
    int bg_poll_drop_streak = 0;
    std::chrono::steady_clock::time_point next_hud_scan_tp{};
    bool has_last_hud_capture_tp = false;
    std::chrono::steady_clock::time_point last_hud_capture_tp{};
    bool last_hud_capture_from_wheel = false;
    hd2::DisruptorRuntimeState disruptor_state{};
    bool active_items_are_disruptor = false;
    hd2::WheelSyncState wheel_sync_state = hd2::WheelSyncState::StaticReady;
    uint64_t sync_pulse_start_tick = 0;
    bool sync_items_changed = false;
    bool deferred_live_update = false;
    bool dirty_render = false;
    bool force_render = false;
    int last_rendered_sector = -2;
    size_t last_rendered_item_count = 0;
    float last_rendered_vx = 0.0f;
    float last_rendered_vy = 0.0f;
    uint64_t last_render_tick = 0;

    UINT current_main_timer_ms = 0;
    bool hud_poll_timer_armed = false;

    std::vector<hd2::WheelItem> active_items;
    std::vector<hd2::WheelItem> cached_hud_items;
    std::vector<hd2::WheelItem> mission_pinned_items;
    uint64_t cached_hud_tick = 0;
    uint64_t mission_pinned_tick = 0;

    std::vector<hd2::Direction> last_called_code;
    std::string last_called_name_zh;
    std::string last_called_name_en;

    double last_capture_ms = 0.0;
    double last_hud_ms = 0.0;
    int cached_icon_count = 0;
    int wiki_icon_count = 0;
    int debug_capture_count = 0;
    uint64_t last_poll_debug_save_tick = 0;
    int last_poll_debug_item_count = -1;
    bool last_game_fg = false;
    bool last_settings_visible = false;
    uint64_t game_fg_since_tick = 0;
    uint64_t game_bg_since_tick = 0;
    bool wgc_idle_released = false;

    std::vector<DiscoveredUnknown> unknown_discovered;
    std::mutex logs_mtx;
    std::deque<std::string> logs;

    std::atomic<bool> wiki_sync_busy{false};
    std::shared_ptr<WikiSyncSharedState> wiki_state = std::make_shared<WikiSyncSharedState>();
    std::thread wiki_sync_thread;
    std::atomic<bool> wiki_icons_busy{false};
    std::shared_ptr<WikiIconFetchSharedState> wiki_icons_state = std::make_shared<WikiIconFetchSharedState>();
    std::thread wiki_icons_thread;
    std::atomic<bool> auto_equip_busy{false};
    std::shared_ptr<AutoEquipSharedState> auto_equip_state = std::make_shared<AutoEquipSharedState>();
    std::thread auto_equip_thread;

    std::atomic<bool> update_checking{false};
    std::atomic<bool> update_downloading{false};
    std::shared_ptr<UpdateSharedState> update_state = std::make_shared<UpdateSharedState>();
    std::thread update_thread;
    bool update_checked_once = false;
    bool update_last_check_ok = false;
    bool update_available = false;
    std::string update_last_error;
    hd2::ReleaseInfo latest_release{};
    std::string post_update_toast;

    // Dedicated background HUD + Loadout capture & recognition worker (keeps main UI & hook thread 0-block!)
    std::mutex hud_worker_mtx;
    std::condition_variable hud_worker_cv;
    bool hud_worker_stop = false;
    std::atomic<bool> hud_worker_stop_atomic{false};
    std::atomic<uint64_t> active_wheel_session_id{0};
    HANDLE hud_wait_wake_event = nullptr;
    bool hud_req_pending = false;
    bool loadout_req_pending = false;
    bool hud_release_dxgi_req = false;
    HudScanRequest pending_hud_req;
    LoadoutScanRequest pending_loadout_req;
    std::deque<HudScanResponse> completed_hud_resps;
    std::deque<LoadoutScanResponse> completed_loadout_resps;
    std::thread hud_worker_thread;

    // Dedicated low-priority background PNG & debug archiver (keeps hook thread free of WIC disk I/O!)
    std::mutex debug_worker_mtx;
    std::condition_variable debug_worker_cv;
    std::mutex debug_fs_mtx;
    std::mutex icon_fs_mtx;
    std::atomic<uint64_t> icon_cache_gen{0};
    bool debug_worker_stop = false;
    std::deque<IconSaveJob> icon_save_queue;
    std::deque<DebugCaptureJob> debug_save_queue;
    std::deque<DebugSaveDoneEvent> debug_done_events;
    std::thread debug_worker_thread;

    void RefreshDbSnapshot() {
        db_snapshot = std::make_shared<hd2::StratagemDatabase>(db);
    }

    void RefreshLoadoutSnapshot() {
        loadout_snapshot = std::make_shared<hd2::LoadoutRecognizer>(loadout_rec);
    }

    void EnqueueIconSaveJob(std::filesystem::path path, hd2::BgraImage image) {
        if (path.empty() || image.Empty()) return;
        const uint64_t gen = icon_cache_gen.load(std::memory_order_acquire);
        {
            std::lock_guard<std::mutex> lk(debug_worker_mtx);
            if (debug_worker_stop) return;
            icon_save_queue.push_back({std::move(path), std::move(image), gen});
        }
        debug_worker_cv.notify_one();
    }

    void StartBackgroundWorkers() {
        HWND notify_hwnd = settings_wnd.Handle();
        hud_worker_stop_atomic.store(false, std::memory_order_release);
        if (!hud_wait_wake_event) {
            hud_wait_wake_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        }
        {
            std::lock_guard<std::mutex> lk(hud_worker_mtx);
            hud_worker_stop = false;
        }
        {
            std::lock_guard<std::mutex> lk(debug_worker_mtx);
            debug_worker_stop = false;
        }
        debug_worker_thread = std::thread(&Application::DebugSaveWorkerLoop, this, notify_hwnd);
        hud_worker_thread = std::thread(&Application::HudScanWorkerLoop, this, notify_hwnd);
    }

    void StopBackgroundWorkers() {
        hud_worker_stop_atomic.store(true, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lk(hud_worker_mtx);
            hud_worker_stop = true;
            hud_req_pending = false;
            loadout_req_pending = false;
        }
        if (hud_wait_wake_event) SetEvent(hud_wait_wake_event);
        hud_worker_cv.notify_all();
        if (hud_worker_thread.joinable()) hud_worker_thread.join();
        if (hud_wait_wake_event) {
            CloseHandle(hud_wait_wake_event);
            hud_wait_wake_event = nullptr;
        }

        {
            std::lock_guard<std::mutex> lk(debug_worker_mtx);
            debug_worker_stop = true;
            icon_save_queue.clear();
            debug_save_queue.clear();
        }
        debug_worker_cv.notify_all();
        if (debug_worker_thread.joinable()) debug_worker_thread.join();
    }

    void RequestWorkerReleaseCaptureSession() {
        {
            std::lock_guard<std::mutex> lk(hud_worker_mtx);
            hud_release_dxgi_req = true;
        }
        hud_worker_cv.notify_one();
    }

    bool IsEn() const { return hd2::IsEnglish(cfg.language); }
    const char* Tr(const char* zh, const char* en) const { return IsEn() ? en : zh; }
    const wchar_t* TrW(const wchar_t* zh, const wchar_t* en) const { return IsEn() ? en : zh; }

    std::wstring SettingsWindowTitle() const {
        return TrW(L"HD2 战备轮盘助手 — 设置面板", L"HD2 Stratagem Wheel — Settings");
    }

    void ApplyLanguageToNativeUi() {
        settings_wnd.SetTitle(SettingsWindowTitle());
        tray.SetLanguage(cfg.language);
        if (wheel_active) {
            RenderWheel();
        }
    }

    void SyncFileLoggingFlag() const {
        g_crash_log_enabled.store(cfg.enable_file_logging, std::memory_order_release);
    }

    uint64_t GetDiskLogBytes() {
        std::lock_guard<std::mutex> lk(logs_mtx);
        if (log_path.empty()) return 0;
        std::error_code ec;
        uint64_t total = 0;
        if (std::filesystem::exists(log_path, ec) && !ec) {
            const auto sz = std::filesystem::file_size(log_path, ec);
            if (!ec) total += sz;
        }
        auto backup = log_path;
        backup += L".old";
        if (std::filesystem::exists(backup, ec) && !ec) {
            const auto sz = std::filesystem::file_size(backup, ec);
            if (!ec) total += sz;
        }
        return total;
    }

    bool ClearDiskLogs() {
        std::lock_guard<std::mutex> lk(logs_mtx);
        if (log_path.empty()) return false;
        bool removed = false;
        std::error_code ec;
        if (std::filesystem::remove(log_path, ec) && !ec) removed = true;
        auto backup = log_path;
        backup += L".old";
        if (std::filesystem::remove(backup, ec) && !ec) removed = true;
        return removed;
    }

    void AppendDiskLogLocked(const std::string& line) {
        if (!cfg.enable_file_logging || log_path.empty()) return;
        std::error_code ec;
        constexpr uintmax_t kMaxLogBytes = 512u * 1024u;
        if (std::filesystem::exists(log_path, ec) &&
            std::filesystem::file_size(log_path, ec) > kMaxLogBytes && !ec) {
            auto backup = log_path;
            backup += L".old";
            MoveFileExW(log_path.c_str(), backup.c_str(), MOVEFILE_REPLACE_EXISTING);
        }
        std::ofstream ofs(log_path, std::ios::binary | std::ios::app);
        if (ofs) {
            ofs << "[" << TimeStampFullMs() << "] " << line << "\r\n";
        }
    }

    void AppendDiskLog(const std::string& msg) {
        std::lock_guard<std::mutex> lk(logs_mtx);
        AppendDiskLogLocked(msg);
    }

    void AddLog(const std::string& msg) {
        std::lock_guard<std::mutex> lk(logs_mtx);
        logs.push_back("[" + TimeStampHms() + "] " + msg);
        while (logs.size() > 80) logs.pop_front();
        AppendDiskLogLocked(msg);
    }

    bool IsGameAllowed(HWND* out_hwnd = nullptr) const {
        HWND fg = nullptr;
        const bool is_hd2 = hd2::InputEngine::IsForegroundHelldivers2(&fg);
        if (out_hwnd) *out_hwnd = fg;
        return !cfg.only_in_game || is_hd2;
    }

    std::vector<hd2::WheelItem> BuildLoadout4Plus6Items() const {
        std::vector<hd2::WheelItem> items;
        auto push_id = [&](const std::string& id) {
            if (id.empty()) return;
            const hd2::StratagemEntry* e = db.FindById(id);
            if (!e) return;
            hd2::WheelItem it{};
            it.stratagem_id = e->id;
            it.name_zh = e->name_zh;
            it.name_en = e->name_en;
            it.display_name = e->DisplayName(cfg.language);
            it.code = e->code;
            it.color = e->color;
            it.db_verified = true;
            if (const auto* cached = loadout_rec.GetCachedIcon(e->id)) {
                it.icon = *cached;
            }
            items.push_back(std::move(it));
        };
        for (const auto& id : cfg.loadout_slots) push_id(id);
        for (const auto& cs : cfg.custom_slots) push_id(cs.stratagem_id);
        return items;
    }

    void ComputeAdaptiveHudRoi(HWND fg_wnd, float& roi_w, float& roi_h) const {
        roi_w = 0.26f;
        roi_h = 0.66f;
        const float hud_sc = std::clamp(hd2_settings.hud_scale, 0.50f, 1.50f);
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
                    // 4:3 / 16:10 narrow screens need slightly wider horizontal ROI so 8-9 arrow codes don't clip.
                    roi_w = std::max(roi_w, std::clamp(0.26f * (1.7778f / aspect), 0.28f, 0.36f));
                } else if (aspect > 2.6f) {
                    // 32:9 super-ultrawide: if HD2 centers HUD into 16:9 safe area, 26% cuts it off -> widen ROI.
                    roi_w = std::max(roi_w, 0.38f);
                }
            }
        }
    }

    void DispatchHudScanAsync(HWND fg_wnd, bool from_wheel_open) {
        if (hud_scan_in_flight) return;

        float roi_w = 0.26f;
        float roi_h = 0.66f;
        ComputeAdaptiveHudRoi(fg_wnd, roi_w, roi_h);

        const auto now_tp = std::chrono::steady_clock::now();
        const uint64_t now = GetTickCount64();
        const bool overlaps_hud = wheel_active && !wheel_hidden_for_scan &&
                                  overlay.OverlapsHudRoi(fg_wnd, roi_w, roi_h);

        int64_t desired_wait_ms = 0;
        if (from_wheel_open && pending_hud_refresh && next_hud_scan_tp > now_tp) {
            const auto rem_us = std::chrono::duration_cast<std::chrono::microseconds>(
                                    next_hud_scan_tp - now_tp).count();
            desired_wait_ms = (rem_us + 999) / 1000;
        }
        const int64_t since_last_ms =
            has_last_hud_capture_tp
                ? std::chrono::duration_cast<std::chrono::milliseconds>(now_tp - last_hud_capture_tp).count()
                : 0;

        // Enforce a calm cooldown between consecutive desktop readbacks so rapid Ctrl taps
        // never spam DWM/GDI BitBlt over a 4K HDR DX12 borderless game, while dispatching normal
        // wheel-open settles straight to the worker's high-resolution timer (zero 16ms WM_TIMER jitter!).
        const auto sched = hd2::EvaluateHudScanDispatchSchedule(
            from_wheel_open,
            hud_scan_attempts,
            last_hud_capture_from_wheel,
            desired_wait_ms,
            has_last_hud_capture_tp,
            since_last_ms,
            static_cast<int64_t>(kMinBitBltGapMs),
            overlaps_hud);

        auto effective_tp = (from_wheel_open && pending_hud_refresh && next_hud_scan_tp > now_tp)
                                ? next_hud_scan_tp
                                : now_tp;
        const bool exempt_from_poll_gap = from_wheel_open && (hud_scan_attempts == 0) && !last_hud_capture_from_wheel;
        if (!exempt_from_poll_gap && has_last_hud_capture_tp) {
            const auto min_allowed_tp = last_hud_capture_tp + std::chrono::milliseconds(kMinBitBltGapMs);
            if (effective_tp < min_allowed_tp) effective_tp = min_allowed_tp;
        }

        if (!sched.dispatch_now) {
            if (from_wheel_open) {
                next_hud_scan_tp = effective_tp;
            }
            return;
        }

        // Only hide wheel briefly before capture on narrow aspect ratios (e.g. 4:3 / 16:10 at high scale)
        // where the centered wheel actually overlaps the top-left HUD region.
        // Schedule one 16ms tick instead of calling Sleep(16) so the hook thread never stalls.
        if (overlaps_hud) {
            if (wheel_sync_state == hd2::WheelSyncState::Unverified) {
                // Avoid periodic wheel flicker during calm jammer-recovery polls on narrow aspect ratios.
                pending_hud_refresh = false;
                return;
            }
            // Clear pixels to transparent without SW_HIDE so DWM/MPO state stays steady.
            overlay.ClearToTransparent();
            wheel_hidden_for_scan = true;
            next_hud_scan_tp = now_tp + std::chrono::milliseconds(16);
            return;
        }

        if (!db_snapshot) RefreshDbSnapshot();
        HudScanRequest req{};
        req.wheel_session_id = from_wheel_open ? wheel_session_id : 0;
        req.wheel_opened_tick = from_wheel_open ? wheel_opened_tick : 0;
        req.has_wheel_opened_tp = from_wheel_open;
        req.wheel_opened_tp = wheel_opened_tp;
        req.has_capture_not_before = from_wheel_open && (effective_tp > now_tp);
        req.capture_not_before = effective_tp;
        req.fg_wnd = fg_wnd;
        req.backend = cfg.capture_backend;
        req.from_wheel_open = from_wheel_open;
        req.only_in_game = cfg.only_in_game;
        req.attempt_num = from_wheel_open ? (hud_scan_attempts + 1) : 0;
        req.save_debug_capture = cfg.debug_save_hud_captures;
        req.force_disruptor_mode = disruptor_state.IsStickyActive(now);
        req.roi_w = roi_w;
        req.roi_h = roi_h;
        req.hud_settle_delay_ms = cfg.hud_settle_delay_ms;
        req.db = db_snapshot;

        if (from_wheel_open) ++hud_scan_attempts;
        hud_scan_in_flight = true;
        {
            std::lock_guard<std::mutex> lk(hud_worker_mtx);
            pending_hud_req = std::move(req);
            hud_req_pending = true;
        }
        hud_worker_cv.notify_one();
    }

    void EnqueueDebugCaptureJob(DebugCaptureJob job) {
        {
            std::lock_guard<std::mutex> lk(debug_worker_mtx);
            if (debug_worker_stop) return;
            // Keep at most 2 pending debug frames in memory so rapid triggers never bloat RAM.
            while (debug_save_queue.size() >= 2) debug_save_queue.pop_front();
            debug_save_queue.push_back(std::move(job));
        }
        debug_worker_cv.notify_one();
    }

    void HudScanWorkerLoop(HWND notify_hwnd) {
        RoMtaScope ro_mta;
        hd2::FastScreenCapturer worker_cap;
        hd2::HudStratagemRecognizer worker_rec;
        HANDLE wait_timer = CreateHudHighResWaitTimer();

        auto wait_until_capture_deadline = [&](uint64_t expected_session,
                                               std::chrono::steady_clock::time_point target_tp) -> bool {
            while (true) {
                if (hud_worker_stop_atomic.load(std::memory_order_acquire)) return false;
                if (active_wheel_session_id.load(std::memory_order_acquire) != expected_session) return false;
                const auto now_tp = std::chrono::steady_clock::now();
                if (now_tp >= target_tp) return true;
                const auto rem_us = std::chrono::duration_cast<std::chrono::microseconds>(target_tp - now_tp).count();
                if (rem_us <= 400) {
                    SwitchToThread();
                    continue;
                }
                if (wait_timer && hud_wait_wake_event) {
                    LARGE_INTEGER due{};
                    due.QuadPart = -rem_us * 10LL;
                    if (SetWaitableTimer(wait_timer, &due, 0, nullptr, nullptr, FALSE)) {
                        HANDLE handles[2] = {hud_wait_wake_event, wait_timer};
                        const DWORD timeout_ms = static_cast<DWORD>(std::min<int64_t>(rem_us / 1000 + 50, 2000));
                        const DWORD wr = WaitForMultipleObjects(2, handles, FALSE, timeout_ms);
                        if (wr == WAIT_OBJECT_0) {
                            CancelWaitableTimer(wait_timer);
                        }
                        continue;
                    }
                }
                if (hud_wait_wake_event) {
                    WaitForSingleObject(hud_wait_wake_event, static_cast<DWORD>(std::max<int64_t>(1, rem_us / 1000)));
                } else {
                    Sleep(static_cast<DWORD>(std::max<int64_t>(1, rem_us / 1000)));
                }
            }
        };

        while (true) {
            HudScanRequest req{};
            LoadoutScanRequest lreq{};
            bool do_scan = false;
            bool do_loadout = false;
            bool do_release_dxgi = false;
            {
                std::unique_lock<std::mutex> lk(hud_worker_mtx);
                hud_worker_cv.wait(lk, [&]() {
                    return hud_worker_stop || hud_req_pending || loadout_req_pending || hud_release_dxgi_req;
                });
                if (hud_worker_stop) break;
                if (hud_release_dxgi_req) {
                    hud_release_dxgi_req = false;
                    do_release_dxgi = true;
                }
                if (hud_req_pending) {
                    req = std::move(pending_hud_req);
                    hud_req_pending = false;
                    do_scan = true;
                } else if (loadout_req_pending) {
                    lreq = std::move(pending_loadout_req);
                    loadout_req_pending = false;
                    do_loadout = true;
                }
            }

            if (do_release_dxgi) {
                worker_cap.ReleaseCaptureSession();
            }

            if (do_loadout) {
                // F8 loadout screen is always a dark Hellpod UI; use GdiSafe directly without
                // disturbing the persistent HUD WGC HDR session or allocating a 4K staging buffer.
                const auto cap = worker_cap.CaptureFullFrame(lreq.fg_wnd, hd2::CaptureBackend::GdiSafe);
                LoadoutScanResponse lresp{};
                lresp.cap_ok = cap.ok && !cap.image.Empty();
                lresp.cap_error = cap.error;
                if (lresp.cap_ok && lreq.db && lreq.loadout_rec) {
                    lresp.res = lreq.loadout_rec->RecognizeLoadout(
                        cap.image, lreq.anchor_rect, *lreq.db, lreq.language);
                }
                {
                    std::lock_guard<std::mutex> lk(hud_worker_mtx);
                    completed_loadout_resps.push_back(std::move(lresp));
                }
                if (notify_hwnd) PostMessageW(notify_hwnd, kWmLoadoutScanDone, 0, 0);
                continue;
            }

            if (!do_scan) continue;

            if (req.from_wheel_open && req.has_capture_not_before) {
                const bool ready = wait_until_capture_deadline(req.wheel_session_id, req.capture_not_before);
                const bool still_allowed = ready &&
                                           (!req.only_in_game || hd2::InputEngine::IsForegroundHelldivers2());
                if (!still_allowed) {
                    HudScanResponse cancel_resp{};
                    cancel_resp.wheel_session_id = req.wheel_session_id;
                    cancel_resp.from_wheel_open = true;
                    cancel_resp.cancelled = true;
                    cancel_resp.capture_attempted = false;
                    cancel_resp.attempt_num = req.attempt_num;
                    {
                        std::lock_guard<std::mutex> lk(hud_worker_mtx);
                        completed_hud_resps.push_back(std::move(cancel_resp));
                    }
                    if (notify_hwnd) PostMessageW(notify_hwnd, kWmHudScanDone, 0, 0);
                    continue;
                }
            }

            if (req.backend == hd2::CaptureBackend::GdiSafe) {
                worker_cap.ReleaseCaptureSession();
            }

            const auto cap_start_tp = std::chrono::steady_clock::now();
            const uint64_t cap_start_tick = GetTickCount64();
            auto cap = worker_cap.CaptureHudRoi(req.fg_wnd, req.roi_w, req.roi_h, req.backend);
            HudScanResponse resp{};
            resp.wheel_session_id = req.wheel_session_id;
            resp.from_wheel_open = req.from_wheel_open;
            resp.cancelled = false;
            resp.capture_attempted = true;
            resp.capture_start_tick = cap_start_tick;
            resp.capture_start_tp = cap_start_tp;
            resp.settle_waited_ms = (req.from_wheel_open && req.has_wheel_opened_tp)
                                        ? std::chrono::duration<double, std::milli>(cap_start_tp - req.wheel_opened_tp).count()
                                        : 0.0;
            resp.attempt_num = req.attempt_num;
            resp.used_hdr = cap.used_hdr;
            resp.cap_ok = cap.ok && !cap.image.Empty();
            resp.cap_elapsed_ms = cap.elapsed_ms;
            resp.cap_error = cap.error;

            bool queue_debug = false;
            DebugCaptureJob dbg{};

            if (resp.cap_ok && req.db) {
                resp.rec = worker_rec.Recognize(cap.image, cap.full_width, cap.full_height,
                                                *req.db, req.force_disruptor_mode);

                if (req.save_debug_capture) {
                    const uint64_t now_tick = GetTickCount64();
                    const int n_items = static_cast<int>(resp.rec.items.size());
                    const bool should_save = req.from_wheel_open ||
                                             ((now_tick - last_poll_debug_save_tick) >= 3000 &&
                                              (n_items == 0 || n_items != last_poll_debug_item_count));
                    if (should_save) {
                        if (!req.from_wheel_open) {
                            last_poll_debug_save_tick = now_tick;
                            last_poll_debug_item_count = n_items;
                        }
                        dbg.from_wheel_open = req.from_wheel_open;
                        dbg.used_hdr = cap.used_hdr;
                        dbg.configured_backend = req.backend;
                        dbg.full_width = cap.full_width;
                        dbg.full_height = cap.full_height;
                        dbg.capture_ms = cap.elapsed_ms;
                        dbg.recognize_ms = resp.rec.elapsed_ms;
                        dbg.hud_settle_delay_ms = req.hud_settle_delay_ms;
                        dbg.wheel_held_ms = (req.from_wheel_open && req.has_wheel_opened_tp)
                                                ? static_cast<uint64_t>(std::max<int64_t>(
                                                      0, std::chrono::duration_cast<std::chrono::milliseconds>(
                                                             std::chrono::steady_clock::now() - req.wheel_opened_tp).count()))
                                                : 0;
                        dbg.scan_pixels = resp.rec.scan_pixels;
                        dbg.mask_pixels = resp.rec.mask_pixels;
                        dbg.mean_lum = resp.rec.mean_lum;
                        dbg.p50_lum = resp.rec.p50_lum;
                        dbg.p90_lum = resp.rec.p90_lum;
                        dbg.p99_lum = resp.rec.p99_lum;
                        dbg.detected_arrow_blobs = resp.rec.detected_arrow_blobs;
                        dbg.candidate_rows = resp.rec.candidate_rows;
                        dbg.image = std::move(cap.image);
                        dbg.debug_blobs = std::move(resp.rec.debug_blobs);
                        dbg.items.reserve(resp.rec.items.size());
                        for (const auto& it : resp.rec.items) {
                            dbg.items.push_back({
                                it.stratagem_id,
                                it.name_zh,
                                it.name_en,
                                hd2::CodeToString(it.code),
                                hd2::ColorToString(it.color),
                                it.db_verified,
                                it.fuzzy_repaired,
                                it.unknown_new,
                                it.min_arrow_score,
                            });
                        }
                        queue_debug = true;
                    }
                }
            }

            // Deliver recognition result to main thread FIRST (zero wait for PNG compression!).
            {
                std::lock_guard<std::mutex> lk(hud_worker_mtx);
                completed_hud_resps.push_back(std::move(resp));
            }
            if (notify_hwnd) PostMessageW(notify_hwnd, kWmHudScanDone, 0, 0);

            if (queue_debug) {
                EnqueueDebugCaptureJob(std::move(dbg));
            }
        }

        if (wait_timer) CloseHandle(wait_timer);
        worker_cap.ReleaseCaptureSession();
        worker_cap.ReleaseGdiCache();
    }

    void DebugSaveWorkerLoop(HWND notify_hwnd) {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        RoMtaScope ro_mta;
        hd2::FastScreenCapturer png_saver;

        while (true) {
            IconSaveJob icon_job{};
            DebugCaptureJob job{};
            bool has_icon_job = false;
            bool has_debug_job = false;
            {
                std::unique_lock<std::mutex> lk(debug_worker_mtx);
                debug_worker_cv.wait(lk, [&]() {
                    return debug_worker_stop || !icon_save_queue.empty() || !debug_save_queue.empty();
                });
                if (debug_worker_stop) break;
                if (!icon_save_queue.empty()) {
                    icon_job = std::move(icon_save_queue.front());
                    icon_save_queue.pop_front();
                    has_icon_job = true;
                } else if (!debug_save_queue.empty()) {
                    job = std::move(debug_save_queue.front());
                    debug_save_queue.pop_front();
                    has_debug_job = true;
                }
            }

            if (has_icon_job) {
                try {
                    std::lock_guard<std::mutex> fs_lk(icon_fs_mtx);
                    if (icon_job.cache_gen == icon_cache_gen.load(std::memory_order_acquire)) {
                        std::string save_err;
                        png_saver.SavePng(icon_job.image, icon_job.path, save_err);
                    }
                } catch (...) {
                }
                continue;
            }
            if (!has_debug_job) continue;

            try {
            const std::string ts = TimeStampFileCompact();
            const std::string backend_tag = job.used_hdr ? "wgc_hdr" : "gdi";
            const std::string stem = "hud_" + ts + "_" + backend_tag +
                                     "_items" + std::to_string(job.items.size()) +
                                     "_blobs" + std::to_string(job.detected_arrow_blobs);
            const auto png_path = debug_capture_dir / (stem + ".png");
            const auto json_path = debug_capture_dir / (stem + ".json");

            nlohmann::json items_arr = nlohmann::json::array();
            for (const auto& it : job.items) {
                items_arr.push_back({
                    {"id", it.id},
                    {"name_zh", it.name_zh},
                    {"name_en", it.name_en},
                    {"code", it.code},
                    {"color", it.color},
                    {"db_verified", it.db_verified},
                    {"fuzzy_repaired", it.fuzzy_repaired},
                    {"unknown_new", it.unknown_new},
                    {"min_arrow_score", it.min_arrow_score},
                });
            }

            nlohmann::json blobs_arr = nlohmann::json::array();
            for (const auto& b : job.debug_blobs) {
                blobs_arr.push_back({
                    {"x0", b.x0},
                    {"y0", b.y0},
                    {"x1", b.x1},
                    {"y1", b.y1},
                    {"dir", hd2::CodeToString({b.dir})},
                    {"score", b.score},
                    {"margin", b.margin},
                });
            }

            const double mask_ratio = (job.scan_pixels > 0)
                                          ? (static_cast<double>(job.mask_pixels) / static_cast<double>(job.scan_pixels))
                                          : 0.0;

            bool png_ok = false;
            int total_files = 0;
            {
                std::lock_guard<std::mutex> fs_lk(debug_fs_mtx);
                std::error_code ec;
                std::filesystem::create_directories(debug_capture_dir, ec);
                std::string save_err;
                png_ok = png_saver.SavePng(job.image, png_path, save_err);

                nlohmann::json meta = {
                    {"timestamp", ts},
                    {"source", job.from_wheel_open ? "wheel_open" : "hud_poll"},
                    {"png_file", stem + ".png"},
                    {"png_saved", png_ok},
                    {"configured_backend", hd2::CaptureBackendToString(job.configured_backend)},
                    {"used_hdr", job.used_hdr},
                    {"full_width", job.full_width},
                    {"full_height", job.full_height},
                    {"roi_width", job.image.width},
                    {"roi_height", job.image.height},
                    {"capture_ms", job.capture_ms},
                    {"recognize_ms", job.recognize_ms},
                    {"hud_settle_delay_ms", job.hud_settle_delay_ms},
                    {"wheel_held_ms", job.wheel_held_ms},
                    {"scan_pixels", job.scan_pixels},
                    {"mask_pixels", job.mask_pixels},
                    {"mask_ratio", mask_ratio},
                    {"mean_lum", job.mean_lum},
                    {"p50_lum", job.p50_lum},
                    {"p90_lum", job.p90_lum},
                    {"p99_lum", job.p99_lum},
                    {"detected_arrow_blobs", job.detected_arrow_blobs},
                    {"candidate_rows", job.candidate_rows},
                    {"item_count", job.items.size()},
                    {"items", std::move(items_arr)},
                    {"debug_blobs", std::move(blobs_arr)},
                };

                std::ofstream ofs(json_path, std::ios::binary | std::ios::trunc);
                if (ofs) {
                    ofs << meta.dump(2);
                }

                PruneOldDebugCaptures(40);
                total_files = CountDebugCaptureFiles();
            }

            DebugSaveDoneEvent ev{};
            ev.backend_tag = backend_tag;
            ev.item_count = job.items.size();
            ev.detected_blobs = job.detected_arrow_blobs;
            ev.mask_ratio = mask_ratio;
            ev.p90_lum = job.p90_lum;
            ev.stem = stem;
            ev.total_debug_files = total_files;
            {
                std::lock_guard<std::mutex> lk(debug_worker_mtx);
                debug_done_events.push_back(std::move(ev));
            }
            if (notify_hwnd) PostMessageW(notify_hwnd, kWmDebugSaveDone, 0, 0);
            } catch (...) {
            }
        }
    }

    void FinishHudScanOnMainThread() {
        std::deque<HudScanResponse> resps;
        {
            std::lock_guard<std::mutex> lk(hud_worker_mtx);
            resps.swap(completed_hud_resps);
        }

        const uint64_t now = GetTickCount64();
        const auto now_tp = std::chrono::steady_clock::now();
        for (auto& resp : resps) {
            hud_scan_in_flight = false;
            if (wheel_hidden_for_scan) {
                wheel_hidden_for_scan = false;
                if (wheel_active) dirty_render = true;
            }
            if (resp.capture_attempted) {
                last_hud_capture_tp = resp.capture_start_tp;
                has_last_hud_capture_tp = true;
                last_hud_capture_from_wheel = resp.from_wheel_open;
            }
            if (resp.cancelled) {
                continue;
            }

            const auto min_gap_tp = has_last_hud_capture_tp
                                        ? (last_hud_capture_tp + std::chrono::milliseconds(kMinBitBltGapMs))
                                        : now_tp;
            const auto next_retry_tp = std::max(now_tp + std::chrono::milliseconds(200), min_gap_tp);
            const int max_initial_attempts = active_items.empty() ? 3 : 2;
            const int max_total_attempts = max_initial_attempts + kMaxUnverifiedRecoveryScans;
            auto handle_wheel_scan_miss = [&]() {
                if (!(wheel_active && resp.from_wheel_open && resp.wheel_session_id == wheel_session_id)) return;
                if (hud_scan_attempts < max_initial_attempts) {
                    next_hud_scan_tp = next_retry_tp;
                } else {
                    if (wheel_sync_state != hd2::WheelSyncState::Unverified) {
                        wheel_sync_state = hd2::WheelSyncState::Unverified;
                        sync_pulse_start_tick = 0;
                        force_render = true;
                        dirty_render = true;
                    }
                    if (hud_scan_attempts < max_total_attempts) {
                        // Gentle recovery polling while Ctrl remains held (e.g. walking out of Automaton Jammer / flash).
                        next_hud_scan_tp = std::max(now_tp + std::chrono::milliseconds(kUnverifiedRecoveryPollMs),
                                                    min_gap_tp);
                    } else {
                        pending_hud_refresh = false;
                    }
                }
            };

            if (!resp.cap_ok) {
                AppendDiskLog(std::string("HUD capture failed [") + (resp.used_hdr ? "wgc_hdr" : "gdi") + "]: " + resp.cap_error);
                if (cfg.debug_save_hud_captures && resp.from_wheel_open) {
                    AddLog(std::string(Tr("调试抓帧失败: ", "Debug HUD capture failed: ")) + resp.cap_error);
                }
                handle_wheel_scan_miss();
                continue;
            }

            last_capture_ms = resp.cap_elapsed_ms;
            last_hud_ms = resp.rec.elapsed_ms;

            if (resp.from_wheel_open) {
                char diag[224];
                std::snprintf(diag, sizeof(diag),
                              "HUD scan [%s] attempt=%d wait=%.1fms items=%zu blobs=%d cap=%.1fms rec=%.1fms p50=%d p90=%d",
                              resp.used_hdr ? "wgc_hdr" : "gdi",
                              resp.attempt_num,
                              resp.settle_waited_ms,
                              resp.rec.items.size(),
                              resp.rec.detected_arrow_blobs,
                              resp.cap_elapsed_ms,
                              resp.rec.elapsed_ms,
                              resp.rec.p50_lum,
                              resp.rec.p90_lum);
                AppendDiskLog(diag);
            }

            const bool scan_ok = resp.rec.ok && !resp.rec.items.empty();
            if (!scan_ok) {
                handle_wheel_scan_miss();
                continue;
            }

            const bool was_cached_disruptor = disruptor_state.cached_hud_is_disruptor;
            const bool in_disruptor = resp.rec.disruptor_detected;

            // Count currently-ready (non-cooldown) items in recent cache so pinned CD ghosts never skew drop checks.
            size_t prev_ready_count = 0;
            for (const auto& it : cached_hud_items) {
                if (!it.on_cooldown) ++prev_ready_count;
            }
            const bool prev_cache_recent = (cached_hud_tick > 0) && ((now - cached_hud_tick) < 15000);
            const bool is_sharp_drop = !in_disruptor && !was_cached_disruptor && prev_cache_recent &&
                                       (prev_ready_count >= 4) &&
                                       (resp.rec.items.size() * 2 < prev_ready_count);

            // Protect against sudden >50% count plunges (e.g. brief explosion/flash over HUD):
            // - Wheel-open attempt 1 (even if wheel closed before this in-flight frame returned): never overwrite cache!
            // - Background HUD poll: require 2 consecutive matching polls before accepting a >50% plunge.
            if (is_sharp_drop) {
                if (resp.from_wheel_open && resp.attempt_num == 1) {
                    if (wheel_active && resp.wheel_session_id == wheel_session_id) {
                        AppendDiskLog("HUD suspicious drop deferred for confirmation rescan (" +
                                      std::to_string(prev_ready_count) + " -> " + std::to_string(resp.rec.items.size()) + ")");
                        next_hud_scan_tp = next_retry_tp;
                    } else {
                        AppendDiskLog("HUD suspicious drop from closed wheel session discarded (" +
                                      std::to_string(prev_ready_count) + " -> " + std::to_string(resp.rec.items.size()) + ")");
                    }
                    continue;
                }
                if (!resp.from_wheel_open && bg_poll_drop_streak < 1) {
                    ++bg_poll_drop_streak;
                    AppendDiskLog("HUD background poll suspicious drop deferred (" +
                                  std::to_string(prev_ready_count) + " -> " + std::to_string(resp.rec.items.size()) + ")");
                    continue;
                }
            }
            bg_poll_drop_streak = 0;

            const int disruptor_transition = disruptor_state.UpdateFromScan(
                now, resp.rec.auto_disruptor_detected, resp.rec.disruptor_detected);
            if (disruptor_transition > 0) {
                AddLog(Tr("检测到光能族认知干扰塔：已自动切换为实时直出模式（跳过旧缓存与模糊纠偏）",
                          "Cognitive Disruptor detected: live passthrough active (bypassing stale cache & fuzzy repair)"));
            } else if (disruptor_transition < 0 || (was_cached_disruptor && !in_disruptor)) {
                AddLog(Tr("已离开光能族认知干扰范围，恢复战备库双向校验模式",
                          "Left Cognitive Disruptor range; normal DB verification restored"));
            }

            bool added_any_icon = false;
            const float frame_glare_factor = (resp.rec.p90_lum >= 245) ? 0.75f : 1.0f;
            for (const auto& it : resp.rec.items) {
                // Never cache HUD icons during Cognitive Disruptor mode or fuzzy-repaired guesses.
                if (!in_disruptor && it.db_verified && !it.fuzzy_repaired && !it.icon.Empty()) {
                    const float quality = std::clamp(it.min_arrow_score, 0.0f, 1.0f) * frame_glare_factor;
                    if (loadout_rec.RegisterInGameIcon(it.stratagem_id, it.icon, quality)) {
                        cached_icon_count = loadout_rec.InGameIconCount();
                        added_any_icon = true;
                        EnqueueIconSaveJob(icon_cache_dir / hd2::Utf8ToWide(it.stratagem_id + ".png"), it.icon);
                    }
                }
                if (it.unknown_new && !in_disruptor) {
                    const std::string code_str = hd2::CodeToString(it.code);
                    bool seen = false;
                    for (const auto& u : unknown_discovered) {
                        if (u.code == code_str) { seen = true; break; }
                    }
                    if (!seen && unknown_discovered.size() < 12) {
                        unknown_discovered.push_back({code_str, it.color});
                    }
                }
            }
            if (added_any_icon) {
                // Invalidate snapshot lazily; F8 scan / F9 auto-equip rebuilds it on demand without blocking the UI thread.
                loadout_snapshot.reset();
            }

            if (cfg.pin_mission_sectors && !in_disruptor) {
                cached_hud_items = MergePinnedMissionItems(resp.rec.items, now);
            } else {
                cached_hud_items = std::move(resp.rec.items);
            }
            cached_hud_tick = now;
            disruptor_state.cached_hud_is_disruptor = in_disruptor;

            if (wheel_active && resp.from_wheel_open && resp.wheel_session_id == wheel_session_id) {
                // Prevent mid-flick bait-and-switch when sector layout changes while aiming,
                // while still updating cooldown/icons in-place when layout angles are unchanged,
                // and immediately replacing on Cognitive Disruptor transitions or code rotations.
                const bool prev_was_unverified = (wheel_sync_state == hd2::WheelSyncState::Unverified);
                const bool user_already_aiming = !active_items.empty() && (tracker.Evaluate().sector >= 0);
                bool disruptor_codes_rotated = false;
                if (active_items_are_disruptor && in_disruptor && active_items.size() == cached_hud_items.size()) {
                    for (size_t i = 0; i < active_items.size(); ++i) {
                        if (active_items[i].code != cached_hud_items[i].code) {
                            disruptor_codes_rotated = true;
                            break;
                        }
                    }
                }
                const bool same_layout = hd2::HasSameSectorLayout(active_items, cached_hud_items);
                const bool items_changed = prev_was_unverified ||
                                           (active_items_are_disruptor != in_disruptor) ||
                                           hd2::DidWheelItemsChange(active_items, cached_hud_items);
                const auto decision = hd2::EvaluateWheelLiveSyncDecision(
                    user_already_aiming,
                    active_items_are_disruptor,
                    in_disruptor,
                    same_layout,
                    disruptor_codes_rotated);

                if (decision == hd2::WheelLiveSyncDecision::ApplyAndSync ||
                    decision == hd2::WheelLiveSyncDecision::ApplyInPlaceAndSync) {
                    active_items = cached_hud_items;
                    active_items_are_disruptor = in_disruptor;
                    if (decision == hd2::WheelLiveSyncDecision::ApplyAndSync) {
                        tracker.Configure(static_cast<int>(active_items.size()),
                                          cfg.wheel_deadzone_px, cfg.wheel_max_radius_px);
                    }
                    deferred_live_update = false;
                    wheel_sync_state = hd2::WheelSyncState::Synced;
                    sync_pulse_start_tick = now;
                    sync_items_changed = items_changed;
                } else {
                    // DeferUntilDeadzone: keep current wheel safe under cursor and prompt user to center.
                    deferred_live_update = true;
                    wheel_sync_state = hd2::WheelSyncState::UpdatePending;
                    sync_pulse_start_tick = 0;
                    sync_items_changed = true;
                }
                force_render = true;
                dirty_render = true;
                pending_hud_refresh = false;
            }
        }

        if (wheel_active && pending_hud_refresh && !hud_scan_in_flight) {
            HWND fg = nullptr;
            if (IsGameAllowed(&fg)) {
                DispatchHudScanAsync(fg, true);
            }
        }
        if (wheel_active && dirty_render && !wheel_hidden_for_scan) {
            RenderWheel();
        }
        if (settings_wnd.IsVisible()) {
            PushStatusToUi();
        }
    }

    void ResetMissionPins() {
        mission_pinned_items.clear();
        mission_pinned_tick = 0;
    }

    void ClearMissionHudCache() {
        ResetMissionPins();
        cached_hud_items.clear();
        cached_hud_tick = 0;
        disruptor_state.cached_hud_is_disruptor = false;
        disruptor_state.active_until_tick = 0;
        bg_poll_drop_streak = 0;
    }

    void ApplyDeferredLiveUpdateIfCentered(uint64_t now) {
        if (!wheel_active || wheel_preview_mode || !deferred_live_update) return;
        if (tracker.Evaluate().sector >= 0) return;
        if (cached_hud_items.empty()) {
            deferred_live_update = false;
            return;
        }
        active_items = cached_hud_items;
        active_items_are_disruptor = disruptor_state.cached_hud_is_disruptor;
        tracker.Configure(static_cast<int>(active_items.size()),
                          cfg.wheel_deadzone_px, cfg.wheel_max_radius_px);
        gp_last_valid_stick_tick = 0;
        deferred_live_update = false;
        wheel_sync_state = hd2::WheelSyncState::Synced;
        sync_pulse_start_tick = now;
        sync_items_changed = true;
        force_render = true;
        dirty_render = true;
    }

    void StripCooldownPlaceholdersFromCache() {
        cached_hud_items.erase(
            std::remove_if(cached_hud_items.begin(), cached_hud_items.end(),
                           [](const hd2::WheelItem& it) { return it.on_cooldown; }),
            cached_hud_items.end());
        if (cached_hud_items.empty()) {
            cached_hud_tick = 0;
            disruptor_state.cached_hud_is_disruptor = false;
        }
    }

    std::vector<hd2::WheelItem> MergePinnedMissionItems(const std::vector<hd2::WheelItem>& live_items, uint64_t now) {
        // Auto-reset mission pins if idle > 8 minutes or if a new mission's carried loadout (non-Yellow) changed.
        if (!mission_pinned_items.empty()) {
            if (mission_pinned_tick > 0 && (now - mission_pinned_tick) > 480000) {
                ResetMissionPins();
            } else {
                int existing_non_yellow = 0;
                for (const auto& p : mission_pinned_items) {
                    if (p.color != hd2::StratagemColor::Yellow) ++existing_non_yellow;
                }
                int live_non_yellow = 0;
                int overlap = 0;
                int brand_new = 0;
                for (const auto& it : live_items) {
                    if (!hd2::IsPinnableMissionStratagem(it) || it.color == hd2::StratagemColor::Yellow) continue;
                    ++live_non_yellow;
                    const bool found = std::any_of(mission_pinned_items.begin(), mission_pinned_items.end(),
                                                   [&](const hd2::WheelItem& p) { return p.stratagem_id == it.stratagem_id; });
                    if (found) ++overlap;
                    else ++brand_new;
                }
                if (hd2::ShouldResetMissionPins(existing_non_yellow, live_non_yellow, overlap, brand_new)) {
                    ResetMissionPins();
                }
            }
        }

        // Update existing pinned slots in-place (preserving exact clock angles!)
        for (auto& pinned : mission_pinned_items) {
            const auto lit = std::find_if(live_items.begin(), live_items.end(),
                                          [&](const hd2::WheelItem& x) { return x.stratagem_id == pinned.stratagem_id; });
            if (lit != live_items.end()) {
                pinned = *lit;
                pinned.on_cooldown = false;
            } else {
                pinned.on_cooldown = true;
                if (pinned.icon.Empty()) {
                    if (const auto* cached = loadout_rec.GetCachedIcon(pinned.stratagem_id)) {
                        pinned.icon = *cached;
                    }
                }
            }
        }

        // Append newly seen pinnable stratagems (e.g., an item that was on cooldown during our first scan).
        for (const auto& it : live_items) {
            if (!hd2::IsPinnableMissionStratagem(it)) continue;
            const bool exists = std::any_of(mission_pinned_items.begin(), mission_pinned_items.end(),
                                            [&](const hd2::WheelItem& p) { return p.stratagem_id == it.stratagem_id; });
            if (!exists && mission_pinned_items.size() < 12) {
                hd2::WheelItem copy = it;
                copy.on_cooldown = false;
                mission_pinned_items.push_back(std::move(copy));
            }
        }
        mission_pinned_tick = now;

        // Output fixed pinned sectors first, then dynamically append currently-ready contextual/one-shot
        // yellow mission stratagems (Hellbomb, Eagle Rearm, Drills, SEAF, etc.) — they vanish once used!
        std::vector<hd2::WheelItem> merged = mission_pinned_items;
        for (const auto& it : live_items) {
            if (hd2::IsPinnableMissionStratagem(it)) continue;
            const bool already_pinned = std::any_of(
                mission_pinned_items.begin(), mission_pinned_items.end(),
                [&](const hd2::WheelItem& p) { return !p.stratagem_id.empty() && p.stratagem_id == it.stratagem_id; });
            if (already_pinned) continue;
            merged.push_back(it);
        }
        return merged;
    }

    bool SaveConfigChecked(std::string& err_out) {
        err_out.clear();
        if (!hd2::SaveConfigFile(config_path, cfg, err_out)) {
            AddLog(std::string(Tr("保存配置失败: ", "Failed to save config: ")) + err_out);
            return false;
        }
        return true;
    }

    hd2::MacroJob MakeBaseMacroJob(std::vector<hd2::Direction> code, std::string label) const {
        hd2::MacroJob job{};
        job.code = std::move(code);
        job.open_key_vk = cfg.open_key_vk;
        job.dir_up_vk = cfg.dir_up_vk;
        job.dir_down_vk = cfg.dir_down_vk;
        job.dir_left_vk = cfg.dir_left_vk;
        job.dir_right_vk = cfg.dir_right_vk;
        job.key_hold_ms = cfg.key_hold_ms;
        job.key_gap_ms = cfg.key_gap_ms;
        job.post_open_delay_ms = cfg.post_open_delay_ms;
        job.only_in_game = cfg.only_in_game;
        job.label = std::move(label);
        return job;
    }

    void FinishLoadoutScanOnMainThread() {
        std::deque<LoadoutScanResponse> resps;
        {
            std::lock_guard<std::mutex> lk(hud_worker_mtx);
            resps.swap(completed_loadout_resps);
        }
        for (auto& lresp : resps) {
            loadout_scan_in_flight = false;
            if (!lresp.cap_ok) {
                AddLog(std::string(Tr("备战界面截屏失败: ", "Loadout capture failed: ")) + lresp.cap_error);
                PushStatusToUi();
                continue;
            }
            if (lresp.res.calibrated_now && lresp.res.anchor_rect.Valid()) {
                cfg.loadout_anchor_rect = lresp.res.anchor_rect;
            }
            if (lresp.res.ok) {
                for (int i = 0; i < 4; ++i) {
                    if (!lresp.res.matched_ids[i].empty()) cfg.loadout_slots[i] = lresp.res.matched_ids[i];
                }
                hd2::SyncActiveFieldsToProfile(cfg);
                std::string err;
                SaveConfigChecked(err);
                // Player is in the Hellpod loadout screen between missions: drop previous mission HUD cache & pins.
                ClearMissionHudCache();
            }
            AddLog(lresp.res.message);
            PushStateToUi();
        }
    }

    void SyncCrosshairOverlay(HWND fg_wnd, bool game_fg) {
        if (crosshair_preview_mode) {
            crosshair.ShowCrosshair(settings_wnd.Handle(), preview_crosshair_cfg);
            return;
        }
        if (!cfg.crosshair.enabled) {
            crosshair.Hide();
            return;
        }
        if (wheel_active) {
            crosshair.ClearToTransparent();
            return;
        }
        if (cfg.only_in_game && !game_fg) {
            crosshair.ClearToTransparent();
            return;
        }

        const bool should_show =
            (cfg.crosshair.display_mode == hd2::CrosshairDisplayMode::AlwaysInGame) ||
            (aim_rmb_held && !aim_mmb_suppressed) ||
            gp_aim_lt_held;

        if (should_show) {
            if (!crosshair.ShowCrosshair(fg_wnd, cfg.crosshair)) {
                AppendDiskLog("Crosshair ShowCrosshair failed gle=" + std::to_string(crosshair.LastUpdateError()));
            }
        } else if (game_fg) {
            crosshair.ClearToTransparent();
        } else {
            crosshair.Hide();
        }
    }

    void UpdateTimerCadence() {
        HWND main_hwnd = settings_wnd.Handle();
        if (!main_hwnd) return;

        const UINT desired_ms = (wheel_active || wheel_preview_mode || crosshair_preview_mode)
                                    ? 16u
                                    : ((last_game_fg || status_banner_hide_tick != 0) ? 200u : 1000u);
        if (desired_ms != current_main_timer_ms) {
            SetTimer(main_hwnd, kTimerMainTick, desired_ms, nullptr);
            current_main_timer_ms = desired_ms;
        }

        const bool want_poll = cfg.hud_always_visible_poll && last_game_fg &&
                               (cfg.wheel_source_mode == hd2::WheelSourceMode::DynamicHud) &&
                               !wheel_active;
        if (want_poll != hud_poll_timer_armed) {
            if (want_poll) {
                SetTimer(main_hwnd, kTimerHudPoll, 550, nullptr);
            } else {
                KillTimer(main_hwnd, kTimerHudPoll);
            }
            hud_poll_timer_armed = want_poll;
        }
    }

    void ToggleCrosshairByHotkey(bool from_tray = false) {
        HWND fg = nullptr;
        if (!from_tray && !IsGameAllowed(&fg)) return;
        cfg.crosshair.enabled = !cfg.crosshair.enabled;
        aim_rmb_held = false;
        aim_mmb_suppressed = false;
        hd2::SyncActiveFieldsToProfile(cfg);
        std::string err;
        SaveConfigChecked(err);
        input.ApplyConfig(cfg);

        HWND game_fg_hwnd = nullptr;
        const bool game_fg = hd2::InputEngine::IsForegroundHelldivers2(&game_fg_hwnd);
        SyncCrosshairOverlay(game_fg_hwnd ? game_fg_hwnd : fg, game_fg);

        AddLog(cfg.crosshair.enabled
                   ? Tr("辅助准星已开启", "Tactical crosshair enabled")
                   : Tr("辅助准星已关闭", "Tactical crosshair disabled"));
        if (settings_wnd.IsVisible()) PushStateToUi();
    }

    void SwitchProfileAndApply(const std::string& profile_id) {
        if (!hd2::SwitchActiveProfile(cfg, profile_id)) return;
        ResetMissionPins();
        StripCooldownPlaceholdersFromCache();
        aim_rmb_held = false;
        aim_mmb_suppressed = false;
        std::string err;
        SaveConfigChecked(err);
        input.ApplyConfig(cfg);
        HWND game_fg_hwnd = nullptr;
        const bool game_fg = hd2::InputEngine::IsForegroundHelldivers2(&game_fg_hwnd);
        SyncCrosshairOverlay(game_fg_hwnd, game_fg);
        UpdateTimerCadence();

        std::string pname = profile_id;
        for (const auto& p : cfg.profiles) {
            if (p.id == cfg.active_profile_id) {
                pname = p.name;
                break;
            }
        }
        AddLog(std::string(Tr("已切换配置预设: ", "Switched profile: ")) + pname);
        PushStateToUi();
    }

    void OnAimMouseEvent(hd2::AimMouseEvent ev) {
        if (!cfg.crosshair.enabled || cfg.crosshair.display_mode != hd2::CrosshairDisplayMode::AimOnly) return;
        HWND fg = nullptr;
        const bool game_fg = hd2::InputEngine::IsForegroundHelldivers2(&fg);
        if (cfg.only_in_game && !game_fg) {
            if (aim_rmb_held) {
                aim_rmb_held = false;
                aim_mmb_suppressed = false;
                crosshair.ClearToTransparent();
            }
            return;
        }
        if (ev == hd2::AimMouseEvent::RmbDown) {
            aim_rmb_held = true;
            aim_mmb_suppressed = false;
        } else if (ev == hd2::AimMouseEvent::RmbUp) {
            aim_rmb_held = false;
            aim_mmb_suppressed = false;
        } else if (ev == hd2::AimMouseEvent::MmbDown && aim_rmb_held && cfg.crosshair.hide_on_mmb_ads) {
            aim_mmb_suppressed = !aim_mmb_suppressed;
        }
        SyncCrosshairOverlay(fg, game_fg);
        char aim_log[128];
        std::snprintf(aim_log, sizeof(aim_log),
                      "Crosshair aim ev=%d rmb=%d mmb_hide=%d vis=%d @ %d,%d",
                      static_cast<int>(ev), aim_rmb_held ? 1 : 0, aim_mmb_suppressed ? 1 : 0,
                      crosshair.IsAlphaVisible() ? 1 : 0, crosshair.WindowX(), crosshair.WindowY());
        AppendDiskLog(aim_log);
    }

    void FinishDebugSaveOnMainThread() {
        std::deque<DebugSaveDoneEvent> events;
        {
            std::lock_guard<std::mutex> lk(debug_worker_mtx);
            events.swap(debug_done_events);
        }
        for (const auto& ev : events) {
            debug_capture_count = ev.total_debug_files;
            char summary[160];
            std::snprintf(summary, sizeof(summary),
                          "%s [%s] items=%zu blobs=%d mask=%.1f%% p90Y=%d -> %s.png",
                          IsEn() ? "Debug capture" : "调试抓帧",
                          ev.backend_tag.c_str(),
                          ev.item_count,
                          ev.detected_blobs,
                          ev.mask_ratio * 100.0,
                          ev.p90_lum,
                          ev.stem.c_str());
            AddLog(summary);
        }
        if (!events.empty() && settings_wnd.IsVisible()) {
            PushStatusToUi();
        }
    }

    int CountIconCacheFiles() const {
        std::error_code ec;
        if (!std::filesystem::exists(icon_cache_dir, ec) || ec) return 0;
        int n = 0;
        for (std::filesystem::directory_iterator it(icon_cache_dir, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code f_ec;
            if (it->is_regular_file(f_ec) && !f_ec && it->path().extension() == L".png") ++n;
        }
        return n;
    }

    // Caller holds debug_fs_mtx (or runs before background workers start).
    int CountDebugCaptureFiles() const {
        std::error_code ec;
        if (!std::filesystem::exists(debug_capture_dir, ec) || ec) return 0;
        int n = 0;
        for (std::filesystem::directory_iterator it(debug_capture_dir, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code f_ec;
            if (it->is_regular_file(f_ec) && !f_ec && it->path().extension() == L".png") ++n;
        }
        return n;
    }

    int ClearDebugCaptures() {
        std::lock_guard<std::mutex> fs_lk(debug_fs_mtx);
        int removed = 0;
        std::error_code ec;
        if (!std::filesystem::exists(debug_capture_dir, ec) || ec) return 0;
        for (std::filesystem::directory_iterator it(debug_capture_dir, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code f_ec;
            if (!it->is_regular_file(f_ec) || f_ec) continue;
            const auto ext = it->path().extension();
            if (ext == L".png" || ext == L".json") {
                std::error_code rm_ec;
                if (std::filesystem::remove(it->path(), rm_ec) && !rm_ec && ext == L".png") {
                    ++removed;
                }
            }
        }
        debug_capture_count = CountDebugCaptureFiles();
        return removed;
    }

    // Caller holds debug_fs_mtx.
    void PruneOldDebugCaptures(size_t max_keep) const {
        std::error_code ec;
        if (!std::filesystem::exists(debug_capture_dir, ec) || ec) return;
        std::vector<std::filesystem::path> pngs;
        for (std::filesystem::directory_iterator it(debug_capture_dir, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code f_ec;
            if (it->is_regular_file(f_ec) && !f_ec && it->path().extension() == L".png") {
                const std::wstring fn = it->path().filename().wstring();
                if (fn.rfind(L"hud_", 0) == 0) {
                    pngs.push_back(it->path());
                }
            }
        }
        if (pngs.size() <= max_keep) return;
        std::sort(pngs.begin(), pngs.end());
        const size_t to_remove = pngs.size() - max_keep;
        for (size_t i = 0; i < to_remove; ++i) {
            std::error_code rm_ec;
            std::filesystem::remove(pngs[i], rm_ec);
            auto meta = pngs[i];
            meta.replace_extension(L".json");
            std::filesystem::remove(meta, rm_ec);
        }
    }

    void UpdateGamepadPolling() {
        const bool active_for_game = !cfg.only_in_game || last_game_fg;
        gamepad.SetPollingActive(active_for_game, wheel_active && !wheel_preview_mode, settings_wnd.IsVisible());
    }

    void OpenWheel(bool by_gamepad = false) {
        if (auto_equip_busy.load(std::memory_order_acquire)) return;
        HWND fg = nullptr;
        if (!IsGameAllowed(&fg)) return;

        wheel_preview_mode = false;
        wheel_active = true;
        wheel_opened_by_gamepad = by_gamepad;
        gp_last_valid_vx = 0.0f;
        gp_last_valid_vy = 0.0f;
        gp_last_valid_stick_tick = 0;
        wheel_hidden_for_scan = false;
        ++wheel_session_id;
        active_wheel_session_id.store(wheel_session_id, std::memory_order_release);
        if (hud_wait_wake_event) SetEvent(hud_wait_wake_event);
        wheel_opened_tick = GetTickCount64();
        wheel_opened_tp = std::chrono::steady_clock::now();
        tracker.Reset();

        if (cfg.wheel_source_mode == hd2::WheelSourceMode::DynamicHud) {
            // Instant 0ms display if we already have a recent HUD cache (< 120s old; < 2s if disruptor active or
            // cached items were produced under Cognitive Disruptor), plus visible async live refresh.
            const uint64_t max_age_ms = disruptor_state.CacheMaxAgeMs(wheel_opened_tick);
            const bool cache_fresh = !cached_hud_items.empty() && ((wheel_opened_tick - cached_hud_tick) < max_age_ms);
            active_items = cache_fresh ? cached_hud_items : std::vector<hd2::WheelItem>{};
            active_items_are_disruptor = cache_fresh && disruptor_state.cached_hud_is_disruptor;
            wheel_sync_state = hd2::WheelSyncState::Scanning;
            sync_pulse_start_tick = 0;
            sync_items_changed = false;
            deferred_live_update = false;
            pending_hud_refresh = true;
            hud_scan_attempts = 0;
            const uint64_t settle_ms = cfg.hud_always_visible_poll
                                           ? 0u
                                           : static_cast<uint64_t>(cfg.hud_settle_delay_ms);
            next_hud_scan_tp = wheel_opened_tp + std::chrono::milliseconds(settle_ms);
        } else {
            active_items = BuildLoadout4Plus6Items();
            active_items_are_disruptor = false;
            wheel_sync_state = hd2::WheelSyncState::StaticReady;
            sync_pulse_start_tick = 0;
            sync_items_changed = false;
            deferred_live_update = false;
            pending_hud_refresh = false;
            hud_scan_attempts = 0;
        }

        // Hide crosshair while wheel is open so it never overlaps the center hub.
        crosshair.ClearToTransparent();

        const bool was_shown = overlay.IsWindowShown();
        tracker.Configure(static_cast<int>(active_items.size()), cfg.wheel_deadzone_px, cfg.wheel_max_radius_px);
        overlay.CenterOnMonitorOf(fg, cfg.wheel_scale);

        // Arm confirm click/key swallow gate ONLY when opened via keyboard/mouse and TriggerMode uses click/custom key.
        const bool need_click_gate = !by_gamepad && (cfg.trigger_mode != hd2::TriggerMode::ReleaseOpenKey);
        input.SetWheelConfirmGate(need_click_gate, cfg.trigger_mode, cfg.trigger_custom_vk, 12000);
        force_render = true;
        dirty_render = true;
        UpdateGamepadPolling();
        UpdateTimerCadence();
        RenderWheel();

        // Immediately arm the HUD worker's high-resolution settle timer right after the 0ms overlay
        // frame is positioned & rendered (eliminates ~8ms average 16ms WM_TIMER dispatch jitter!).
        if (pending_hud_refresh && !hud_scan_in_flight) {
            DispatchHudScanAsync(fg, true);
        }

        char open_log[160];
        std::snprintf(open_log, sizeof(open_log),
                      "OpenWheel session=%llu src=%s items=%zu pre_shown=%d",
                      static_cast<unsigned long long>(wheel_session_id),
                      by_gamepad ? "gamepad" : "kbd",
                      active_items.size(),
                      was_shown ? 1 : 0);
        AppendDiskLog(open_log);
    }

    void CloseWheel(bool commit, bool triggered_by_release_or_2nd_tap) {
        if (!wheel_active) return;

        const bool was_preview = wheel_preview_mode;
        const bool was_gamepad = wheel_opened_by_gamepad;
        const uint64_t now = GetTickCount64();
        const uint64_t closed_session = wheel_session_id;
        const uint64_t held_ms = (wheel_opened_tick > 0) ? (now - wheel_opened_tick) : 0;
        hd2::WheelMathResult math = tracker.Evaluate();
        // Gamepad flick-release grace (180ms): if the player flicked the stick and relaxed thumb right
        // before releasing LB, honor their flicked sector instead of accidentally cancelling!
        if (was_gamepad && commit && math.sector < 0 &&
            gp_last_valid_stick_tick > 0 && (now - gp_last_valid_stick_tick) <= 180u) {
            tracker.SetVector(gp_last_valid_vx, gp_last_valid_vy);
            math = tracker.Evaluate();
        }
        const bool valid_sel = commit && !was_preview &&
                               math.sector >= 0 && math.sector < static_cast<int>(active_items.size()) &&
                               !active_items[math.sector].on_cooldown;
        hd2::WheelItem chosen{};
        if (valid_sel) chosen = active_items[math.sector];

        wheel_active = false;
        active_wheel_session_id.store(0, std::memory_order_release);
        if (hud_wait_wake_event) SetEvent(hud_wait_wake_event);
        wheel_preview_mode = false;
        wheel_opened_by_gamepad = false;
        active_items_are_disruptor = false;
        wheel_sync_state = hd2::WheelSyncState::StaticReady;
        sync_pulse_start_tick = 0;
        sync_items_changed = false;
        deferred_live_update = false;
        gp_last_valid_stick_tick = 0;
        wheel_hidden_for_scan = false;
        pending_hud_refresh = false;
        hud_scan_attempts = 0;
        dirty_render = false;
        force_render = false;
        input.SetWheelConfirmGate(false, hd2::TriggerMode::ReleaseOpenKey, 0, 0);

        // Keep WS_VISIBLE transparent standby while helldivers2.exe stays foreground so
        // releasing/re-pressing Ctrl never triggers SW_HIDE<->SW_SHOW DWM/MPO plane switches.
        HWND game_fg_hwnd = nullptr;
        const bool game_fg = hd2::InputEngine::IsForegroundHelldivers2(&game_fg_hwnd);
        const bool keep_standby = !was_preview && game_fg;
        if (keep_standby) {
            overlay.ClearToTransparent();
        } else {
            overlay.Hide();
        }
        SyncCrosshairOverlay(game_fg_hwnd, game_fg);
        UpdateGamepadPolling();
        UpdateTimerCadence();

        if (!was_preview) {
            char close_log[160];
            std::snprintf(close_log, sizeof(close_log),
                          "CloseWheel session=%llu src=%s commit=%d held=%llums keep_standby=%d",
                          static_cast<unsigned long long>(closed_session),
                          was_gamepad ? "gamepad" : "kbd",
                          valid_sel ? 1 : 0,
                          static_cast<unsigned long long>(held_ms),
                          keep_standby ? 1 : 0);
            AppendDiskLog(close_log);
        }

        if (valid_sel && !chosen.code.empty()) {
            last_called_code = chosen.code;
            last_called_name_zh = !chosen.name_zh.empty() ? chosen.name_zh : chosen.display_name;
            last_called_name_en = !chosen.name_en.empty() ? chosen.name_en : chosen.display_name;

            const std::string chosen_name = chosen.LocalizedName(cfg.language);
            hd2::MacroJob job = MakeBaseMacroJob(chosen.code, chosen_name);

            if (was_gamepad) {
                // Helldivers 2 accepts simultaneous Gamepad Left-Stick movement + Keyboard ScanCode stratagem input.
                // Using HoldOpenKeyDuring (or TapToggleOpenKey if keyboard open_key is Toggle) ensures reliable
                // execution even if the player releases LB while arrows are still being sent!
                job.open_action = (cfg.open_key_behavior == hd2::OpenKeyBehavior::Toggle)
                                      ? hd2::MacroOpenAction::TapToggleOpenKey
                                      : hd2::MacroOpenAction::HoldOpenKeyDuring;
                job.pre_open_delay_ms = triggered_by_release_or_2nd_tap ? cfg.post_open_delay_ms : 0;
            } else if (!triggered_by_release_or_2nd_tap) {
                // Player confirmed via LMB/RMB/CustomKey while game stratagem list is ALREADY open!
                // Guard against early physical Ctrl release during Hold mode so the macro never gets cut off.
                job.open_action = hd2::MacroOpenAction::NoneMenuAlreadyOpen;
                job.pre_open_delay_ms = 0;
                job.guard_open_key_release = (cfg.open_key_behavior == hd2::OpenKeyBehavior::Hold);
            } else if (cfg.open_key_behavior == hd2::OpenKeyBehavior::Toggle) {
                // 2nd tap just closed game menu -> settle briefly, tap open_key once to reopen, then send directions.
                job.open_action = hd2::MacroOpenAction::TapToggleOpenKey;
                job.pre_open_delay_ms = cfg.post_open_delay_ms;
            } else {
                // Hold release just closed game menu -> settle briefly, hold open_key, send directions, release.
                job.open_action = hd2::MacroOpenAction::HoldOpenKeyDuring;
                job.pre_open_delay_ms = cfg.post_open_delay_ms;
            }
            input.EnqueueMacro(std::move(job));
            AddLog(std::string(was_gamepad ? Tr("手柄轮盘呼叫: ", "Gamepad wheel call: ")
                                           : Tr("轮盘呼叫: ", "Wheel call: ")) +
                   chosen_name + " [" + hd2::CodeToString(chosen.code) + "]");
            if (settings_wnd.IsVisible()) PushStatusToUi();
        } else if (!was_preview && !was_gamepad && !triggered_by_release_or_2nd_tap &&
                   cfg.open_key_behavior == hd2::OpenKeyBehavior::Toggle && game_fg) {
            // Cancelled via click in deadzone/cooldown while in Toggle mode: send a single closing tap
            // so the in-game stratagem list closes in sync with our wheel!
            hd2::MacroJob close_job = MakeBaseMacroJob({}, "ToggleCancelClose");
            close_job.open_action = hd2::MacroOpenAction::TapToggleOpenKey;
            close_job.pre_open_delay_ms = 0;
            close_job.post_open_delay_ms = 0;
            input.EnqueueMacro(std::move(close_job));
        }
    }

    void FireDirectCustomSlot(int slot_idx) {
        if (slot_idx < 0 || slot_idx >= 6) return;
        if (wheel_active || auto_equip_busy.load(std::memory_order_acquire)) return;
        if (!IsGameAllowed()) return;

        const auto& cs = cfg.custom_slots[slot_idx];
        if (!cs.hotkey_enabled || cs.stratagem_id.empty()) return;
        const auto* e = db.FindById(cs.stratagem_id);
        if (!e || e->code.empty()) return;

        last_called_code = e->code;
        last_called_name_zh = !e->name_zh.empty() ? e->name_zh : e->name_en;
        last_called_name_en = !e->name_en.empty() ? e->name_en : e->name_zh;

        const std::string strat_name = e->DisplayName(cfg.language);
        hd2::MacroJob job = MakeBaseMacroJob(
            e->code, std::string(Tr("快捷槽", "Slot ")) + std::to_string(slot_idx + 1) + ":" + strat_name);
        job.pre_open_delay_ms = 0;  // Direct hotkey: menu wasn't just closed, open immediately!
        job.open_action = (cfg.open_key_behavior == hd2::OpenKeyBehavior::Toggle)
                              ? hd2::MacroOpenAction::TapToggleOpenKey
                              : hd2::MacroOpenAction::HoldOpenKeyDuring;
        input.EnqueueMacro(std::move(job));
        AddLog(std::string(Tr("一键快捷呼叫: ", "Hotkey call: ")) + strat_name + " [" + hd2::CodeToString(e->code) + "]");
        if (settings_wnd.IsVisible()) PushStatusToUi();
    }

    void FireRepeatLastStratagem(bool ignore_kbd_bind = false) {
        if (!ignore_kbd_bind && cfg.repeat_last_hotkey_vk == 0) return;
        if (wheel_active || auto_equip_busy.load(std::memory_order_acquire)) return;
        if (!IsGameAllowed()) return;
        if (last_called_code.empty()) return;

        const std::string name = IsEn() ? last_called_name_en : last_called_name_zh;
        hd2::MacroJob job = MakeBaseMacroJob(last_called_code, std::string(Tr("重呼:", "Repeat:")) + name);
        job.pre_open_delay_ms = 0;
        job.open_action = (cfg.open_key_behavior == hd2::OpenKeyBehavior::Toggle)
                              ? hd2::MacroOpenAction::TapToggleOpenKey
                              : hd2::MacroOpenAction::HoldOpenKeyDuring;
        input.EnqueueMacro(std::move(job));
        AddLog(std::string(Tr("一键重呼上一个战备: ", "Repeat last stratagem: ")) + name +
               " [" + hd2::CodeToString(last_called_code) + "]");
        if (settings_wnd.IsVisible()) PushStatusToUi();
    }

    void RunLoadoutScanHotkey() {
        if (loadout_scan_in_flight || auto_equip_busy.load(std::memory_order_acquire)) return;
        HWND fg = nullptr;
        if (!IsGameAllowed(&fg)) return;
        if (!db_snapshot) RefreshDbSnapshot();
        if (!loadout_snapshot) RefreshLoadoutSnapshot();

        LoadoutScanRequest lreq{};
        lreq.fg_wnd = fg;
        lreq.backend = hd2::CaptureBackend::GdiSafe;
        lreq.anchor_rect = cfg.loadout_anchor_rect;
        lreq.language = cfg.language;
        lreq.db = db_snapshot;
        lreq.loadout_rec = loadout_snapshot;

        loadout_scan_in_flight = true;
        {
            std::lock_guard<std::mutex> lk(hud_worker_mtx);
            pending_loadout_req = std::move(lreq);
            loadout_req_pending = true;
        }
        hud_worker_cv.notify_one();
    }

    void RenderWheel() {
        if (!wheel_active) return;
        hd2::WheelRenderState st{};
        st.visible = true;
        st.items = &active_items;
        st.math = tracker.Evaluate();
        st.max_radius_px = cfg.wheel_max_radius_px;
        st.scale = wheel_preview_mode ? preview_wheel_scale : cfg.wheel_scale;
        st.opacity = wheel_preview_mode ? preview_wheel_opacity : cfg.wheel_opacity;
        st.language = cfg.language;
        const uint64_t now = GetTickCount64();
        const auto active_mode = wheel_preview_mode ? preview_wheel_mode : cfg.wheel_source_mode;
        st.sync_state = wheel_preview_mode ? hd2::WheelSyncState::StaticReady : wheel_sync_state;
        st.disruptor_active = (active_mode == hd2::WheelSourceMode::DynamicHud) &&
                              (disruptor_state.IsStickyActive(now) || active_items_are_disruptor);
        st.sync_items_changed = sync_items_changed;
        if (st.sync_state == hd2::WheelSyncState::Scanning && wheel_opened_tick > 0 && now >= wheel_opened_tick) {
            // ~1.85 rev/sec (540ms per revolution) gives crisp unmistakable motion within the ~200ms HUD scan.
            const double elapsed_ms = static_cast<double>(now - wheel_opened_tick);
            st.scan_anim_phase = static_cast<float>(std::fmod(elapsed_ms / 540.0, 1.0));
        }
        if (st.sync_state == hd2::WheelSyncState::Synced && sync_pulse_start_tick > 0 && now >= sync_pulse_start_tick) {
            const double p = static_cast<double>(now - sync_pulse_start_tick) / static_cast<double>(kSyncPulseDurationMs);
            st.sync_pulse_progress = (p < 1.0) ? static_cast<float>(p) : -1.0f;
        }

        if (active_mode == hd2::WheelSourceMode::DynamicHud) {
            switch (st.sync_state) {
                case hd2::WheelSyncState::Scanning:
                    if (st.disruptor_active) {
                        st.mode_badge = TrW(L"⚡ 认知干扰 · 正在刷新实时码...", L"⚡ Disruptor · Refreshing Live...");
                    } else if (!active_items.empty()) {
                        st.mode_badge = TrW(L"正在识别战备栏 · 缓存预览", L"Scanning HUD · Cached Preview");
                    } else {
                        st.mode_badge = TrW(L"正在识别战备栏...", L"Scanning HUD...");
                    }
                    break;
                case hd2::WheelSyncState::Synced:
                    if (st.disruptor_active) {
                        st.mode_badge = TrW(L"⚡ 认知干扰 · 本轮实时码已更新", L"⚡ Disruptor · Live Codes Updated");
                    } else if (cfg.pin_mission_sectors) {
                        st.mode_badge = TrW(L"已同步实时战备 · 固定扇区", L"Live HUD Synced · Pinned");
                    } else {
                        st.mode_badge = TrW(L"已同步实时战备 · 双向校验", L"Live HUD Synced · Verified");
                    }
                    break;
                case hd2::WheelSyncState::UpdatePending:
                    st.mode_badge = TrW(L"↻ 战备已更新 · 回中刷新", L"↻ List Updated · Center to Refresh");
                    break;
                case hd2::WheelSyncState::Unverified:
                    if (!active_items.empty()) {
                        st.mode_badge = TrW(L"⚠ 未检出可用战备（干扰/冷却）· 仅缓存",
                                            L"⚠ HUD Unverified (Jammed/CD) · Cache");
                    } else {
                        st.mode_badge = TrW(L"⚠ 未检出可用战备（干扰/冷却中）",
                                            L"⚠ No Callable Stratagems (Jammed/CD)");
                    }
                    break;
                case hd2::WheelSyncState::StaticReady:
                default:
                    if (st.disruptor_active) {
                        st.mode_badge = TrW(L"⚡ 认知干扰模式 · 实时直出", L"⚡ Disruptor Mode · Live");
                    } else if (cfg.pin_mission_sectors) {
                        st.mode_badge = TrW(L"战局实时识别 · 固定扇区", L"Live HUD · Pinned Sectors");
                    } else {
                        st.mode_badge = TrW(L"战局实时识别 · 双向校验", L"Live HUD Scan · Verified");
                    }
                    break;
            }
        } else {
            st.mode_badge = TrW(L"备战 4自带 + 6自定义", L"Loadout 4 + 6 Custom");
        }
        if (wheel_preview_mode) {
            st.hint_text = TrW(L"预览模式（2.5秒后自动隐藏）", L"Preview mode (auto-hides in 2.5s)");
        } else if (wheel_opened_by_gamepad) {
            if (cfg.gamepad.confirm_button != hd2::GamepadButton::None) {
                st.hint_text = TrW(L"推摇杆选区 · 按确认键呼叫", L"Tilt stick · Press confirm to call");
                st.deadzone_hint = TrW(L"推动摇杆选择\n松开关闭取消", L"Tilt stick to select\nClose wheel to cancel");
            } else if (cfg.gamepad.open_behavior == hd2::OpenKeyBehavior::Toggle) {
                st.hint_text = TrW(L"推摇杆选区 · 再按呼出键呼叫", L"Tilt stick · Tap button to call");
                st.deadzone_hint = TrW(L"推动摇杆选择\n再按呼出键取消", L"Tilt stick to select\nTap button to cancel");
            } else {
                st.hint_text = TrW(L"推摇杆选区 · 松开呼出键呼叫", L"Tilt stick · Release button to call");
                st.deadzone_hint = TrW(L"推动摇杆选择\n回中松手取消", L"Tilt stick to select\nCenter & release to cancel");
            }
        } else {
            switch (cfg.trigger_mode) {
                case hd2::TriggerMode::ReleaseOpenKey:
                    st.hint_text = (cfg.open_key_behavior == hd2::OpenKeyBehavior::Toggle)
                        ? TrW(L"滑动选区 · 再按呼出键呼叫", L"Move to select · Tap open key to call")
                        : TrW(L"滑动选区 · 松手呼叫", L"Move to select · Release to call");
                    st.deadzone_hint = (cfg.open_key_behavior == hd2::OpenKeyBehavior::Toggle)
                        ? TrW(L"滑动选择战备\n再按呼出键取消", L"Move to select\nTap open key to cancel")
                        : TrW(L"滑动选择战备\n松手取消", L"Move to select\nRelease to cancel");
                    break;
                case hd2::TriggerMode::MouseLeft:
                    st.hint_text = TrW(L"滑动选区 · 点左键呼叫", L"Move to select · Left click to call");
                    st.deadzone_hint = TrW(L"滑动选择战备\n点左键或关闭取消", L"Move to select\nClick center to cancel");
                    break;
                case hd2::TriggerMode::MouseRight:
                    st.hint_text = TrW(L"滑动选区 · 点右键呼叫", L"Move to select · Right click to call");
                    st.deadzone_hint = TrW(L"滑动选择战备\n点右键或关闭取消", L"Move to select\nClick center to cancel");
                    break;
                case hd2::TriggerMode::MouseMiddle:
                    st.hint_text = TrW(L"滑动选区 · 点中键呼叫", L"Move to select · Middle click to call");
                    st.deadzone_hint = TrW(L"滑动选择战备\n点中键或关闭取消", L"Move to select\nClick center to cancel");
                    break;
                case hd2::TriggerMode::MouseX1:
                    st.hint_text = TrW(L"滑动选区 · 点侧键X1呼叫", L"Move to select · Click Mouse X1");
                    st.deadzone_hint = TrW(L"滑动选择战备\n点中心或关闭取消", L"Move to select\nClick center to cancel");
                    break;
                case hd2::TriggerMode::MouseX2:
                    st.hint_text = TrW(L"滑动选区 · 点侧键X2呼叫", L"Move to select · Click Mouse X2");
                    st.deadzone_hint = TrW(L"滑动选择战备\n点中心或关闭取消", L"Move to select\nClick center to cancel");
                    break;
                case hd2::TriggerMode::CustomKey:
                    if (cfg.trigger_custom_vk == VK_MBUTTON) {
                        st.hint_text = TrW(L"滑动选区 · 点中键呼叫", L"Move to select · Middle click to call");
                        st.deadzone_hint = TrW(L"滑动选择战备\n点中键或关闭取消", L"Move to select\nClick center to cancel");
                    } else if (cfg.trigger_custom_vk == VK_XBUTTON1) {
                        st.hint_text = TrW(L"滑动选区 · 点侧键X1呼叫", L"Move to select · Click Mouse X1");
                        st.deadzone_hint = TrW(L"滑动选择战备\n点中心或关闭取消", L"Move to select\nClick center to cancel");
                    } else if (cfg.trigger_custom_vk == VK_XBUTTON2) {
                        st.hint_text = TrW(L"滑动选区 · 点侧键X2呼叫", L"Move to select · Click Mouse X2");
                        st.deadzone_hint = TrW(L"滑动选择战备\n点中心或关闭取消", L"Move to select\nClick center to cancel");
                    } else {
                        st.hint_text = TrW(L"滑动选区 · 按确认键呼叫", L"Move to select · Press confirm key");
                        st.deadzone_hint = TrW(L"滑动选择战备\n关闭轮盘取消", L"Move to select\nClose wheel to cancel");
                    }
                    break;
            }
        }
        if (!overlay.Render(st)) {
            AppendDiskLog("WheelOverlay::Render UpdateLayeredWindow failed gle=" +
                          std::to_string(overlay.LastUpdateError()));
        }
        last_rendered_sector = st.math.sector;
        last_rendered_item_count = active_items.size();
        last_rendered_vx = st.math.vec_x;
        last_rendered_vy = st.math.vec_y;
        last_render_tick = GetTickCount64();
        dirty_render = false;
        force_render = false;
    }

    void CancelWikiIconsFetch() {
        if (!wiki_icons_busy.load(std::memory_order_acquire)) return;
        wiki_icons_state->cancel.store(true, std::memory_order_release);
        AddLog(Tr("正在取消 Wiki 图标拉取...", "Cancelling Wiki icon download..."));
        PushStatusToUi();
    }

    void StopNetworkThreads() {
        wiki_state->cancel.store(true, std::memory_order_release);
        wiki_state->alive.store(false, std::memory_order_release);
        wiki_icons_state->cancel.store(true, std::memory_order_release);
        wiki_icons_state->alive.store(false, std::memory_order_release);
        auto_equip_state->cancel.store(true, std::memory_order_release);
        auto_equip_state->alive.store(false, std::memory_order_release);
        update_state->cancel.store(true, std::memory_order_release);
        update_state->alive.store(false, std::memory_order_release);
        if (wiki_sync_thread.joinable()) wiki_sync_thread.join();
        if (wiki_icons_thread.joinable()) wiki_icons_thread.join();
        if (auto_equip_thread.joinable()) auto_equip_thread.join();
        if (update_thread.joinable()) update_thread.join();
    }

    void CancelLoadoutAutoEquip() {
        if (!auto_equip_busy.load(std::memory_order_acquire)) return;
        auto_equip_state->cancel.store(true, std::memory_order_release);
        AddLog(Tr("正在中止空投舱自动配装...", "Cancelling Hellpod loadout auto-equip..."));
        PushStatusToUi();
    }

    void ShowAutoEquipProgressBanner() {
        HWND target_wnd = nullptr;
        std::string status_text;
        std::string preset_name;
        int done = 0;
        int total = 0;
        {
            std::lock_guard<std::mutex> lk(auto_equip_state->mtx);
            target_wnd = auto_equip_state->target_wnd;
            status_text = auto_equip_state->status_text;
            preset_name = auto_equip_state->preset_name;
        }
        done = auto_equip_state->step_done.load(std::memory_order_acquire);
        total = auto_equip_state->step_total.load(std::memory_order_acquire);

        hd2::StatusBannerState bs{};
        bs.tone = hd2::StatusBannerTone::Active;
        if (IsEn()) {
            bs.title = preset_name.empty()
                           ? L"AUTO-EQUIPPING · DO NOT TOUCH MOUSE OR KEYBOARD"
                           : hd2::Utf8ToWide("AUTO-EQUIPPING [" + preset_name + "] · DO NOT TOUCH MOUSE/KB");
            bs.cancel_hint = L"ESC / Move Mouse to Abort";
        } else {
            bs.title = preset_name.empty()
                           ? L"空投舱自动配装中 · 请勿操作鼠标和键盘"
                           : hd2::Utf8ToWide("自动配装「" + preset_name + "」· 请勿操作鼠标和键盘");
            bs.cancel_hint = L"按 Esc 或动鼠标随时中止";
        }
        bs.detail = hd2::Utf8ToWide(status_text);
        bs.step_done = done;
        bs.step_total = total;
        status_banner_hide_tick = 0;
        status_banner.Show(target_wnd, bs);
    }

    void ToggleLoadoutAutoEquip() {
        if (auto_equip_busy.load(std::memory_order_acquire)) {
            CancelLoadoutAutoEquip();
            return;
        }
        if (wheel_active) return;
        HWND fg = nullptr;
        if (!IsGameAllowed(&fg)) return;

        if (!auto_equip_busy.exchange(true)) {
            if (auto_equip_thread.joinable()) auto_equip_thread.join();
            if (!db_snapshot) RefreshDbSnapshot();
            if (!loadout_snapshot) RefreshLoadoutSnapshot();

            const hd2::LoadoutPreset* active_preset = hd2::GetActiveLoadoutPreset(cfg);
            const std::string preset_name = active_preset ? active_preset->name : std::string();

            hd2::AutoEquipRequest req{};
            req.target_wnd = fg;
            // Hellpod picker is always a dark panel; keep F9 on zero-GPU GdiSafe so we never create
            // a second D3D11/WGC session alongside the HUD worker's single persistent HDR session.
            req.backend = hd2::CaptureBackend::GdiSafe;
            req.target_slots = active_preset ? active_preset->slots : cfg.loadout_slots;
            req.saved_anchor = cfg.loadout_anchor_rect;
            req.step_delay_ms = cfg.loadout_equip_step_delay_ms;
            req.only_in_game = cfg.only_in_game;
            req.language = cfg.language;
            req.db = db_snapshot;
            req.loadout_rec = loadout_snapshot;
            req.save_debug_captures = cfg.loadout_equip_debug_captures;
            req.debug_capture_dir = debug_capture_dir;

            int planned_count = 0;
            for (const auto& s : req.target_slots) {
                if (!s.empty()) ++planned_count;
            }

            auto shared = auto_equip_state;
            shared->cancel.store(false, std::memory_order_release);
            shared->step_done.store(0, std::memory_order_release);
            shared->step_total.store(planned_count, std::memory_order_release);
            {
                std::lock_guard<std::mutex> lk(shared->mtx);
                shared->target_wnd = fg;
                shared->preset_name = preset_name;
                shared->status_text = Tr("正在定位空投舱战备选择列表...",
                                         "Detecting Hellpod stratagem picker...");
            }
            ShowAutoEquipProgressBanner();
            AddLog(preset_name.empty()
                       ? std::string(Tr("开始空投舱一键自动配装（按 Esc / 再次按热键 / 动鼠标可随时中止）",
                                        "Starting Hellpod loadout auto-equip (press Esc / hotkey / move mouse to cancel)"))
                       : (IsEn()
                              ? ("Starting Hellpod auto-equip preset [" + preset_name + "] (Esc / hotkey / move mouse to cancel)")
                              : ("开始空投舱一键自动配装「" + preset_name + "」（按 Esc / 再次按热键 / 动鼠标可随时中止）")));
            PushStatusToUi();

            HWND notify_hwnd = settings_wnd.Handle();
            auto_equip_thread = std::thread([shared = std::move(shared), req = std::move(req), notify_hwnd]() mutable {
                RoMtaScope ro_mta;
                hd2::FastScreenCapturer cap;
                auto res = hd2::LoadoutAutoEquipper::Run(
                    cap, req, shared->cancel,
                    [&](int done, int total, const std::string& status_msg) {
                        if (!shared->alive.load(std::memory_order_acquire)) return;
                        shared->step_done.store(done, std::memory_order_release);
                        shared->step_total.store(total, std::memory_order_release);
                        {
                            std::lock_guard<std::mutex> lk(shared->mtx);
                            shared->status_text = status_msg;
                        }
                        if (notify_hwnd && shared->alive.load(std::memory_order_acquire)) {
                            PostMessageW(notify_hwnd, kWmAutoEquipProgress, 0, 0);
                        }
                    });
                cap.ReleaseCaptureSession();
                cap.ReleaseGdiCache();
                if (!shared->alive.load(std::memory_order_acquire)) return;
                {
                    std::lock_guard<std::mutex> lk(shared->mtx);
                    shared->res = std::move(res);
                    shared->status_text.clear();
                }
                if (notify_hwnd && shared->alive.load(std::memory_order_acquire)) {
                    PostMessageW(notify_hwnd, kWmAutoEquipDone, 0, 0);
                }
            });
        }
    }

    void FinishLoadoutAutoEquipOnMainThread() {
        if (auto_equip_thread.joinable()) auto_equip_thread.join();
        hd2::AutoEquipResult res;
        HWND target_wnd = nullptr;
        {
            std::lock_guard<std::mutex> lk(auto_equip_state->mtx);
            res = std::move(auto_equip_state->res);
            target_wnd = auto_equip_state->target_wnd;
            auto_equip_state->status_text.clear();
        }
        auto_equip_busy.store(false, std::memory_order_release);

        if (res.calibrated_now && res.anchor_rect.Valid()) {
            cfg.loadout_anchor_rect = res.anchor_rect;
            std::string err;
            SaveConfigChecked(err);
        }
        if (cfg.loadout_equip_debug_captures) {
            std::lock_guard<std::mutex> fs_lk(debug_fs_mtx);
            debug_capture_count = CountDebugCaptureFiles();
        }
        if (res.ok || res.equipped_count > 0) {
            // Player just equipped a loadout in the Hellpod: clear previous mission HUD cache & pinned sectors.
            ClearMissionHudCache();
        }
        for (const auto& line : res.trace_lines) {
            AppendDiskLog(line);
        }
        if (!res.message.empty()) {
            AddLog(res.message);
        }

        // Briefly show completion/abort result on the top-center tactical HUD banner, then auto-hide cleanly.
        {
            hd2::StatusBannerState bs{};
            bs.tone = res.ok ? hd2::StatusBannerTone::Success : hd2::StatusBannerTone::Warning;
            if (res.ok) {
                bs.title = TrW(L"自动配装完成 · 现在可以自由操作", L"AUTO-EQUIP COMPLETE · READY");
            } else if (res.cancelled) {
                bs.title = TrW(L"自动配装已安全中止", L"AUTO-EQUIP CANCELLED");
            } else {
                bs.title = TrW(L"自动配装未全部完成", L"AUTO-EQUIP INCOMPLETE");
            }
            bs.detail = hd2::Utf8ToWide(res.message);
            bs.step_done = res.equipped_count + res.skipped_already_equipped;
            bs.step_total = res.target_count;
            status_banner.Show(target_wnd, bs);
            status_banner_hide_tick = GetTickCount64() + (res.ok ? 1800u : 2400u);
            UpdateTimerCadence();
        }
        nlohmann::json msg = {
            {"type", "loadout_equip_done"},
            {"ok", res.ok},
            {"cancelled", res.cancelled},
            {"equipped", res.equipped_count},
            {"skipped", res.skipped_already_equipped},
            {"failed", res.failed_count},
            {"message", res.message},
        };
        settings_wnd.PostJsonToUi(msg.dump());
        PushStatusToUi();
    }

    void StartWikiIconsFetchAsync() {
        if (wiki_icons_busy.exchange(true)) return;
        if (wiki_icons_thread.joinable()) wiki_icons_thread.join();

        AddLog(Tr("开始从 helldivers.wiki.gg 拉取缺失的战备图标...",
                  "Downloading missing stratagem icons from helldivers.wiki.gg..."));

        std::vector<hd2::StratagemEntry> entries = db.Entries();
        const auto game_dir = icon_cache_dir;
        const auto wiki_dir = wiki_icons_dir;
        HWND notify_hwnd = settings_wnd.Handle();
        auto shared = wiki_icons_state;
        shared->cancel.store(false, std::memory_order_release);
        shared->progress_done.store(0, std::memory_order_release);
        shared->progress_total.store(0, std::memory_order_release);
        PushStatusToUi();

        wiki_icons_thread = std::thread([shared = std::move(shared), entries = std::move(entries),
                                         game_dir, wiki_dir, notify_hwnd]() mutable {
            ComScope com;
            uint64_t last_progress_post = 0;
            auto res = hd2::WikiIconFetcher::FetchMissingIcons(
                entries, game_dir, wiki_dir, shared->cancel,
                [&](int done, int total) {
                    shared->progress_done.store(done, std::memory_order_release);
                    shared->progress_total.store(total, std::memory_order_release);
                    const uint64_t now_tick = GetTickCount64();
                    if (notify_hwnd && shared->alive.load(std::memory_order_acquire) &&
                        (done == total || (now_tick - last_progress_post) >= 120u)) {
                        last_progress_post = now_tick;
                        PostMessageW(notify_hwnd, kWmWikiIconsProgress, 0, 0);
                    }
                });
            if (!shared->alive.load(std::memory_order_acquire)) return;
            {
                std::lock_guard<std::mutex> lk(shared->mtx);
                shared->res = std::move(res);
            }
            if (notify_hwnd && shared->alive.load(std::memory_order_acquire)) {
                PostMessageW(notify_hwnd, kWmWikiIconsDone, 0, 0);
            }
        });
    }

    void FinishWikiIconsFetchOnMainThread() {
        if (wiki_icons_thread.joinable()) wiki_icons_thread.join();
        hd2::WikiIconFetchResult res;
        {
            std::lock_guard<std::mutex> lk(wiki_icons_state->mtx);
            res = std::move(wiki_icons_state->res);
        }
        wiki_icons_busy.store(false);

        for (auto& [id, img] : res.fetched_icons) {
            loadout_rec.RegisterWikiIcon(id, std::move(img));
        }
        wiki_icon_count = loadout_rec.WikiIconCount();
        if (!res.fetched_icons.empty()) {
            overlay.ClearBitmapCache();
            loadout_snapshot.reset();
        }

        if (res.ok) {
            if (res.requested_count == 0) {
                AddLog(Tr("所有战备图标已完整缓存，无需重复下载",
                          "All stratagem icons are already cached; nothing to download"));
            } else if (IsEn()) {
                AddLog("Wiki icon download complete: " + std::to_string(res.downloaded_count) +
                       " fetched, " + std::to_string(res.failed_count) + " failed");
            } else {
                AddLog("Wiki 图标拉取完成: 新增 " + std::to_string(res.downloaded_count) +
                       " 张" + (res.failed_count > 0 ? ("，失败 " + std::to_string(res.failed_count) + " 张") : ""));
            }
        } else if (res.cancelled) {
            AddLog(IsEn()
                       ? ("Wiki icon download cancelled (" + std::to_string(res.downloaded_count) + " saved)")
                       : ("已取消 Wiki 图标拉取（本次已保存 " + std::to_string(res.downloaded_count) + " 张）"));
        } else {
            AddLog(std::string(Tr("Wiki 图标拉取失败: ", "Wiki icon download failed: ")) + res.error);
        }

        nlohmann::json msg = {
            {"type", "wiki_icons_done"},
            {"ok", res.ok},
            {"cancelled", res.cancelled},
            {"requested", res.requested_count},
            {"downloaded", res.downloaded_count},
            {"failed", res.failed_count},
            {"skipped", res.skipped_count},
            {"error", res.error},
        };
        settings_wnd.PostJsonToUi(msg.dump());
        PushStatusToUi();
    }

    void StartWikiSyncAsync() {
        if (wiki_sync_busy.exchange(true)) return;
        if (wiki_sync_thread.joinable()) wiki_sync_thread.join();

        AddLog(Tr("开始直连 helldivers.wiki.gg 同步战备库...",
                  "Syncing stratagem database from helldivers.wiki.gg..."));
        PushStatusToUi();

        hd2::StratagemDatabase copy_db = db;
        HWND notify_hwnd = settings_wnd.Handle();
        auto shared = wiki_state;
        shared->cancel.store(false, std::memory_order_release);

        wiki_sync_thread = std::thread([shared = std::move(shared), copy_db = std::move(copy_db), notify_hwnd]() mutable {
            const auto res = copy_db.SyncFromHelldiversWiki(&shared->cancel);
            if (!shared->alive.load(std::memory_order_acquire)) return;
            {
                std::lock_guard<std::mutex> lk(shared->mtx);
                shared->res = res;
                shared->db_snapshot = std::move(copy_db);
            }
            if (notify_hwnd && shared->alive.load(std::memory_order_acquire)) {
                PostMessageW(notify_hwnd, kWmWikiSyncDone, 0, 0);
            }
        });
    }

    void FinishWikiSyncOnMainThread() {
        if (wiki_sync_thread.joinable()) wiki_sync_thread.join();
        hd2::WikiSyncResult res;
        {
            std::lock_guard<std::mutex> lk(wiki_state->mtx);
            res = wiki_state->res;
            if (res.ok) {
                // Reconcile any custom / hud_discovered additions, edits, or deletions made while sync was in flight!
                wiki_state->db_snapshot.PreserveCustomEntriesFrom(db);
                db = std::move(wiki_state->db_snapshot);
                RefreshDbSnapshot();
            }
        }
        wiki_sync_busy.store(false);

        if (res.ok) {
            std::string save_err;
            if (!db.SaveToFile(db_path, save_err)) {
                AddLog(std::string(Tr("保存战备库失败: ", "Failed to save stratagem database: ")) + save_err);
            }
            if (IsEn()) {
                AddLog("Wiki sync complete: " + std::to_string(res.total_count) +
                       " stratagems (" + std::to_string(res.added_count) +
                       " added, " + std::to_string(res.updated_count) + " updated)");
            } else {
                AddLog("Wiki 同步成功: 共 " + std::to_string(res.total_count) +
                       " 条战备 (新增 " + std::to_string(res.added_count) +
                       ", 更新 " + std::to_string(res.updated_count) + ")");
            }
        } else {
            AddLog(std::string(Tr("Wiki 同步失败: ", "Wiki sync failed: ")) + res.error);
        }

        nlohmann::json msg = {
            {"type", "wiki_sync_done"},
            {"ok", res.ok},
            {"total", res.total_count},
            {"added", res.added_count},
            {"updated", res.updated_count},
            {"error", res.error},
        };
        settings_wnd.PostJsonToUi(msg.dump());
        PushStateToUi();
    }

    void StartUpdateCheckAsync(bool manual, bool from_tray = false) {
        if (update_downloading.load(std::memory_order_acquire)) {
            if (manual) {
                settings_wnd.PostJsonToUi(nlohmann::json{
                    {"type", "toast"},
                    {"message", Tr("正在下载更新，请稍候...", "Update download is already in progress...")},
                }.dump());
            }
            return;
        }
        if (update_checking.exchange(true)) {
            if (manual) {
                settings_wnd.PostJsonToUi(nlohmann::json{
                    {"type", "toast"},
                    {"message", Tr("正在检查更新，请稍候...", "Already checking for updates...")},
                }.dump());
            }
            return;
        }
        if (update_thread.joinable()) update_thread.join();

        if (manual) {
            AddLog(Tr("正在检查 GitHub 最新版本...", "Checking GitHub Releases for updates..."));
        }
        HWND notify_hwnd = settings_wnd.Handle();
        auto shared = update_state;
        shared->cancel.store(false, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lk(shared->mtx);
            shared->manual_check = manual;
            shared->from_tray = from_tray;
        }
        PushStatusToUi();

        update_thread = std::thread([shared = std::move(shared), notify_hwnd]() {
            auto res = hd2::CheckForUpdates(HD2_APP_VERSION, &shared->cancel);
            if (!shared->alive.load(std::memory_order_acquire)) return;
            {
                std::lock_guard<std::mutex> lk(shared->mtx);
                shared->check_res = std::move(res);
            }
            if (notify_hwnd && shared->alive.load(std::memory_order_acquire)) {
                PostMessageW(notify_hwnd, kWmUpdateCheckDone, 0, 0);
            }
        });
    }

    void FinishUpdateCheckOnMainThread() {
        if (update_thread.joinable()) update_thread.join();
        hd2::UpdateCheckResult res;
        bool manual = false;
        bool from_tray = false;
        {
            std::lock_guard<std::mutex> lk(update_state->mtx);
            res = std::move(update_state->check_res);
            manual = update_state->manual_check;
            from_tray = update_state->from_tray;
        }
        update_checking.store(false, std::memory_order_release);

        if (res.cancelled) {
            PushStatusToUi();
            return;
        }

        update_checked_once = true;
        update_last_check_ok = res.ok;
        if (res.ok) {
            update_last_error.clear();
            latest_release = res.release;
            update_available = res.update_available;
            if (res.update_available) {
                const std::string ver_label = "v" + res.release.version;
                AddLog(IsEn()
                           ? ("New version available: " + ver_label + " (current v" HD2_APP_VERSION "). Click One-Click Update in Overview.")
                           : ("发现新版本 " + ver_label + "（当前 v" HD2_APP_VERSION "），可在总览页一键更新并重启"));
                if (!settings_wnd.IsVisible()) {
                    tray.ShowBalloon(
                        TrW(L"HD2 战备轮盘 — 发现新版本", L"HD2 Stratagem Wheel — Update Available"),
                        IsEn()
                            ? hd2::Utf8ToWide("New version " + ver_label + " is ready. Open Settings to update with one click.")
                            : hd2::Utf8ToWide("发现新版本 " + ver_label + "，打开设置面板即可一键更新。"));
                }
                if (from_tray) {
                    settings_wnd.ShowAndFocus();
                }
            } else {
                if (manual) {
                    AddLog(IsEn()
                               ? ("Already up to date (v" HD2_APP_VERSION ")")
                               : ("当前已是最新版本 (v" HD2_APP_VERSION ")"));
                }
                if (from_tray && !settings_wnd.IsVisible()) {
                    tray.ShowBalloon(
                        TrW(L"HD2 战备轮盘 — 检查更新", L"HD2 Stratagem Wheel — Updates"),
                        TrW(L"当前已是最新版本 v" HD2_APP_VERSION_W L"。",
                            L"You are already running the latest version v" HD2_APP_VERSION_W L"."));
                }
            }
        } else {
            update_last_error = res.error;
            AddLog(std::string(Tr("检查更新失败: ", "Update check failed: ")) + res.error);
            if (from_tray && !settings_wnd.IsVisible()) {
                tray.ShowBalloon(
                    TrW(L"HD2 战备轮盘 — 检查更新失败", L"HD2 Stratagem Wheel — Update Check Failed"),
                    hd2::Utf8ToWide(res.error));
            }
        }

        nlohmann::json msg = {
            {"type", "update_check_done"},
            {"ok", res.ok},
            {"manual", manual},
            {"update_available", res.ok && res.update_available},
            {"latest_version", res.release.version},
            {"latest_tag", res.release.tag_name},
            {"error", res.error},
        };
        settings_wnd.PostJsonToUi(msg.dump());
        PushStatusToUi();
    }

    void StartUpdateDownloadAsync() {
        if (update_checking.load(std::memory_order_acquire) ||
            update_downloading.load(std::memory_order_acquire)) {
            return;
        }
        if (auto_equip_busy.load(std::memory_order_acquire)) {
            settings_wnd.PostJsonToUi(nlohmann::json{
                {"type", "toast"},
                {"message", Tr("请等待空投舱自动配装完成后再更新", "Please wait for auto-equip to finish before updating")},
            }.dump());
            return;
        }
        if (latest_release.download_url.empty()) {
            settings_wnd.PostJsonToUi(nlohmann::json{
                {"type", "toast"},
                {"message", Tr("该版本未提供自动更新 ZIP 资源，请前往 GitHub Release 手动下载",
                               "No downloadable ZIP asset found for this release. Please open GitHub Releases.")},
            }.dump());
            return;
        }

        if (!update_downloading.exchange(true)) {
            if (update_thread.joinable()) update_thread.join();

            update_last_error.clear();
            const std::string ver_label = !latest_release.version.empty()
                                              ? ("v" + latest_release.version)
                                              : latest_release.tag_name;
            AddLog(IsEn()
                       ? ("Downloading update " + ver_label + " from GitHub Releases...")
                       : ("开始从 GitHub Release 下载更新 " + ver_label + "..."));

            hd2::ReleaseInfo rel_copy = latest_release;
            hd2::StratagemDatabase db_copy = db;
            const auto target_dir = base_dir;
            const auto cur_exe = exe_path;
            HWND notify_hwnd = settings_wnd.Handle();
            auto shared = update_state;
            shared->cancel.store(false, std::memory_order_release);
            shared->phase.store(static_cast<int>(hd2::UpdateStagePhase::Downloading), std::memory_order_release);
            shared->downloaded_bytes.store(0, std::memory_order_release);
            shared->total_bytes.store(rel_copy.asset_size, std::memory_order_release);
            PushStatusToUi();

            update_thread = std::thread([shared = std::move(shared),
                                         rel_copy = std::move(rel_copy),
                                         db_copy = std::move(db_copy),
                                         target_dir, cur_exe, notify_hwnd]() mutable {
                uint64_t last_post = 0;
                int last_phase = -1;
                auto res = hd2::DownloadAndStageUpdate(
                    rel_copy, target_dir, cur_exe, &db_copy, &shared->cancel,
                    [&](hd2::UpdateStagePhase phase, uint64_t done, uint64_t total) {
                        const int p = static_cast<int>(phase);
                        shared->phase.store(p, std::memory_order_release);
                        shared->downloaded_bytes.store(done, std::memory_order_release);
                        shared->total_bytes.store(total, std::memory_order_release);
                        const uint64_t now_tick = GetTickCount64();
                        if (notify_hwnd && shared->alive.load(std::memory_order_acquire) &&
                            (p != last_phase || (now_tick - last_post) >= 100u || (total > 0 && done >= total))) {
                            last_post = now_tick;
                            last_phase = p;
                            PostMessageW(notify_hwnd, kWmUpdateProgress, 0, 0);
                        }
                    });
                if (!shared->alive.load(std::memory_order_acquire)) return;
                {
                    std::lock_guard<std::mutex> lk(shared->mtx);
                    shared->stage_res = std::move(res);
                }
                if (notify_hwnd && shared->alive.load(std::memory_order_acquire)) {
                    PostMessageW(notify_hwnd, kWmUpdateStageDone, 0, 0);
                }
            });
        }
    }

    void CancelUpdateDownload() {
        if (!update_downloading.load(std::memory_order_acquire)) return;
        update_state->cancel.store(true, std::memory_order_release);
        AddLog(Tr("正在取消更新下载...", "Cancelling update download..."));
        PushStatusToUi();
    }

    void FinishUpdateStageOnMainThread() {
        if (update_thread.joinable()) update_thread.join();
        hd2::UpdateStageResult res;
        {
            std::lock_guard<std::mutex> lk(update_state->mtx);
            res = std::move(update_state->stage_res);
        }
        update_downloading.store(false, std::memory_order_release);
        update_state->phase.store(static_cast<int>(hd2::UpdateStagePhase::Idle), std::memory_order_release);

        if (!res.ok) {
            if (res.cancelled) {
                AddLog(Tr("已取消更新下载", "Update download cancelled"));
            } else {
                update_last_error = res.error;
                AddLog(std::string(Tr("更新准备失败: ", "Update preparation failed: ")) + res.error);
            }
            settings_wnd.PostJsonToUi(nlohmann::json{
                {"type", "update_stage_done"},
                {"ok", false},
                {"cancelled", res.cancelled},
                {"error", res.error},
            }.dump());
            PushStatusToUi();
            return;
        }

        const auto launch = hd2::LaunchStagedUpdater(res, base_dir, settings_wnd.Handle());
        if (!launch.ok) {
            std::error_code ec;
            if (!res.staging_dir.empty()) {
                std::filesystem::remove_all(res.staging_dir, ec);
            }
            if (launch.user_cancelled_uac) {
                AddLog(Tr("已取消管理员授权，本次更新未执行", "Administrator elevation cancelled; update aborted"));
            } else {
                update_last_error = launch.error;
                AddLog(std::string(Tr("启动更新器失败: ", "Failed to launch updater helper: ")) + launch.error);
            }
            settings_wnd.PostJsonToUi(nlohmann::json{
                {"type", "update_stage_done"},
                {"ok", false},
                {"cancelled", launch.user_cancelled_uac},
                {"error", launch.error},
            }.dump());
            PushStatusToUi();
            return;
        }

        AddLog(IsEn()
                   ? ("Update v" + res.new_version + " verified and staged. Restarting to apply...")
                   : ("新版本 v" + res.new_version + " 校验通过，正在退出并自动替换重启..."));
        AppendDiskLog("Staged update launched (elevated=" + std::string(launch.used_elevation ? "1" : "0") +
                      ", sha256=" + res.verified_sha256 + "), exiting for replacement -> v" + res.new_version);
        PostQuitMessage(0);
    }

    nlohmann::json BuildHudItemsJson() const {
        nlohmann::json hud_arr = nlohmann::json::array();
        for (const auto& it : cached_hud_items) {
            hud_arr.push_back({
                {"id", it.stratagem_id},
                {"name_en", it.name_en},
                {"name_zh", it.name_zh},
                {"display_name", it.LocalizedName(cfg.language)},
                {"code", hd2::CodeToString(it.code)},
                {"color", hd2::ColorToString(it.color)},
                {"db_verified", it.db_verified},
                {"unknown_new", it.unknown_new},
                {"on_cooldown", it.on_cooldown},
                {"min_score", it.min_arrow_score},
            });
        }
        return hud_arr;
    }

    nlohmann::json BuildUnknownDiscoveredJson() const {
        nlohmann::json unk_arr = nlohmann::json::array();
        for (const auto& u : unknown_discovered) {
            unk_arr.push_back({
                {"code", u.code},
                {"color", hd2::ColorToString(u.color)},
            });
        }
        return unk_arr;
    }

    nlohmann::json BuildLogsJson() {
        nlohmann::json log_arr = nlohmann::json::array();
        std::lock_guard<std::mutex> lk(logs_mtx);
        for (const auto& l : logs) log_arr.push_back(l);
        return log_arr;
    }

    nlohmann::json BuildStatusJson() {
        return {
            {"game_foreground", last_game_fg},
            {"is_elevated", is_elevated},
            {"fg_access_denied", fg_access_denied},
            {"synced_at_utc", db.SyncedAtUtc()},
            {"cached_icon_count", cached_icon_count},
            {"wiki_icon_count", wiki_icon_count},
            {"wiki_icons_busy", wiki_icons_busy.load(std::memory_order_acquire)},
            {"wiki_icons_done", wiki_icons_state->progress_done.load(std::memory_order_acquire)},
            {"wiki_icons_total", wiki_icons_state->progress_total.load(std::memory_order_acquire)},
            {"debug_capture_count", debug_capture_count},
            {"log_file_bytes", GetDiskLogBytes()},
            {"last_capture_ms", last_capture_ms},
            {"last_hud_ms", last_hud_ms},
            {"pinned_count", static_cast<int>(mission_pinned_items.size())},
            {"disruptor_active", disruptor_state.IsStickyActive(GetTickCount64())},
            {"hd2_settings_found", hd2_settings.found},
            {"hd2_exclusive_fullscreen", hd2_settings.IsExclusiveFullscreen()},
            {"hd2_settings_summary", hd2_settings.Summary()},
            {"config_load_warning", config_load_warning},
            {"gamepad_available", gamepad.IsAvailable()},
            {"gamepad_connected", gamepad.IsConnected()},
            {"gamepad_index", gamepad.ActiveControllerIndex()},
            {"auto_equip_busy", auto_equip_busy.load(std::memory_order_acquire)},
            {"auto_equip_status", [&]() -> std::string {
                std::lock_guard<std::mutex> lk(auto_equip_state->mtx);
                return auto_equip_state->status_text;
            }()},
            {"last_called_name", last_called_code.empty()
                                     ? std::string()
                                     : (IsEn() ? last_called_name_en : last_called_name_zh)},
            {"app_version", HD2_APP_VERSION},
            {"github_releases_url", HD2_GITHUB_RELEASES_URL},
            {"update", {
                {"checking", update_checking.load(std::memory_order_acquire)},
                {"downloading", update_downloading.load(std::memory_order_acquire)},
                {"cancelling", update_downloading.load(std::memory_order_acquire) &&
                               update_state->cancel.load(std::memory_order_acquire)},
                {"phase", update_state->phase.load(std::memory_order_acquire)},
                {"downloaded_bytes", update_state->downloaded_bytes.load(std::memory_order_acquire)},
                {"total_bytes", update_state->total_bytes.load(std::memory_order_acquire)},
                {"checked_once", update_checked_once},
                {"last_check_ok", update_last_check_ok},
                {"update_available", update_available},
                {"error", update_last_error},
                {"latest_tag", latest_release.tag_name},
                {"latest_version", latest_release.version},
                {"release_title", latest_release.title},
                {"release_notes", latest_release.body},
                {"release_url", latest_release.html_url},
                {"published_at", latest_release.published_at},
                {"asset_name", latest_release.asset_name},
                {"asset_size", latest_release.asset_size},
                {"has_download_url", !latest_release.download_url.empty()},
                {"has_sha256", !latest_release.sha256.empty()},
            }},
        };
    }

    void PushStatusToUi() {
        nlohmann::json root = {
            {"type", "status_update"},
            {"last_hud_items", BuildHudItemsJson()},
            {"unknown_discovered", BuildUnknownDiscoveredJson()},
            {"logs", BuildLogsJson()},
            {"status", BuildStatusJson()},
        };
        settings_wnd.PostJsonToUi(root.dump());
    }

    void PushStateToUi() {
        nlohmann::json strat_arr = nlohmann::json::array();
        for (const auto& e : db.Entries()) {
            strat_arr.push_back({
                {"id", e.id},
                {"name_en", e.name_en},
                {"name_zh", e.name_zh},
                {"display_name", e.DisplayName(cfg.language)},
                {"code", hd2::CodeToString(e.code)},
                {"color", hd2::ColorToString(e.color)},
                {"category", e.category},
                {"cooldown", e.cooldown},
                {"source", e.source},
            });
        }

        nlohmann::json root = {
            {"type", "state"},
            {"config", hd2::ConfigToJson(cfg)},
            {"stratagems", std::move(strat_arr)},
            {"last_hud_items", BuildHudItemsJson()},
            {"unknown_discovered", BuildUnknownDiscoveredJson()},
            {"logs", BuildLogsJson()},
            {"status", BuildStatusJson()},
        };
        settings_wnd.PostJsonToUi(root.dump());
    }

    void HandleWebMessage(const std::string& raw_json) {
        try {
            const auto msg = nlohmann::json::parse(raw_json);
            if (!msg.is_object()) return;
            const std::string type = SafeJsonString(msg, "type");
            if (type == "init") {
                PushStateToUi();
                if (!post_update_toast.empty()) {
                    settings_wnd.PostJsonToUi(nlohmann::json{
                        {"type", "toast"},
                        {"message", post_update_toast},
                    }.dump());
                    post_update_toast.clear();
                }
            } else if (type == "set_language" && msg.contains("language") && msg["language"].is_string()) {
                const hd2::UiLanguage next_lang = hd2::StringToLanguage(msg["language"].get<std::string>());
                if (next_lang != cfg.language) {
                    cfg.language = next_lang;
                    std::string err;
                    SaveConfigChecked(err);
                    ApplyLanguageToNativeUi();
                    AddLog(Tr("界面语言已切换为简体中文", "Language switched to English"));
                }
                PushStateToUi();
            } else if (type == "save_config" && msg.contains("config")) {
                const bool was_file_log = cfg.enable_file_logging;
                const bool was_pin = cfg.pin_mission_sectors;
                hd2::ConfigFromJson(msg["config"], cfg);
                SyncFileLoggingFlag();
                if (!was_file_log && cfg.enable_file_logging) {
                    AppendDiskLog("=== File logging enabled (pid=" + std::to_string(GetCurrentProcessId()) + ") ===");
                }
                if (was_pin && !cfg.pin_mission_sectors) {
                    ResetMissionPins();
                    StripCooldownPlaceholdersFromCache();
                }
                if (cfg.capture_backend == hd2::CaptureBackend::GdiSafe) {
                    RequestWorkerReleaseCaptureSession();
                }
                std::string err;
                const bool saved_ok = SaveConfigChecked(err);
                if (saved_ok) {
                    config_load_warning.clear();
                }
                input.ApplyConfig(cfg);
                gamepad.ApplyConfig(cfg.gamepad);
                ApplyLanguageToNativeUi();
                HWND fg_now = nullptr;
                const bool game_fg = hd2::InputEngine::IsForegroundHelldivers2(&fg_now);
                SyncCrosshairOverlay(fg_now, game_fg);
                UpdateGamepadPolling();
                UpdateTimerCadence();
                if (saved_ok) {
                    AddLog(Tr("设置已保存", "Settings saved"));
                }
                settings_wnd.PostJsonToUi(nlohmann::json{
                    {"type", "config_saved"},
                    {"ok", saved_ok},
                    {"error", err},
                }.dump());
                PushStateToUi();
            } else if (type == "switch_profile") {
                const std::string pid = SafeJsonString(msg, "id");
                if (!pid.empty()) {
                    SwitchProfileAndApply(pid);
                    settings_wnd.PostJsonToUi(nlohmann::json{
                        {"type", "toast"},
                        {"message", Tr("已切换配置预设", "Profile switched")},
                    }.dump());
                }
            } else if (type == "create_profile") {
                const std::string pname = SafeJsonString(msg, "name");
                const std::string new_id = hd2::CreateProfileFromActive(cfg, pname);
                std::string err;
                SaveConfigChecked(err);
                AddLog(std::string(Tr("已新建配置预设: ", "Created profile: ")) + pname);
                settings_wnd.PostJsonToUi(nlohmann::json{
                    {"type", "toast"},
                    {"message", Tr("已新建并切换到该预设", "Created & switched to new profile")},
                    {"profile_id", new_id},
                }.dump());
                PushStateToUi();
            } else if (type == "rename_profile") {
                const std::string pid = SafeJsonString(msg, "id");
                const std::string pname = SafeJsonString(msg, "name");
                if (hd2::RenameProfile(cfg, pid, pname)) {
                    std::string err;
                    SaveConfigChecked(err);
                    AddLog(std::string(Tr("已重命名配置预设: ", "Renamed profile: ")) + pname);
                    settings_wnd.PostJsonToUi(nlohmann::json{
                        {"type", "toast"},
                        {"message", Tr("预设已重命名", "Profile renamed")},
                    }.dump());
                    PushStateToUi();
                }
            } else if (type == "delete_profile") {
                const std::string pid = SafeJsonString(msg, "id");
                const bool deleting_active = (pid == cfg.active_profile_id);
                if (hd2::DeleteProfile(cfg, pid)) {
                    if (deleting_active) {
                        ResetMissionPins();
                        StripCooldownPlaceholdersFromCache();
                    }
                    std::string err;
                    SaveConfigChecked(err);
                    input.ApplyConfig(cfg);
                    HWND fg_now = nullptr;
                    const bool game_fg = hd2::InputEngine::IsForegroundHelldivers2(&fg_now);
                    SyncCrosshairOverlay(fg_now, game_fg);
                    UpdateTimerCadence();
                    AddLog(Tr("已删除配置预设", "Deleted profile"));
                    settings_wnd.PostJsonToUi(nlohmann::json{
                        {"type", "toast"},
                        {"message", Tr("已删除预设", "Profile deleted")},
                    }.dump());
                    PushStateToUi();
                }
            } else if (type == "reset_mission_pins") {
                ClearMissionHudCache();
                AddLog(Tr("已重置本局固定扇区记忆", "Reset mission pinned sectors"));
                settings_wnd.PostJsonToUi(nlohmann::json{
                    {"type", "toast"},
                    {"message", Tr("已重置本局固定扇区", "Mission sector pins reset")},
                }.dump());
                PushStatusToUi();
            } else if (type == "fetch_wiki_icons") {
                StartWikiIconsFetchAsync();
            } else if (type == "cancel_wiki_icons") {
                CancelWikiIconsFetch();
            } else if (type == "cancel_loadout_equip") {
                CancelLoadoutAutoEquip();
            } else if (type == "select_loadout_preset") {
                const std::string pid = SafeJsonString(msg, "id");
                if (!pid.empty() && hd2::SwitchActiveLoadoutPreset(cfg, pid)) {
                    std::string err;
                    SaveConfigChecked(err);
                    const hd2::LoadoutPreset* cur = hd2::GetActiveLoadoutPreset(cfg);
                    const std::string pname = cur ? cur->name : pid;
                    AddLog(IsEn() ? ("Switched auto-equip preset: " + pname)
                                  : ("已切换自动配装预设: " + pname));
                    settings_wnd.PostJsonToUi(nlohmann::json{
                        {"type", "toast"},
                        {"message", IsEn() ? ("Switched preset: " + pname) : ("已切换配装预设：" + pname)},
                    }.dump());
                }
                PushStateToUi();
            } else if (type == "create_loadout_preset") {
                const std::string pname = SafeJsonString(msg, "name");
                std::array<std::string, 4> slots{};
                if (const hd2::LoadoutPreset* cur = hd2::GetActiveLoadoutPreset(cfg)) {
                    slots = cur->slots;
                }
                if (msg.contains("slots") && msg["slots"].is_array()) {
                    slots = {};
                    for (size_t i = 0; i < 4 && i < msg["slots"].size(); ++i) {
                        if (msg["slots"][i].is_string()) {
                            slots[i] = msg["slots"][i].get<std::string>();
                        }
                    }
                }
                const std::string new_id = hd2::CreateLoadoutPreset(cfg, pname, slots);
                std::string err;
                SaveConfigChecked(err);
                const hd2::LoadoutPreset* cur = hd2::GetActiveLoadoutPreset(cfg);
                const std::string final_name = cur ? cur->name : pname;
                AddLog(IsEn() ? ("Created auto-equip preset: " + final_name)
                              : ("已新建自动配装预设: " + final_name));
                settings_wnd.PostJsonToUi(nlohmann::json{
                    {"type", "toast"},
                    {"message", IsEn() ? ("Created preset: " + final_name) : ("已新建配装预设：" + final_name)},
                    {"preset_id", new_id},
                }.dump());
                PushStateToUi();
            } else if (type == "rename_loadout_preset") {
                const std::string pid = SafeJsonString(msg, "id");
                const std::string pname = SafeJsonString(msg, "name");
                if (!pid.empty() && hd2::RenameLoadoutPreset(cfg, pid, pname)) {
                    std::string err;
                    SaveConfigChecked(err);
                    AddLog(IsEn() ? ("Renamed auto-equip preset: " + pname)
                                  : ("已重命名自动配装预设: " + pname));
                    settings_wnd.PostJsonToUi(nlohmann::json{
                        {"type", "toast"},
                        {"message", Tr("配装预设已重命名", "Loadout preset renamed")},
                    }.dump());
                }
                PushStateToUi();
            } else if (type == "delete_loadout_preset") {
                const std::string pid = SafeJsonString(msg, "id");
                if (!pid.empty() && hd2::DeleteLoadoutPreset(cfg, pid)) {
                    std::string err;
                    SaveConfigChecked(err);
                    AddLog(Tr("已删除自动配装预设", "Deleted auto-equip loadout preset"));
                    settings_wnd.PostJsonToUi(nlohmann::json{
                        {"type", "toast"},
                        {"message", Tr("已删除配装预设", "Loadout preset deleted")},
                    }.dump());
                }
                PushStateToUi();
            } else if (type == "update_loadout_preset_slots") {
                const std::string pid = SafeJsonString(msg, "id", cfg.active_loadout_preset_id);
                std::array<std::string, 4> slots{};
                if (msg.contains("slots") && msg["slots"].is_array()) {
                    for (size_t i = 0; i < 4 && i < msg["slots"].size(); ++i) {
                        if (msg["slots"][i].is_string()) {
                            slots[i] = msg["slots"][i].get<std::string>();
                        }
                    }
                }
                if (hd2::UpdateLoadoutPresetSlots(cfg, pid, slots)) {
                    std::string err;
                    SaveConfigChecked(err);
                }
                PushStateToUi();
            } else if (type == "import_hud_to_loadout_preset") {
                const std::string pid = SafeJsonString(msg, "id", cfg.active_loadout_preset_id);
                std::array<std::string, 4> slots{};
                int filled = 0;
                for (const auto& it : cached_hud_items) {
                    if (it.db_verified && it.color != hd2::StratagemColor::Yellow && filled < 4) {
                        slots[static_cast<size_t>(filled++)] = it.stratagem_id;
                    }
                }
                if (filled > 0 && hd2::UpdateLoadoutPresetSlots(cfg, pid, slots)) {
                    std::string err;
                    SaveConfigChecked(err);
                    const std::string n_str = std::to_string(filled);
                    AddLog(IsEn() ? ("Imported " + n_str + " stratagem(s) from HUD into auto-equip preset")
                                  : ("已从最近战局 HUD 导入 " + n_str + " 个战备到当前配装预设"));
                    settings_wnd.PostJsonToUi(nlohmann::json{
                        {"type", "toast"},
                        {"message", IsEn() ? ("Imported " + n_str + " stratagem(s) from HUD")
                                           : ("已从战局 HUD 导入 " + n_str + " 个战备")},
                    }.dump());
                } else {
                    settings_wnd.PostJsonToUi(nlohmann::json{
                        {"type", "toast"},
                        {"message", Tr("暂无战局识别记录，请先进战局按一次呼出键",
                                       "No HUD scan recorded yet. Open your stratagem list in-mission first.")},
                    }.dump());
                }
                PushStateToUi();
            } else if (type == "sync_loadout_preset_to_46") {
                const std::string pid = SafeJsonString(msg, "id", cfg.active_loadout_preset_id);
                const hd2::LoadoutPreset* found = nullptr;
                for (const auto& p : cfg.loadout_presets) {
                    if (p.id == pid) {
                        found = &p;
                        break;
                    }
                }
                if (!found) found = hd2::GetActiveLoadoutPreset(cfg);
                if (found) {
                    cfg.loadout_slots = found->slots;
                    hd2::SyncActiveFieldsToProfile(cfg);
                    std::string err;
                    SaveConfigChecked(err);
                    AddLog(IsEn() ? ("Synced auto-equip preset [" + found->name + "] to 4+6 wheel slots")
                                  : ("已将自动配装预设「" + found->name + "」同步到 4+6 轮盘槽位"));
                    settings_wnd.PostJsonToUi(nlohmann::json{
                        {"type", "toast"},
                        {"message", Tr("已同步到 4+6 轮盘自带槽位", "Synced to 4+6 wheel loadout slots")},
                    }.dump());
                }
                PushStateToUi();
            } else if (type == "preview_crosshair") {
                preview_crosshair_cfg = cfg.crosshair;
                if (msg.contains("crosshair") && msg["crosshair"].is_object()) {
                    hd2::AppConfig tmp = cfg;
                    nlohmann::json wrap = {{"crosshair", msg["crosshair"]}};
                    hd2::ConfigFromJson(wrap, tmp);
                    preview_crosshair_cfg = tmp.crosshair;
                }
                crosshair_preview_mode = true;
                crosshair_preview_end_tick = GetTickCount64() + 2600;
                crosshair.ShowCrosshair(settings_wnd.Handle(), preview_crosshair_cfg);
                UpdateTimerCadence();
            } else if (type == "sync_wiki") {
                StartWikiSyncAsync();
            } else if (type == "check_update") {
                StartUpdateCheckAsync(true, false);
            } else if (type == "start_update") {
                StartUpdateDownloadAsync();
            } else if (type == "cancel_update") {
                CancelUpdateDownload();
            } else if (type == "open_release_page") {
                std::string target_url = SafeJsonString(msg, "url");
                if (target_url.empty()) target_url = latest_release.html_url;
                if (!hd2::IsTrustedGitHubUrl(target_url)) {
                    target_url = HD2_GITHUB_RELEASES_URL;
                }
                ShellExecuteW(nullptr, L"open", hd2::Utf8ToWide(target_url).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            } else if (type == "add_custom_stratagem" && msg.contains("entry") && msg["entry"].is_object()) {
                const auto& j = msg["entry"];
                hd2::StratagemEntry e;
                e.name_zh = SafeJsonString(j, "name_zh");
                e.name_en = SafeJsonString(j, "name_en");
                if (e.name_en.empty()) e.name_en = e.name_zh;
                e.code = hd2::StringToCode(SafeJsonString(j, "code"));
                e.color = hd2::StringToColor(SafeJsonString(j, "color", "yellow"));
                e.source = SafeJsonString(j, "source", "custom");
                if (e.code.size() >= 2) {
                    db.UpsertCustom(e);
                    RefreshDbSnapshot();
                    const std::string code_str = hd2::CodeToString(e.code);
                    unknown_discovered.erase(
                        std::remove_if(unknown_discovered.begin(), unknown_discovered.end(),
                                       [&](const DiscoveredUnknown& u) { return u.code == code_str; }),
                        unknown_discovered.end());
                    std::string err;
                    if (!db.SaveToFile(db_path, err)) {
                        AddLog(std::string(Tr("保存战备库失败: ", "Failed to save database: ")) + err);
                    }
                    AddLog(std::string(Tr("已添加本地战备: ", "Added custom stratagem: ")) + e.DisplayName(cfg.language) + " [" + code_str + "]");
                    PushStateToUi();
                }
            } else if (type == "delete_custom_stratagem") {
                const std::string id = SafeJsonString(msg, "id");
                if (db.DeleteCustom(id)) {
                    RefreshDbSnapshot();
                    std::string err;
                    if (!db.SaveToFile(db_path, err)) {
                        AddLog(std::string(Tr("保存战备库失败: ", "Failed to save database: ")) + err);
                    }
                    AddLog(std::string(Tr("已删除自定义战备: ", "Deleted custom stratagem: ")) + id);
                    PushStateToUi();
                }
            } else if (type == "sync_loadout_from_hud") {
                int filled = 0;
                for (const auto& it : cached_hud_items) {
                    if (it.db_verified && it.color != hd2::StratagemColor::Yellow && filled < 4) {
                        cfg.loadout_slots[filled++] = it.stratagem_id;
                    }
                }
                if (filled > 0) {
                    hd2::SyncActiveFieldsToProfile(cfg);
                    std::string err;
                    SaveConfigChecked(err);
                    const std::string n_str = std::to_string(filled);
                    AddLog(IsEn() ? ("Synced " + n_str + " loadout stratagem(s) from the last HUD scan")
                                  : ("已从最近战局同步 " + n_str + " 个携带战备"));
                    const std::string toast = IsEn() ? ("Synced " + n_str + " loadout stratagem(s)")
                                                     : ("已同步 " + n_str + " 个自带战备");
                    settings_wnd.PostJsonToUi(nlohmann::json{{"type", "toast"}, {"message", toast}}.dump());
                    PushStateToUi();
                } else {
                    const char* toast = Tr("暂无战局识别记录，请先进战局按一次 Ctrl",
                                           "No HUD scan recorded yet. Open your stratagem list in-mission first.");
                    settings_wnd.PostJsonToUi(nlohmann::json{{"type", "sync_loadout_noop"}}.dump());
                    settings_wnd.PostJsonToUi(nlohmann::json{{"type", "toast"}, {"message", toast}}.dump());
                }
            } else if (type == "clear_loadout_calibration") {
                cfg.loadout_anchor_rect = {};
                std::string err;
                SaveConfigChecked(err);
                AddLog(Tr("已重置备战界面标定，下次按扫描热键将重新自动标定",
                          "Loadout screen calibration reset. It will recalibrate on the next scan hotkey press."));
                settings_wnd.PostJsonToUi(nlohmann::json{
                    {"type", "toast"},
                    {"message", Tr("已重置选装界面标定", "Loadout calibration reset")},
                }.dump());
                PushStateToUi();
            } else if (type == "clear_icon_cache") {
                icon_cache_gen.fetch_add(1, std::memory_order_acq_rel);
                {
                    // Drain any queued async icon writes before deleting files so deleted PNGs are never resurrected.
                    std::lock_guard<std::mutex> lk(debug_worker_mtx);
                    icon_save_queue.clear();
                }
                int removed = 0;
                {
                    // Serialize with any in-flight icon PNG write in DebugSaveWorkerLoop.
                    std::lock_guard<std::mutex> fs_lk(icon_fs_mtx);
                    removed = loadout_rec.ClearIconCache(icon_cache_dir);
                    cached_icon_count = CountIconCacheFiles();
                }
                loadout_snapshot.reset();
                overlay.ClearBitmapCache();
                ClearMissionHudCache();
                const std::string n_str = std::to_string(removed);
                AddLog(IsEn()
                           ? ("Cleared " + n_str + " cached icon(s). Icons will re-cache automatically during your next HUD scan.")
                           : ("已清理 " + n_str + " 张游戏图标缓存，下次进战局按呼出键将自动重新缓存"));
                const std::string toast = IsEn()
                                              ? ("Cleared " + n_str + " cached icon(s)")
                                              : ("已清理 " + n_str + " 张图标缓存");
                settings_wnd.PostJsonToUi(nlohmann::json{{"type", "toast"}, {"message", toast}}.dump());
                PushStatusToUi();
            } else if (type == "open_app_log") {
                std::error_code ec;
                if (std::filesystem::exists(log_path, ec) && !ec) {
                    ShellExecuteW(nullptr, L"open", log_path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                } else {
                    ShellExecuteW(nullptr, L"open", base_dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                    settings_wnd.PostJsonToUi(nlohmann::json{
                        {"type", "toast"},
                        {"message", Tr("尚未生成 app.log，已打开程序目录", "app.log not created yet; opened app folder")},
                    }.dump());
                }
            } else if (type == "clear_app_log") {
                ClearDiskLogs();
                AddLog(Tr("已清空本地运行日志文件 (app.log)", "Cleared local runtime log file (app.log)"));
                settings_wnd.PostJsonToUi(nlohmann::json{
                    {"type", "toast"},
                    {"message", Tr("已清空运行日志", "Cleared runtime log")},
                }.dump());
                PushStatusToUi();
            } else if (type == "open_debug_captures_dir") {
                std::error_code ec;
                std::filesystem::create_directories(debug_capture_dir, ec);
                ShellExecuteW(nullptr, L"open", debug_capture_dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            } else if (type == "clear_debug_captures") {
                const int removed = ClearDebugCaptures();
                const std::string n_str = std::to_string(removed);
                AddLog(IsEn()
                           ? ("Cleared " + n_str + " HUD debug capture(s)")
                           : ("已清理 " + n_str + " 份 HUD 调试抓帧留档"));
                const std::string toast = IsEn()
                                              ? ("Cleared " + n_str + " debug capture(s)")
                                              : ("已清理 " + n_str + " 份调试留档");
                settings_wnd.PostJsonToUi(nlohmann::json{{"type", "toast"}, {"message", toast}}.dump());
                PushStatusToUi();
            } else if (type == "preview_wheel") {
                preview_wheel_scale = std::clamp(SafeJsonFloat(msg, "scale", cfg.wheel_scale), 0.65f, 1.60f);
                preview_wheel_opacity = std::clamp(SafeJsonFloat(msg, "opacity", cfg.wheel_opacity), 0.35f, 1.00f);
                preview_wheel_deadzone = std::clamp(SafeJsonFloat(msg, "deadzone_px", cfg.wheel_deadzone_px), 10.0f, 120.0f);
                preview_wheel_mode = cfg.wheel_source_mode;
                if (msg.contains("wheel_source_mode") && msg["wheel_source_mode"].is_string()) {
                    const std::string ms = msg["wheel_source_mode"].get<std::string>();
                    if (ms == "loadout_4_plus_6") preview_wheel_mode = hd2::WheelSourceMode::Loadout4Plus6;
                    else if (ms == "dynamic_hud") preview_wheel_mode = hd2::WheelSourceMode::DynamicHud;
                }
                wheel_active = true;
                wheel_preview_mode = true;
                wheel_sync_state = hd2::WheelSyncState::StaticReady;
                sync_pulse_start_tick = 0;
                sync_items_changed = false;
                deferred_live_update = false;
                preview_end_tick = GetTickCount64() + 2600;
                if (preview_wheel_mode == hd2::WheelSourceMode::Loadout4Plus6 ||
                    cached_hud_items.empty() || disruptor_state.cached_hud_is_disruptor) {
                    active_items = BuildLoadout4Plus6Items();
                } else {
                    active_items = cached_hud_items;
                }
                active_items_are_disruptor = false;
                tracker.Configure(static_cast<int>(active_items.size()), preview_wheel_deadzone, cfg.wheel_max_radius_px);
                tracker.Reset();
                tracker.AddDelta(65.0f, -65.0f);
                overlay.CenterOnMonitorOf(settings_wnd.Handle(), preview_wheel_scale);
                crosshair.ClearToTransparent();
                UpdateTimerCadence();
                RenderWheel();
            } else if (type == "quit") {
                PostQuitMessage(0);
            }
        } catch (...) {
        }
    }

    void OnMainTimer() {
        const uint64_t now = GetTickCount64();

        if (status_banner_hide_tick != 0 && now >= status_banner_hide_tick) {
            status_banner_hide_tick = 0;
            status_banner.Hide();
            UpdateTimerCadence();
        }

        if (crosshair_preview_mode && now >= crosshair_preview_end_tick) {
            crosshair_preview_mode = false;
            HWND fg_now = nullptr;
            const bool game_fg = hd2::InputEngine::IsForegroundHelldivers2(&fg_now);
            SyncCrosshairOverlay(fg_now, game_fg);
            UpdateTimerCadence();
        }

        if (wheel_preview_mode) {
            if (now >= preview_end_tick) {
                CloseWheel(false, false);
            }
            return;
        }

        HWND game_fg_hwnd = nullptr;
        const bool game_fg = hd2::InputEngine::IsForegroundHelldivers2(&game_fg_hwnd);
        const bool denied_now = !game_fg && hd2::InputEngine::WasLastForegroundAccessDenied();
        const bool denied_changed = (denied_now != fg_access_denied);
        fg_access_denied = denied_now;
        if (denied_now && !fg_access_denied_logged && !is_elevated) {
            fg_access_denied_logged = true;
            AddLog(Tr("提示：无法读取前台进程信息（权限不足），若游戏以管理员运行请同样以管理员启动本工具",
                      "Tip: Access denied reading foreground process. If Helldivers 2 runs elevated, run this tool as Administrator."));
        }
        if (game_fg != last_game_fg || denied_changed) {
            last_game_fg = game_fg;
            if (game_fg) {
                game_fg_since_tick = now;
                game_bg_since_tick = 0;
            } else {
                game_bg_since_tick = now;
                game_fg_since_tick = 0;
                aim_rmb_held = false;
                aim_mmb_suppressed = false;
                gp_aim_lt_held = false;
                input.ResetTransientKeyStates();
                gamepad.ResetTransientStates();
            }
            SyncCrosshairOverlay(game_fg_hwnd, game_fg);
            UpdateGamepadPolling();
            UpdateTimerCadence();
            if (settings_wnd.IsVisible()) PushStatusToUi();
        }
        const bool vis_now = settings_wnd.IsVisible();
        if (vis_now != last_settings_visible) {
            last_settings_visible = vis_now;
            UpdateGamepadPolling();
        }

        // Keep AlwaysInGame crosshair synced if the player moves/resizes HD2 in windowed mode.
        if (!wheel_active && game_fg && game_fg_hwnd && cfg.crosshair.enabled &&
            cfg.crosshair.display_mode == hd2::CrosshairDisplayMode::AlwaysInGame &&
            crosshair.IsWindowShown()) {
            crosshair.ShowCrosshair(game_fg_hwnd, cfg.crosshair);
        }

        // Keep the layered overlay persistently WS_VISIBLE (transparent standby) while HD2 is
        // foreground so in-combat Ctrl/RMB presses perform pure alpha/pixel updates (0 ShowWindow/SetWindowPos).
        if (!wheel_active) {
            constexpr uint64_t kStandbyArmDelayMs = 800;
            constexpr uint64_t kStandbyDisarmDelayMs = 1000;
            if (game_fg && game_fg_hwnd) {
                game_bg_since_tick = 0;
                wgc_idle_released = false;
                if (!overlay.IsWindowShown() && game_fg_since_tick > 0 &&
                    (now - game_fg_since_tick) >= kStandbyArmDelayMs) {
                    overlay.ArmStandby(game_fg_hwnd, cfg.wheel_scale);
                    char arm_log[160];
                    std::snprintf(arm_log, sizeof(arm_log),
                                  "Overlay standby armed (persistent WS_VISIBLE %dx%d @ %d,%d)",
                                  overlay.WindowWidth(), overlay.WindowHeight(),
                                  overlay.WindowX(), overlay.WindowY());
                    AppendDiskLog(arm_log);
                }
                if (cfg.crosshair.enabled && !crosshair.IsWindowShown() && game_fg_since_tick > 0 &&
                    (now - game_fg_since_tick) >= kStandbyArmDelayMs) {
                    if (cfg.crosshair.display_mode == hd2::CrosshairDisplayMode::AlwaysInGame) {
                        crosshair.ShowCrosshair(game_fg_hwnd, cfg.crosshair);
                    } else {
                        crosshair.ArmStandby(game_fg_hwnd, cfg.crosshair);
                    }
                    char ch_log[160];
                    std::snprintf(ch_log, sizeof(ch_log),
                                  "Crosshair standby armed (mode=%d visible=%d @ %d,%d)",
                                  static_cast<int>(cfg.crosshair.display_mode),
                                  crosshair.IsAlphaVisible() ? 1 : 0,
                                  crosshair.WindowX(), crosshair.WindowY());
                    AppendDiskLog(ch_log);
                }
            } else {
                if (game_bg_since_tick == 0) game_bg_since_tick = now;
                if (overlay.IsWindowShown() || (crosshair.IsWindowShown() && !crosshair_preview_mode)) {
                    if ((now - game_bg_since_tick) >= kStandbyDisarmDelayMs) {
                        if (overlay.IsWindowShown()) {
                            overlay.Hide();
                            AppendDiskLog("Overlay standby disarmed (game left foreground)");
                        }
                        if (crosshair.IsWindowShown() && !crosshair_preview_mode && cfg.only_in_game) {
                            crosshair.Hide();
                        }
                    }
                }
                // Release persistent WGC HDR capture cleanly after 20s out of game so desktop/other apps aren't captured.
                constexpr uint64_t kWgcBgReleaseDelayMs = 20000ULL;
                if (!wgc_idle_released && cfg.capture_backend == hd2::CaptureBackend::WgcHdr &&
                    cfg.only_in_game && (now - game_bg_since_tick) >= kWgcBgReleaseDelayMs) {
                    wgc_idle_released = true;
                    RequestWorkerReleaseCaptureSession();
                    AppendDiskLog("WGC HDR session released after 20s out of game");
                }
            }
        }

        if (wheel_active) {
            HWND fg = nullptr;
            if (!IsGameAllowed(&fg)) {
                CloseWheel(false, false);
                return;
            }
            // Keep wheel visibility strictly aligned with InputEngine's 12s confirm swallow-gate timeout
            // so a click after timeout never passes through to fire a weapon in-game.
            if (!wheel_opened_by_gamepad && cfg.trigger_mode != hd2::TriggerMode::ReleaseOpenKey &&
                wheel_opened_tick > 0 && (now - wheel_opened_tick) >= 12000u) {
                AppendDiskLog("Wheel confirm gate reached 12s safety timeout -> auto-closing wheel");
                CloseWheel(false, false);
                return;
            }

            if (pending_hud_refresh && !hud_scan_in_flight &&
                std::chrono::steady_clock::now() >= next_hud_scan_tp) {
                DispatchHudScanAsync(fg, true);
            }

            // Only pause wheel rendering when the wheel itself was temporarily cleared because it overlaps
            // the top-left HUD ROI (narrow 4:3 / 16:10 screens); on 16:9 / 21:9 keep cursor feedback silky smooth!
            if (!wheel_hidden_for_scan) {
                ApplyDeferredLiveUpdateIfCentered(now);

                bool anim_needs_render = false;
                if (wheel_sync_state == hd2::WheelSyncState::Scanning) {
                    if ((now - last_render_tick) >= 24u) {
                        anim_needs_render = true;
                    }
                } else if (wheel_sync_state == hd2::WheelSyncState::Synced && sync_pulse_start_tick > 0) {
                    if ((now - sync_pulse_start_tick) >= kSyncPulseDurationMs) {
                        // Commit one final crisp static frame after lock-on pulse ends, then drop back to 0Hz idle.
                        sync_pulse_start_tick = 0;
                        force_render = true;
                        dirty_render = true;
                    } else if ((now - last_render_tick) >= 24u) {
                        anim_needs_render = true;
                    }
                }

                if (dirty_render || anim_needs_render) {
                    const hd2::WheelMathResult m = tracker.Evaluate();
                    const bool sector_changed = (m.sector != last_rendered_sector) ||
                                                (active_items.size() != last_rendered_item_count);
                    const float move_sq = (m.vec_x - last_rendered_vx) * (m.vec_x - last_rendered_vx) +
                                          (m.vec_y - last_rendered_vy) * (m.vec_y - last_rendered_vy);
                    const bool pointer_moved_enough = (move_sq >= 9.0f) && ((now - last_render_tick) >= 24u);
                    if (force_render || anim_needs_render || sector_changed || pointer_moved_enough) {
                        RenderWheel();
                    }
                }
            }
        }
    }

    void OnHudPollTimer() {
        if (!cfg.hud_always_visible_poll || wheel_active || hud_scan_in_flight ||
            auto_equip_busy.load(std::memory_order_acquire)) {
            return;
        }
        if (cfg.wheel_source_mode != hd2::WheelSourceMode::DynamicHud) return;
        HWND fg = nullptr;
        if (!hd2::InputEngine::IsForegroundHelldivers2(&fg)) return;
        DispatchHudScanAsync(fg, false);
    }
};

std::atomic<HWND> g_fg_notify_hwnd{nullptr};

void CALLBACK OnForegroundWinEvent(HWINEVENTHOOK, DWORD, HWND, LONG, LONG, DWORD, DWORD) {
    // Post asynchronously instead of calling OnMainTimer() synchronously to prevent re-entrancy inside modal loops.
    if (HWND h = g_fg_notify_hwnd.load(std::memory_order_acquire)) {
        PostMessageW(h, kWmFgChanged, 0, 0);
    }
}

}  // namespace

int WINAPI wWinMain(HINSTANCE hinst, HINSTANCE, PWSTR cmd_line, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    DisableBackgroundTimerThrottling();
    ComScope com_scope;

    const std::wstring cmd(cmd_line ? cmd_line : L"");
    const bool smoke_mode = (cmd.find(L"--smoke") != std::wstring::npos);
    const bool launched_after_update = (cmd.find(L"--updated") != std::wstring::npos);
    const bool launched_update_failed = (cmd.find(L"--update-failed") != std::wstring::npos);

    HANDLE single_mutex = nullptr;
    if (!smoke_mode) {
        const int max_attempts = (launched_after_update || launched_update_failed) ? 28 : 1;
        for (int attempt = 0; attempt < max_attempts; ++attempt) {
            single_mutex = CreateMutexW(nullptr, TRUE, L"Local\\HD2StratagemWheelSingleInstanceMutex");
            const DWORD mutex_err = GetLastError();
            if (single_mutex && mutex_err != ERROR_ALREADY_EXISTS) {
                break;
            }
            if (single_mutex) {
                CloseHandle(single_mutex);
                single_mutex = nullptr;
            }
            if (attempt + 1 < max_attempts) {
                Sleep(150);
                continue;
            }
            if (HWND existing = FindWindowW(L"HD2StratagemWheelSettingsHostWnd", nullptr)) {
                ShowWindow(existing, SW_RESTORE);
                SetForegroundWindow(existing);
            }
            return 0;
        }
        if (!single_mutex) {
            if (HWND existing = FindWindowW(L"HD2StratagemWheelSettingsHostWnd", nullptr)) {
                ShowWindow(existing, SW_RESTORE);
                SetForegroundWindow(existing);
            }
            return 0;
        }
    }

    Application app;
    app.is_elevated = hd2::InputEngine::IsProcessElevated();
    {
        wchar_t exe_buf[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exe_buf, MAX_PATH);
        app.exe_path = std::filesystem::path(exe_buf);
    }
    app.base_dir = ResolveBaseDir();
    app.config_path = app.base_dir / L"config.json";
    app.log_path = app.base_dir / L"app.log";
    app.db_path = app.base_dir / L"data" / L"stratagems.json";
    app.icon_cache_dir = app.base_dir / L"data" / L"icon_cache";
    app.wiki_icons_dir = app.base_dir / L"data" / L"wiki_icons";
    app.debug_capture_dir = app.base_dir / L"debug_captures";
    app.html_path = app.base_dir / L"ui" / L"index.html";
    std::string err;
    bool config_missing = false;
    if (!hd2::LoadConfigFile(app.config_path, app.cfg, err, &config_missing)) {
        if (config_missing) {
            std::string save_err;
            hd2::SaveConfigFile(app.config_path, app.cfg, save_err);
        } else {
            app.config_load_warning = app.IsEn()
                ? ("config.json could not be parsed and was backed up to config.json.corrupt.bak (" + err + ")")
                : ("原 config.json 损坏，已自动备份为 config.json.corrupt.bak 并临时使用默认配置 (" + err + ")");
            app.AddLog(app.config_load_warning);
        }
    }
    app.hd2_settings = hd2::ReadHd2UserSettings();
    if (app.hd2_settings.found) {
        app.AddLog(std::string(app.Tr("检测到游戏配置: ", "Detected HD2 config: ")) + app.hd2_settings.Summary());
        if (app.hd2_settings.IsExclusiveFullscreen()) {
            app.AddLog(app.Tr("警告：检测到游戏当前为「独占全屏」，轮盘/准星浮层无法叠加显示，请在游戏设置中改为「无边框窗口」",
                              "Warning: Helldivers 2 is set to Exclusive Fullscreen; overlays cannot display. Switch to Borderless Windowed in-game."));
        }
    }
    if (!smoke_mode) {
        wcsncpy_s(g_crash_log_path, app.log_path.c_str(), _TRUNCATE);
        app.SyncFileLoggingFlag();
        SetUnhandledExceptionFilter(&UnhandledCrashFilter);
        app.AppendDiskLog("=== HD2StratagemWheel v" HD2_APP_VERSION " starting (pid=" + std::to_string(GetCurrentProcessId()) +
                          ", elevated=" + (app.is_elevated ? "1" : "0") + ") ===");
        hd2::CleanupStaleUpdateStagingDirs();
        if (launched_after_update) {
            app.post_update_toast = app.IsEn()
                ? ("Successfully updated to v" HD2_APP_VERSION "!")
                : ("已成功更新至最新版本 v" HD2_APP_VERSION "！");
            app.AddLog(app.post_update_toast);
        } else if (launched_update_failed) {
            std::string fail_detail;
            const auto err_log = app.base_dir / L"update_error.log";
            std::error_code ec;
            if (std::filesystem::is_regular_file(err_log, ec) && !ec) {
                std::ifstream ifs(err_log, std::ios::binary);
                if (ifs) {
                    std::string line;
                    std::getline(ifs, line);
                    fail_detail = line;
                }
                std::filesystem::remove(err_log, ec);
            }
            app.post_update_toast = app.IsEn()
                ? ("Auto-update failed and was safely rolled back" + (fail_detail.empty() ? std::string() : (": " + fail_detail)))
                : ("自动更新替换失败，已安全回滚至原版本" + (fail_detail.empty() ? std::string() : ("：" + fail_detail)));
            app.AddLog(app.post_update_toast);
        }
    }
    if (!app.db.LoadFromFile(app.db_path, err)) {
        app.AddLog(app.Tr("初始战备库未找到，将在联网后自动从 Wiki 同步",
                          "Local stratagem database not found; will sync from Wiki once online"));
    } else {
        const std::string count_str = std::to_string(app.db.Entries().size());
        app.AddLog(app.IsEn() ? ("Loaded local stratagem database: " + count_str + " entries")
                              : ("已加载本地战备库: " + count_str + " 条"));
    }
    app.RefreshDbSnapshot();
    app.cached_icon_count = app.loadout_rec.LoadIconCache(app.capturer, app.icon_cache_dir);
    app.wiki_icon_count = app.loadout_rec.LoadWikiIconCache(app.capturer, app.wiki_icons_dir);
    app.loadout_snapshot.reset();
    app.debug_capture_count = app.CountDebugCaptureFiles();

    if (!app.overlay.Initialize(hinst, err)) {
        if (!smoke_mode) {
            const std::string msg = std::string(app.Tr("浮层初始化失败: ", "Overlay initialization failed: ")) + err;
            MessageBoxW(nullptr, hd2::Utf8ToWide(msg).c_str(), app.TrW(L"HD2 战备轮盘", L"HD2 Stratagem Wheel"), MB_ICONERROR);
        }
        if (single_mutex) CloseHandle(single_mutex);
        return 1;
    }

    if (!app.crosshair.Initialize(hinst, err)) {
        app.AppendDiskLog("Crosshair overlay init warning: " + err);
    }
    if (!app.status_banner.Initialize(hinst, err)) {
        app.AppendDiskLog("StatusBanner overlay init warning: " + err);
    }

    hd2::InputCallbacks icb{};
    icb.on_raw_mouse_delta = [&](int dx, int dy) {
        if (!app.wheel_active || app.wheel_preview_mode) return;
        const float sens = std::clamp(app.cfg.wheel_mouse_sensitivity, 0.20f, 2.00f);
        app.tracker.AddDelta(static_cast<float>(dx) * sens, static_cast<float>(dy) * sens);
        app.ApplyDeferredLiveUpdateIfCentered(GetTickCount64());
        app.dirty_render = true;
    };
    icb.on_open_key_edge = [&](bool down) {
        if (app.cfg.open_key_behavior == hd2::OpenKeyBehavior::Toggle) {
            if (down) {
                if (!app.wheel_active) {
                    app.OpenWheel();
                } else {
                    const bool commit = (app.cfg.trigger_mode == hd2::TriggerMode::ReleaseOpenKey);
                    app.CloseWheel(commit, true);
                }
            }
        } else {
            if (down) {
                if (!app.wheel_active) app.OpenWheel();
            } else {
                if (app.wheel_active && !app.wheel_preview_mode) {
                    const bool commit = (app.cfg.trigger_mode == hd2::TriggerMode::ReleaseOpenKey);
                    app.CloseWheel(commit, true);
                }
            }
        }
    };
    icb.on_wheel_confirm_trigger = [&]() {
        if (app.wheel_active && !app.wheel_preview_mode) {
            app.CloseWheel(true, false);
        }
    };
    icb.on_custom_hotkey = [&](int slot_idx) {
        app.FireDirectCustomSlot(slot_idx);
    };
    icb.on_loadout_scan_hotkey = [&]() {
        app.RunLoadoutScanHotkey();
    };
    icb.on_loadout_equip_hotkey = [&]() {
        app.ToggleLoadoutAutoEquip();
    };
    icb.on_crosshair_toggle_hotkey = [&]() {
        app.ToggleCrosshairByHotkey(false);
    };
    icb.on_repeat_last_hotkey = [&]() {
        app.FireRepeatLastStratagem();
    };
    icb.on_aim_mouse_event = [&](hd2::AimMouseEvent ev) {
        app.OnAimMouseEvent(ev);
    };
    icb.on_macro_done = [&](bool ok, DWORD error_code, const std::string& info) {
        if (!ok) {
            app.AddLog(std::string(app.Tr("发键异常: ", "Input error: ")) + info);
            if (error_code == ERROR_ACCESS_DENIED && !app.is_elevated) {
                app.AddLog(app.Tr("提示：检测到权限不足（UIPI 拦截），若游戏以管理员运行请同样以管理员启动本工具",
                                  "Tip: SendInput was denied (UIPI). If Helldivers 2 runs elevated, run this tool as Administrator."));
            }
            if (app.settings_wnd.IsVisible()) app.PushStateToUi();
        }
    };

    if (!app.input.Initialize(hinst, std::move(icb), err)) {
        if (!smoke_mode) {
            const std::string msg = std::string(app.Tr("输入引擎初始化失败: ", "Input engine initialization failed: ")) + err;
            MessageBoxW(nullptr, hd2::Utf8ToWide(msg).c_str(), app.TrW(L"HD2 战备轮盘", L"HD2 Stratagem Wheel"), MB_ICONERROR);
        }
        app.status_banner.Shutdown();
        app.crosshair.Shutdown();
        app.overlay.Shutdown();
        if (single_mutex) CloseHandle(single_mutex);
        return 2;
    }
    app.input.ApplyConfig(app.cfg);

    if (smoke_mode) {
        // Non-interactive smoke test: verify config, DB, wheel + crosshair overlay lifecycle, SVG rasterizer, and clean COM shutdown.
        app.active_items = app.BuildLoadout4Plus6Items();
        app.tracker.Configure(static_cast<int>(app.active_items.size()), app.cfg.wheel_deadzone_px, app.cfg.wheel_max_radius_px);
        app.tracker.AddDelta(50.0f, -50.0f);
        const bool arm_ok = app.overlay.ArmStandby(nullptr, app.cfg.wheel_scale);
        Sleep(20);
        app.wheel_active = true;
        app.wheel_preview_mode = true;
        app.RenderWheel();
        const bool render_ok = app.overlay.IsWheelPainted() && (app.overlay.LastUpdateError() == 0);
        Sleep(80);
        const bool clear_ok = app.overlay.ClearToTransparent() && !app.overlay.IsWheelPainted();
        Sleep(20);
        // Verify a second render cycle after ClearToTransparent (steady-state UpdateLayeredWindow path),
        // plus exercise all DynamicHud sync visual states (Scanning, Synced lock-on pulse, UpdatePending, Unverified).
        app.wheel_preview_mode = false;
        app.wheel_opened_tick = GetTickCount64() - 110u;
        app.wheel_sync_state = hd2::WheelSyncState::Scanning;
        app.RenderWheel();
        bool rerender_ok = app.overlay.IsWheelPainted() && (app.overlay.LastUpdateError() == 0);
        app.wheel_sync_state = hd2::WheelSyncState::Synced;
        app.sync_pulse_start_tick = GetTickCount64() - 80u;
        app.sync_items_changed = true;
        app.RenderWheel();
        rerender_ok = rerender_ok && app.overlay.IsWheelPainted() && (app.overlay.LastUpdateError() == 0);
        app.wheel_sync_state = hd2::WheelSyncState::UpdatePending;
        app.RenderWheel();
        rerender_ok = rerender_ok && app.overlay.IsWheelPainted() && (app.overlay.LastUpdateError() == 0);
        app.wheel_sync_state = hd2::WheelSyncState::Unverified;
        app.RenderWheel();
        rerender_ok = rerender_ok && app.overlay.IsWheelPainted() && (app.overlay.LastUpdateError() == 0);
        app.wheel_sync_state = hd2::WheelSyncState::StaticReady;
        Sleep(40);
        app.overlay.Hide();

        // Exercise standalone crosshair overlay lifecycle (arm -> show -> clear -> hide).
        hd2::CrosshairConfig smoke_ch{};
        smoke_ch.enabled = true;
        const bool ch_arm = app.crosshair.ArmStandby(nullptr, smoke_ch);
        const bool ch_show = app.crosshair.ShowCrosshair(nullptr, smoke_ch) && app.crosshair.IsAlphaVisible();
        const bool ch_clear = app.crosshair.ClearToTransparent() && !app.crosshair.IsAlphaVisible();
        app.crosshair.Hide();

        // Exercise pure-software Direct2D status banner lifecycle (show -> hide).
        hd2::StatusBannerState smoke_banner{};
        smoke_banner.tone = hd2::StatusBannerTone::Active;
        smoke_banner.title = L"Smoke Auto-Equip Banner";
        smoke_banner.detail = L"Checking status overlay...";
        smoke_banner.cancel_hint = L"ESC to cancel";
        smoke_banner.step_done = 2;
        smoke_banner.step_total = 4;
        const bool banner_ok = app.status_banner.Show(nullptr, smoke_banner) && app.status_banner.IsVisible();
        app.status_banner.Hide();

        // Exercise pure-software Direct2D 1.3 SVG rasterizer.
        hd2::BgraImage svg_out;
        const std::string sample_svg =
            "<svg viewBox=\"0 0 64 64\" xmlns=\"http://www.w3.org/2000/svg\">"
            "<rect width=\"64\" height=\"64\" fill=\"#081901\"/>"
            "<circle cx=\"32\" cy=\"32\" r=\"20\" fill=\"#facc15\"/></svg>";
        const bool svg_ok = hd2::WikiIconFetcher::RasterizeSvgToBgra(sample_svg, 96, svg_out) &&
                            svg_out.width == 96 && svg_out.height == 96;

        app.input.Shutdown();
        app.status_banner.Shutdown();
        app.crosshair.Shutdown();
        app.overlay.Shutdown();
        app.capturer.ReleaseCaptureSession();
        if (!arm_ok || !render_ok || !clear_ok || !rerender_ok) return 4;
        if (!ch_arm || !ch_show || !ch_clear) return 5;
        if (!svg_ok) return 6;
        if (!banner_ok) return 7;
        return app.db.Entries().empty() ? 3 : 0;
    }

    auto on_tray_or_cmd = [&](UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == hd2::TrayIcon::kWmTrayCallback) {
            hd2::TrayMenuState ms{};
            ms.is_dynamic_hud_mode = (app.cfg.wheel_source_mode == hd2::WheelSourceMode::DynamicHud);
            ms.crosshair_enabled = app.cfg.crosshair.enabled;
            for (const auto& p : app.cfg.profiles) {
                ms.profiles.push_back({p.id, p.name, p.id == app.cfg.active_profile_id});
            }
            app.tray.HandleTrayMessage(lp, ms);
        } else if (msg == WM_COMMAND) {
            app.tray.HandleCommand(LOWORD(wp));
        } else if (msg == WM_TIMER) {
            if (wp == kTimerMainTick) app.OnMainTimer();
            else if (wp == kTimerHudPoll) app.OnHudPollTimer();
        } else if (msg == kWmWikiSyncDone) {
            app.FinishWikiSyncOnMainThread();
        } else if (msg == kWmHudScanDone) {
            app.FinishHudScanOnMainThread();
        } else if (msg == kWmDebugSaveDone) {
            app.FinishDebugSaveOnMainThread();
        } else if (msg == kWmLoadoutScanDone) {
            app.FinishLoadoutScanOnMainThread();
        } else if (msg == kWmWikiIconsDone) {
            app.FinishWikiIconsFetchOnMainThread();
        } else if (msg == kWmWikiIconsProgress) {
            if (app.settings_wnd.IsVisible()) app.PushStatusToUi();
        } else if (msg == kWmFgChanged) {
            app.OnMainTimer();
        } else if (msg == kWmGamepadEvent) {
            app.gamepad.DrainEvents();
        } else if (msg == kWmAutoEquipProgress) {
            if (app.auto_equip_busy.load(std::memory_order_acquire)) {
                app.ShowAutoEquipProgressBanner();
            }
            if (app.settings_wnd.IsVisible()) app.PushStatusToUi();
        } else if (msg == kWmAutoEquipDone) {
            app.FinishLoadoutAutoEquipOnMainThread();
        } else if (msg == kWmUpdateCheckDone) {
            app.FinishUpdateCheckOnMainThread();
        } else if (msg == kWmUpdateProgress) {
            if (app.settings_wnd.IsVisible()) app.PushStatusToUi();
        } else if (msg == kWmUpdateStageDone) {
            app.FinishUpdateStageOnMainThread();
        } else if (msg == WM_DISPLAYCHANGE) {
            app.RequestWorkerReleaseCaptureSession();
        } else if (msg != 0 && msg == app.tray.TaskbarCreatedMsg()) {
            app.tray.ReaddAfterExplorerRestart();
        }
    };

    if (!app.settings_wnd.Initialize(
            hinst, nullptr, app.html_path,
            [&](const std::string& json_utf8) { app.HandleWebMessage(json_utf8); },
            on_tray_or_cmd, err, app.SettingsWindowTitle())) {
        // Disarm hooks and stop any started threads BEFORE showing modal MessageBoxW so hotkeys
        // cannot spawn worker threads during the dialog and trigger std::terminate on early exit.
        app.input.Shutdown();
        app.StopNetworkThreads();
        app.StopBackgroundWorkers();
        const std::string msg = std::string(app.Tr("设置窗口初始化失败: ", "Settings window initialization failed: ")) + err;
        MessageBoxW(nullptr, hd2::Utf8ToWide(msg).c_str(), app.TrW(L"HD2 战备轮盘", L"HD2 Stratagem Wheel"), MB_ICONERROR);
        app.status_banner.Shutdown();
        app.crosshair.Shutdown();
        app.overlay.Shutdown();
        if (single_mutex) CloseHandle(single_mutex);
        return 3;
    }

    hd2::GamepadCallbacks gcb{};
    gcb.on_open_button_edge = [&](bool down) {
        if (!app.cfg.gamepad.enabled) return;
        if (app.cfg.gamepad.open_behavior == hd2::OpenKeyBehavior::Toggle) {
            if (down) {
                if (!app.wheel_active) {
                    app.OpenWheel(true);
                } else {
                    const bool commit = (app.cfg.gamepad.confirm_button == hd2::GamepadButton::None) ||
                                        (app.cfg.gamepad.confirm_button == app.cfg.gamepad.open_button);
                    app.CloseWheel(commit, true);
                }
            }
        } else {
            if (down) {
                if (!app.wheel_active) app.OpenWheel(true);
            } else {
                if (app.wheel_active && !app.wheel_preview_mode && app.wheel_opened_by_gamepad) {
                    const bool commit = (app.cfg.gamepad.confirm_button == hd2::GamepadButton::None);
                    app.CloseWheel(commit, true);
                }
            }
        }
    };
    gcb.on_cancel_wheel = [&]() {
        if (app.wheel_active && !app.wheel_preview_mode && app.wheel_opened_by_gamepad) {
            app.CloseWheel(false, false);
        }
    };
    gcb.on_stick_vector = [&](float nx, float ny) {
        if (!app.wheel_active || app.wheel_preview_mode || !app.wheel_opened_by_gamepad) return;
        const float max_r = app.tracker.MaxRadius();
        const float mag = std::hypot(nx, ny);
        if (mag > 0.01f) {
            // Map stick magnitude past its analog deadzone directly outside the wheel's pixel deadzone!
            const float eff_r = app.cfg.wheel_deadzone_px + 6.0f +
                                mag * std::max(8.0f, max_r - app.cfg.wheel_deadzone_px - 6.0f);
            const float svx = (nx / mag) * eff_r;
            const float svy = (ny / mag) * eff_r;
            app.tracker.SetVector(svx, svy);
            app.gp_last_valid_vx = svx;
            app.gp_last_valid_vy = svy;
            app.gp_last_valid_stick_tick = GetTickCount64();
        } else {
            app.tracker.SetVector(0.0f, 0.0f);
        }
        app.ApplyDeferredLiveUpdateIfCentered(GetTickCount64());
        app.dirty_render = true;
    };
    gcb.on_confirm_button = [&]() {
        if (app.wheel_active && !app.wheel_preview_mode && app.wheel_opened_by_gamepad) {
            app.CloseWheel(true, false);
        }
    };
    gcb.on_repeat_last_button = [&]() {
        if (app.cfg.gamepad.enabled) {
            app.FireRepeatLastStratagem(true);
        }
    };
    gcb.on_lt_aim_edge = [&](bool aiming) {
        if (!app.cfg.crosshair.enabled ||
            app.cfg.crosshair.display_mode != hd2::CrosshairDisplayMode::AimOnly) {
            app.gp_aim_lt_held = false;
            return;
        }
        HWND fg = nullptr;
        const bool game_fg = hd2::InputEngine::IsForegroundHelldivers2(&fg);
        if (app.cfg.only_in_game && !game_fg) {
            app.gp_aim_lt_held = false;
            app.crosshair.ClearToTransparent();
            return;
        }
        app.gp_aim_lt_held = aiming;
        app.SyncCrosshairOverlay(fg, game_fg);
    };
    gcb.on_connection_changed = [&](bool connected, int idx) {
        if (connected) {
            app.AddLog(app.IsEn()
                           ? ("XInput controller #" + std::to_string(idx + 1) + " connected")
                           : ("已检测到 XInput 手柄 #" + std::to_string(idx + 1)));
        }
        if (app.settings_wnd.IsVisible()) app.PushStatusToUi();
    };
    app.gamepad.ApplyConfig(app.cfg.gamepad);
    app.gamepad.Initialize(app.settings_wnd.Handle(), kWmGamepadEvent, std::move(gcb));
    app.UpdateGamepadPolling();

    hd2::TrayCallbacks tcb{};
    tcb.on_open_settings = [&]() {
        app.settings_wnd.ShowAndFocus();
        app.UpdateGamepadPolling();
        app.PushStateToUi();
    };
    tcb.on_toggle_mode = [&]() {
        app.cfg.wheel_source_mode = (app.cfg.wheel_source_mode == hd2::WheelSourceMode::DynamicHud)
                                        ? hd2::WheelSourceMode::Loadout4Plus6
                                        : hd2::WheelSourceMode::DynamicHud;
        hd2::SyncActiveFieldsToProfile(app.cfg);
        std::string serr;
        app.SaveConfigChecked(serr);
        app.UpdateTimerCadence();
        const bool is_dyn = (app.cfg.wheel_source_mode == hd2::WheelSourceMode::DynamicHud);
        app.AddLog(app.IsEn()
                       ? (std::string("Tray switched mode -> ") + (is_dyn ? "Live HUD Scan" : "4 Loadout + 6 Custom"))
                       : (std::string("托盘切换模式 -> ") + (is_dyn ? "战局实时全识别" : "4自带+6自定义")));
        app.PushStateToUi();
    };
    tcb.on_toggle_crosshair = [&]() {
        app.ToggleCrosshairByHotkey(true);
    };
    tcb.on_switch_profile = [&](const std::string& pid) {
        app.SwitchProfileAndApply(pid);
    };
    tcb.on_sync_wiki = [&]() { app.StartWikiSyncAsync(); };
    tcb.on_check_update = [&]() { app.StartUpdateCheckAsync(true, true); };
    tcb.on_quit = [&]() { PostQuitMessage(0); };
    app.tray.Create(app.settings_wnd.Handle(), std::move(tcb), app.cfg.language);

    // Attach our tactical icon to the settings window title bar & taskbar too.
    if (HICON ic = app.tray.IconHandle()) {
        SendMessageW(app.settings_wnd.Handle(), WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(ic));
        SendMessageW(app.settings_wnd.Handle(), WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(ic));
    }

    app.settings_wnd.ShowAndFocus();
    app.AddLog(app.IsEn()
                   ? ("Ready (active only when helldivers2.exe is focused: " + std::string(app.cfg.only_in_game ? "ON" : "OFF") + ")")
                   : ("系统就绪 (仅 helldivers2.exe 前台生效: " + std::string(app.cfg.only_in_game ? "开" : "关") + ")"));
    if (app.cfg.auto_sync_wiki_on_start) {
        app.StartWikiSyncAsync();
    }
    if (app.cfg.auto_check_updates_on_start) {
        app.StartUpdateCheckAsync(false, false);
    }

    app.StartBackgroundWorkers();

    // Event-driven foreground detection + adaptive timer cadence (near-zero idle CPU wakeups!).
    // Do NOT pass WINEVENT_SKIPOWNPROCESS so Alt-Tabbing from HD2 into Settings triggers immediately.
    const HWND main_hwnd = app.settings_wnd.Handle();
    g_fg_notify_hwnd.store(main_hwnd, std::memory_order_release);
    HWINEVENTHOOK fg_event_hook = SetWinEventHook(
        EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND,
        nullptr, &OnForegroundWinEvent, 0, 0,
        WINEVENT_OUTOFCONTEXT);

    app.UpdateTimerCadence();

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (fg_event_hook) UnhookWinEvent(fg_event_hook);
    g_fg_notify_hwnd.store(nullptr, std::memory_order_release);
    app.CloseWheel(false, false);
    KillTimer(main_hwnd, kTimerMainTick);
    KillTimer(main_hwnd, kTimerHudPoll);
    app.status_banner.Hide();
    app.crosshair.Hide();
    // Unhook input/gamepad and remove tray icon while main_hwnd is still valid, before joining workers.
    app.input.Shutdown();
    app.gamepad.Shutdown();
    if (main_hwnd) {
        SendMessageW(main_hwnd, WM_SETICON, ICON_BIG, 0);
        SendMessageW(main_hwnd, WM_SETICON, ICON_SMALL, 0);
    }
    app.tray.Destroy();
    app.StopNetworkThreads();
    app.StopBackgroundWorkers();
    app.settings_wnd.Shutdown();
    app.status_banner.Shutdown();
    app.crosshair.Shutdown();
    app.overlay.Shutdown();
    app.capturer.ReleaseCaptureSession();
    app.capturer.ReleaseGdiCache();
    app.AppendDiskLog("=== HD2StratagemWheel clean exit ===");

    if (single_mutex) {
        ReleaseMutex(single_mutex);
        CloseHandle(single_mutex);
    }
    return 0;
}
