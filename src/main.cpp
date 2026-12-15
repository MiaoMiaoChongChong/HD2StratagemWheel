#include "capture.hpp"
#include "config.hpp"
#include "hud_recognizer.hpp"
#include "input_engine.hpp"
#include "loadout_recognizer.hpp"
#include "settings_window.hpp"
#include "stratagem_db.hpp"
#include "tray_icon.hpp"
#include "types.hpp"
#include "wheel_overlay.hpp"

#include <nlohmann/json.hpp>
#include <windows.h>
#include <mmsystem.h>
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
            const DWORD code = (ep && ep->ExceptionRecord) ? ep->ExceptionRecord->ExceptionCode : 0u;
            const void* addr = (ep && ep->ExceptionRecord) ? ep->ExceptionRecord->ExceptionAddress : nullptr;
            char line[192];
            const int n = std::snprintf(line, sizeof(line),
                                        "[%s] FATAL unhandled exception code=0x%08lX addr=%p\r\n",
                                        TimeStampFullMs().c_str(),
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
    std::mutex mtx;
    hd2::WikiSyncResult res;
    hd2::StratagemDatabase db_snapshot;
};

struct DiscoveredUnknown {
    std::string code;
    hd2::StratagemColor color = hd2::StratagemColor::Yellow;
};

struct HudScanRequest {
    uint64_t wheel_session_id = 0;
    uint64_t wheel_opened_tick = 0;
    HWND fg_wnd = nullptr;
    hd2::CaptureBackend backend = hd2::CaptureBackend::GdiSafe;
    bool from_wheel_open = false;
    bool save_debug_capture = false;
    int hud_settle_delay_ms = 160;
    std::shared_ptr<const hd2::StratagemDatabase> db;
};

struct HudScanResponse {
    uint64_t wheel_session_id = 0;
    bool from_wheel_open = false;
    bool used_dxgi = false;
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
    bool used_dxgi = false;
    hd2::CaptureBackend configured_backend = hd2::CaptureBackend::GdiSafe;
    int full_width = 0;
    int full_height = 0;
    double capture_ms = 0.0;
    double recognize_ms = 0.0;
    int hud_settle_delay_ms = 160;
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
    std::filesystem::path config_path;
    std::filesystem::path log_path;
    std::filesystem::path db_path;
    std::filesystem::path icon_cache_dir;
    std::filesystem::path debug_capture_dir;
    std::filesystem::path html_path;

    hd2::AppConfig cfg;
    hd2::StratagemDatabase db;
    std::shared_ptr<const hd2::StratagemDatabase> db_snapshot;
    hd2::FastScreenCapturer capturer;
    hd2::LoadoutRecognizer loadout_rec;
    hd2::WheelOverlay overlay;
    hd2::InputEngine input;
    hd2::SettingsWindow settings_wnd;
    hd2::TrayIcon tray;
    hd2::RadialWheelTracker tracker;

    bool wheel_active = false;
    bool wheel_preview_mode = false;
    uint64_t wheel_session_id = 0;
    uint64_t wheel_opened_tick = 0;
    uint64_t preview_end_tick = 0;
    bool pending_hud_refresh = false;
    bool hud_scan_in_flight = false;
    bool wheel_hidden_for_scan = false;
    int hud_scan_attempts = 0;
    uint64_t next_hud_scan_tick = 0;
    uint64_t last_hud_dispatch_tick = 0;
    bool dirty_render = false;
    bool force_render = false;
    int last_rendered_sector = -2;
    size_t last_rendered_item_count = 0;
    float last_rendered_vx = 0.0f;
    float last_rendered_vy = 0.0f;
    uint64_t last_render_tick = 0;

    std::vector<hd2::WheelItem> active_items;
    std::vector<hd2::WheelItem> cached_hud_items;
    uint64_t cached_hud_tick = 0;
    double last_capture_ms = 0.0;
    double last_hud_ms = 0.0;
    int cached_icon_count = 0;
    int debug_capture_count = 0;
    uint64_t last_poll_debug_save_tick = 0;
    int last_poll_debug_item_count = -1;
    bool last_game_fg = false;
    uint64_t game_fg_since_tick = 0;
    uint64_t game_bg_since_tick = 0;

    std::vector<DiscoveredUnknown> unknown_discovered;
    std::mutex logs_mtx;
    std::deque<std::string> logs;

    std::atomic<bool> wiki_sync_busy{false};
    std::shared_ptr<WikiSyncSharedState> wiki_state = std::make_shared<WikiSyncSharedState>();

    // Dedicated background HUD capture + recognition worker (keeps main UI & hook thread 0-block!)
    std::mutex hud_worker_mtx;
    std::condition_variable hud_worker_cv;
    bool hud_worker_stop = false;
    bool hud_req_pending = false;
    bool hud_release_dxgi_req = false;
    HudScanRequest pending_hud_req;
    std::deque<HudScanResponse> completed_hud_resps;
    std::thread hud_worker_thread;

    // Dedicated low-priority background debug PNG/JSON archiver
    std::mutex debug_worker_mtx;
    std::condition_variable debug_worker_cv;
    std::mutex debug_fs_mtx;
    bool debug_worker_stop = false;
    std::deque<DebugCaptureJob> debug_save_queue;
    std::deque<DebugSaveDoneEvent> debug_done_events;
    std::thread debug_worker_thread;

    void RefreshDbSnapshot() {
        db_snapshot = std::make_shared<hd2::StratagemDatabase>(db);
    }

    void StartBackgroundWorkers() {
        HWND notify_hwnd = settings_wnd.Handle();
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
        {
            std::lock_guard<std::mutex> lk(hud_worker_mtx);
            hud_worker_stop = true;
            hud_req_pending = false;
        }
        hud_worker_cv.notify_all();
        if (hud_worker_thread.joinable()) hud_worker_thread.join();

        {
            std::lock_guard<std::mutex> lk(debug_worker_mtx);
            debug_worker_stop = true;
            debug_save_queue.clear();
        }
        debug_worker_cv.notify_all();
        if (debug_worker_thread.joinable()) debug_worker_thread.join();
    }

    void RequestWorkerReleaseDxgi() {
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

    void DispatchHudScanAsync(HWND fg_wnd, bool from_wheel_open) {
        if (hud_scan_in_flight) return;

        // Enforce a calm cooldown between consecutive desktop readbacks so rapid Ctrl taps
        // never spam DWM/GDI BitBlt over a 4K HDR DX12 borderless game.
        constexpr uint64_t kMinBitBltGapMs = 260;
        const uint64_t now = GetTickCount64();
        if (last_hud_dispatch_tick > 0 && (now - last_hud_dispatch_tick) < kMinBitBltGapMs) {
            if (from_wheel_open) {
                next_hud_scan_tick = last_hud_dispatch_tick + kMinBitBltGapMs;
            }
            return;
        }

        // Only hide wheel briefly before capture on narrow aspect ratios (e.g. 4:3 / 16:10 at high scale)
        // where the centered wheel actually overlaps the top-left 26% x 66% HUD region.
        // Schedule one 16ms tick instead of calling Sleep(16) so the hook thread never stalls.
        if (wheel_active && !wheel_hidden_for_scan && overlay.OverlapsHudRoi(fg_wnd, 0.26f, 0.66f)) {
            // Clear pixels to transparent without SW_HIDE so DWM/MPO state stays steady.
            overlay.ClearToTransparent();
            wheel_hidden_for_scan = true;
            next_hud_scan_tick = now + 16;
            return;
        }

        if (!db_snapshot) RefreshDbSnapshot();
        HudScanRequest req{};
        req.wheel_session_id = from_wheel_open ? wheel_session_id : 0;
        req.wheel_opened_tick = from_wheel_open ? wheel_opened_tick : 0;
        req.fg_wnd = fg_wnd;
        req.backend = cfg.capture_backend;
        req.from_wheel_open = from_wheel_open;
        req.save_debug_capture = cfg.debug_save_hud_captures;
        req.hud_settle_delay_ms = cfg.hud_settle_delay_ms;
        req.db = db_snapshot;

        if (from_wheel_open) ++hud_scan_attempts;
        last_hud_dispatch_tick = now;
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
        ComScope com;
        hd2::FastScreenCapturer worker_cap;
        hd2::HudStratagemRecognizer worker_rec;

        while (true) {
            HudScanRequest req{};
            bool do_scan = false;
            bool do_release_dxgi = false;
            {
                std::unique_lock<std::mutex> lk(hud_worker_mtx);
                hud_worker_cv.wait(lk, [&]() {
                    return hud_worker_stop || hud_req_pending || hud_release_dxgi_req;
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
                }
            }

            if (do_release_dxgi) {
                worker_cap.ReleaseDuplication();
            }
            if (!do_scan) continue;

            if (req.backend == hd2::CaptureBackend::GdiSafe) {
                worker_cap.ReleaseDuplication();
            }

            auto cap = worker_cap.CaptureHudRoi(req.fg_wnd, 0.26f, 0.66f, req.backend);
            HudScanResponse resp{};
            resp.wheel_session_id = req.wheel_session_id;
            resp.from_wheel_open = req.from_wheel_open;
            resp.used_dxgi = cap.used_dxgi;
            resp.cap_ok = cap.ok && !cap.image.Empty();
            resp.cap_elapsed_ms = cap.elapsed_ms;
            resp.cap_error = cap.error;

            bool queue_debug = false;
            DebugCaptureJob dbg{};

            if (resp.cap_ok && req.db) {
                resp.rec = worker_rec.Recognize(cap.image, cap.full_width, cap.full_height, *req.db);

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
                        dbg.used_dxgi = cap.used_dxgi;
                        dbg.configured_backend = req.backend;
                        dbg.full_width = cap.full_width;
                        dbg.full_height = cap.full_height;
                        dbg.capture_ms = cap.elapsed_ms;
                        dbg.recognize_ms = resp.rec.elapsed_ms;
                        dbg.hud_settle_delay_ms = req.hud_settle_delay_ms;
                        dbg.wheel_held_ms = (req.from_wheel_open && req.wheel_opened_tick > 0)
                                                ? (now_tick - req.wheel_opened_tick)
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

        worker_cap.ReleaseDuplication();
        worker_cap.ReleaseGdiCache();
    }

    void DebugSaveWorkerLoop(HWND notify_hwnd) {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        ComScope com;
        hd2::FastScreenCapturer png_saver;

        while (true) {
            DebugCaptureJob job{};
            {
                std::unique_lock<std::mutex> lk(debug_worker_mtx);
                debug_worker_cv.wait(lk, [&]() {
                    return debug_worker_stop || !debug_save_queue.empty();
                });
                if (debug_worker_stop) break;
                job = std::move(debug_save_queue.front());
                debug_save_queue.pop_front();
            }

            const std::string ts = TimeStampFileCompact();
            const std::string backend_tag = job.used_dxgi ? "dxgi" : "gdi";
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
                    {"used_dxgi", job.used_dxgi},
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
        }
    }

    void FinishHudScanOnMainThread() {
        std::deque<HudScanResponse> resps;
        {
            std::lock_guard<std::mutex> lk(hud_worker_mtx);
            resps.swap(completed_hud_resps);
        }

        const uint64_t now = GetTickCount64();
        for (auto& resp : resps) {
            hud_scan_in_flight = false;
            if (wheel_hidden_for_scan) {
                wheel_hidden_for_scan = false;
                if (wheel_active) dirty_render = true;
            }

            if (!resp.cap_ok) {
                AppendDiskLog(std::string("HUD capture failed [") + (resp.used_dxgi ? "dxgi" : "gdi") + "]: " + resp.cap_error);
                if (cfg.debug_save_hud_captures && resp.from_wheel_open) {
                    AddLog(std::string(Tr("调试抓帧失败: ", "Debug HUD capture failed: ")) + resp.cap_error);
                }
                if (wheel_active && resp.from_wheel_open && resp.wheel_session_id == wheel_session_id) {
                    if (hud_scan_attempts < 2) {
                        next_hud_scan_tick = now + 220;
                    } else {
                        pending_hud_refresh = false;
                    }
                }
                continue;
            }

            last_capture_ms = resp.cap_elapsed_ms;
            last_hud_ms = resp.rec.elapsed_ms;

            if (resp.from_wheel_open) {
                char diag[192];
                std::snprintf(diag, sizeof(diag),
                              "HUD scan [%s] attempt=%d items=%zu blobs=%d cap=%.1fms rec=%.1fms p50=%d p90=%d",
                              resp.used_dxgi ? "dxgi" : "gdi",
                              hud_scan_attempts,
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
                if (wheel_active && resp.from_wheel_open && resp.wheel_session_id == wheel_session_id) {
                    // Cap retries to 1 calm confirmation scan (+220ms) instead of hammering DWM 4x/370ms.
                    if (hud_scan_attempts < 2) {
                        next_hud_scan_tick = now + 220;
                    } else {
                        pending_hud_refresh = false;
                    }
                }
                continue;
            }

            const size_t prev_cached_count = cached_hud_items.size();
            const bool prev_cache_recent = (cached_hud_tick > 0) && ((now - cached_hud_tick) < 15000);

            // If item count suddenly plunges >50% on attempt 1 within 15s (e.g. brief explosion/flash over HUD),
            // preserve the valid recent cache and schedule 1 calm confirmation rescan before overwriting wheel sectors!
            const bool suspicious_drop = resp.from_wheel_open &&
                                         (hud_scan_attempts == 1) && prev_cache_recent &&
                                         (prev_cached_count >= 4) &&
                                         (resp.rec.items.size() * 2 < prev_cached_count);
            if (suspicious_drop && wheel_active && resp.wheel_session_id == wheel_session_id) {
                AppendDiskLog("HUD suspicious drop deferred for confirmation rescan (" +
                              std::to_string(prev_cached_count) + " -> " + std::to_string(resp.rec.items.size()) + ")");
                next_hud_scan_tick = now + 200;
                continue;
            }

            for (const auto& it : resp.rec.items) {
                if (it.db_verified && !it.icon.Empty()) {
                    if (loadout_rec.CacheIcon(capturer, icon_cache_dir, it.stratagem_id, it.icon)) {
                        ++cached_icon_count;
                    }
                }
                if (it.unknown_new) {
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

            cached_hud_items = std::move(resp.rec.items);
            cached_hud_tick = now;

            if (wheel_active && resp.from_wheel_open && resp.wheel_session_id == wheel_session_id) {
                active_items = cached_hud_items;
                tracker.Configure(static_cast<int>(active_items.size()), cfg.wheel_deadzone_px, cfg.wheel_max_radius_px);
                force_render = true;
                dirty_render = true;
                pending_hud_refresh = false;
            }
        }

        if (wheel_active && dirty_render && !hud_scan_in_flight && !wheel_hidden_for_scan) {
            RenderWheel();
        }
        if (settings_wnd.IsVisible()) {
            PushStateToUi();
        }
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
            PushStateToUi();
        }
    }

    int CountIconCacheFiles() const {
        std::error_code ec;
        if (!std::filesystem::exists(icon_cache_dir, ec)) return 0;
        int n = 0;
        for (const auto& e : std::filesystem::directory_iterator(icon_cache_dir, ec)) {
            if (e.is_regular_file() && e.path().extension() == L".png") ++n;
        }
        return n;
    }

    int CountDebugCaptureFiles() const {
        std::error_code ec;
        if (!std::filesystem::exists(debug_capture_dir, ec)) return 0;
        int n = 0;
        for (const auto& e : std::filesystem::directory_iterator(debug_capture_dir, ec)) {
            if (e.is_regular_file(ec) && e.path().extension() == L".png") ++n;
        }
        return n;
    }

    int ClearDebugCaptures() {
        std::lock_guard<std::mutex> fs_lk(debug_fs_mtx);
        int removed = 0;
        std::error_code ec;
        if (!std::filesystem::exists(debug_capture_dir, ec)) return 0;
        for (const auto& e : std::filesystem::directory_iterator(debug_capture_dir, ec)) {
            if (!e.is_regular_file(ec)) continue;
            const auto ext = e.path().extension();
            if (ext == L".png" || ext == L".json") {
                std::error_code rm_ec;
                if (std::filesystem::remove(e.path(), rm_ec) && !rm_ec && ext == L".png") {
                    ++removed;
                }
            }
        }
        debug_capture_count = CountDebugCaptureFiles();
        return removed;
    }

    void PruneOldDebugCaptures(size_t max_keep) const {
        std::error_code ec;
        if (!std::filesystem::exists(debug_capture_dir, ec)) return;
        std::vector<std::filesystem::path> pngs;
        for (const auto& e : std::filesystem::directory_iterator(debug_capture_dir, ec)) {
            if (e.is_regular_file(ec) && e.path().extension() == L".png") {
                pngs.push_back(e.path());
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

    void OpenWheel() {
        HWND fg = nullptr;
        if (!IsGameAllowed(&fg)) return;

        wheel_preview_mode = false;
        wheel_active = true;
        wheel_hidden_for_scan = false;
        ++wheel_session_id;
        wheel_opened_tick = GetTickCount64();
        tracker.Reset();

        if (cfg.wheel_source_mode == hd2::WheelSourceMode::DynamicHud) {
            // Instant 0ms display if we already have a recent HUD cache (< 120s old), plus silent async live refresh after HUD animation settles!
            const bool cache_fresh = !cached_hud_items.empty() && ((wheel_opened_tick - cached_hud_tick) < 120000);
            active_items = cache_fresh ? cached_hud_items : std::vector<hd2::WheelItem>{};
            pending_hud_refresh = true;
            hud_scan_attempts = 0;
            next_hud_scan_tick = wheel_opened_tick + static_cast<uint64_t>(cfg.hud_settle_delay_ms);
        } else {
            active_items = BuildLoadout4Plus6Items();
            pending_hud_refresh = false;
            hud_scan_attempts = 0;
        }

        const bool was_shown = overlay.IsWindowShown();
        tracker.Configure(static_cast<int>(active_items.size()), cfg.wheel_deadzone_px, cfg.wheel_max_radius_px);
        overlay.CenterOnMonitorOf(fg, cfg.wheel_scale);

        // Arm confirm click/key swallow gate ONLY when TriggerMode uses mouse click or custom key.
        const bool need_click_gate = (cfg.trigger_mode != hd2::TriggerMode::ReleaseOpenKey);
        input.SetWheelConfirmGate(need_click_gate, cfg.trigger_mode, cfg.trigger_custom_vk, 12000);
        force_render = true;
        dirty_render = true;
        RenderWheel();

        char open_log[160];
        std::snprintf(open_log, sizeof(open_log),
                      "OpenWheel session=%llu items=%zu pre_shown=%d",
                      static_cast<unsigned long long>(wheel_session_id),
                      active_items.size(),
                      was_shown ? 1 : 0);
        AppendDiskLog(open_log);
    }

    void CloseWheel(bool commit, bool triggered_by_release_or_2nd_tap) {
        if (!wheel_active) return;

        const bool was_preview = wheel_preview_mode;
        const uint64_t closed_session = wheel_session_id;
        const uint64_t held_ms = (wheel_opened_tick > 0) ? (GetTickCount64() - wheel_opened_tick) : 0;
        const hd2::WheelMathResult math = tracker.Evaluate();
        const bool valid_sel = commit && !was_preview &&
                               math.sector >= 0 && math.sector < static_cast<int>(active_items.size());
        hd2::WheelItem chosen{};
        if (valid_sel) chosen = active_items[math.sector];

        wheel_active = false;
        wheel_preview_mode = false;
        wheel_hidden_for_scan = false;
        pending_hud_refresh = false;
        hud_scan_attempts = 0;
        dirty_render = false;
        force_render = false;
        input.SetWheelConfirmGate(false, hd2::TriggerMode::ReleaseOpenKey, 0, 0);

        // Keep WS_VISIBLE transparent standby while helldivers2.exe stays foreground so
        // releasing/re-pressing Ctrl never triggers SW_HIDE<->SW_SHOW DWM/MPO plane switches.
        const bool keep_standby = !was_preview && hd2::InputEngine::IsForegroundHelldivers2();
        if (keep_standby) {
            overlay.ClearToTransparent();
        } else {
            overlay.Hide();
        }

        if (!was_preview) {
            char close_log[160];
            std::snprintf(close_log, sizeof(close_log),
                          "CloseWheel session=%llu commit=%d held=%llums keep_standby=%d",
                          static_cast<unsigned long long>(closed_session),
                          valid_sel ? 1 : 0,
                          static_cast<unsigned long long>(held_ms),
                          keep_standby ? 1 : 0);
            AppendDiskLog(close_log);
        }

        if (valid_sel && !chosen.code.empty()) {
            hd2::MacroJob job{};
            job.code = chosen.code;
            job.open_key_vk = cfg.open_key_vk;
            job.dir_up_vk = cfg.dir_up_vk;
            job.dir_down_vk = cfg.dir_down_vk;
            job.dir_left_vk = cfg.dir_left_vk;
            job.dir_right_vk = cfg.dir_right_vk;
            job.key_hold_ms = cfg.key_hold_ms;
            job.key_gap_ms = cfg.key_gap_ms;
            job.post_open_delay_ms = cfg.post_open_delay_ms;
            const std::string chosen_name = chosen.LocalizedName(cfg.language);
            job.label = chosen_name;

            if (!triggered_by_release_or_2nd_tap) {
                // Player confirmed via LMB/RMB/CustomKey while game stratagem list is ALREADY open!
                job.open_action = hd2::MacroOpenAction::NoneMenuAlreadyOpen;
            } else if (cfg.open_key_behavior == hd2::OpenKeyBehavior::Toggle) {
                // 2nd tap just closed game menu -> tap open_key once to reopen, then send directions.
                job.open_action = hd2::MacroOpenAction::TapToggleOpenKey;
            } else {
                // Hold release just closed game menu -> hold open_key briefly, send directions, release.
                job.open_action = hd2::MacroOpenAction::HoldOpenKeyDuring;
            }
            input.EnqueueMacro(std::move(job));
            AddLog(std::string(Tr("轮盘呼叫: ", "Wheel call: ")) + chosen_name + " [" + hd2::CodeToString(chosen.code) + "]");
            if (settings_wnd.IsVisible()) PushStateToUi();
        }
    }

    void FireDirectCustomSlot(int slot_idx) {
        if (slot_idx < 0 || slot_idx >= 6) return;
        if (wheel_active) return;
        if (!IsGameAllowed()) return;

        const auto& cs = cfg.custom_slots[slot_idx];
        if (!cs.hotkey_enabled || cs.stratagem_id.empty()) return;
        const auto* e = db.FindById(cs.stratagem_id);
        if (!e || e->code.empty()) return;

        hd2::MacroJob job{};
        job.code = e->code;
        job.open_key_vk = cfg.open_key_vk;
        job.dir_up_vk = cfg.dir_up_vk;
        job.dir_down_vk = cfg.dir_down_vk;
        job.dir_left_vk = cfg.dir_left_vk;
        job.dir_right_vk = cfg.dir_right_vk;
        job.key_hold_ms = cfg.key_hold_ms;
        job.key_gap_ms = cfg.key_gap_ms;
        job.post_open_delay_ms = cfg.post_open_delay_ms;
        job.open_action = (cfg.open_key_behavior == hd2::OpenKeyBehavior::Toggle)
                              ? hd2::MacroOpenAction::TapToggleOpenKey
                              : hd2::MacroOpenAction::HoldOpenKeyDuring;
        const std::string strat_name = e->DisplayName(cfg.language);
        job.label = std::string(Tr("快捷槽", "Slot ")) + std::to_string(slot_idx + 1) + ":" + strat_name;
        input.EnqueueMacro(std::move(job));
        AddLog(std::string(Tr("一键快捷呼叫: ", "Hotkey call: ")) + strat_name + " [" + hd2::CodeToString(e->code) + "]");
        if (settings_wnd.IsVisible()) PushStateToUi();
    }

    void RunLoadoutScanHotkey() {
        HWND fg = nullptr;
        if (!IsGameAllowed(&fg)) return;
        const auto cap = capturer.CaptureFullFrame(fg, cfg.capture_backend);
        if (!cap.ok || cap.image.Empty()) {
            AddLog(std::string(Tr("备战界面截屏失败: ", "Loadout capture failed: ")) + cap.error);
            PushStateToUi();
            return;
        }
        const auto res = loadout_rec.RecognizeLoadout(cap.image, cfg.loadout_anchor_rect, db, cfg.language);
        if (res.calibrated_now && res.anchor_rect.Valid()) {
            cfg.loadout_anchor_rect = res.anchor_rect;
        }
        if (res.ok) {
            for (int i = 0; i < 4; ++i) {
                if (!res.matched_ids[i].empty()) cfg.loadout_slots[i] = res.matched_ids[i];
            }
            std::string err;
            hd2::SaveConfigFile(config_path, cfg, err);
        }
        AddLog(res.message);
        PushStateToUi();
    }

    void RenderWheel() {
        if (!wheel_active) return;
        hd2::WheelRenderState st{};
        st.visible = true;
        st.items = active_items;
        st.math = tracker.Evaluate();
        st.max_radius_px = cfg.wheel_max_radius_px;
        st.scale = cfg.wheel_scale;
        st.opacity = cfg.wheel_opacity;
        st.language = cfg.language;
        st.mode_badge = (cfg.wheel_source_mode == hd2::WheelSourceMode::DynamicHud)
                            ? TrW(L"战局实时识别 · 双向校验", L"Live HUD Scan · Verified")
                            : TrW(L"备战 4自带 + 6自定义", L"Loadout 4 + 6 Custom");
        if (wheel_preview_mode) {
            st.hint_text = TrW(L"预览模式（2.5秒后自动隐藏）", L"Preview mode (auto-hides in 2.5s)");
        } else {
            switch (cfg.trigger_mode) {
                case hd2::TriggerMode::ReleaseOpenKey: st.hint_text = TrW(L"滑动选区 · 松手呼叫", L"Move to select · Release to call"); break;
                case hd2::TriggerMode::MouseLeft:      st.hint_text = TrW(L"滑动选区 · 点左键呼叫", L"Move to select · Left click to call"); break;
                case hd2::TriggerMode::MouseRight:     st.hint_text = TrW(L"滑动选区 · 点右键呼叫", L"Move to select · Right click to call"); break;
                case hd2::TriggerMode::MouseMiddle:    st.hint_text = TrW(L"滑动选区 · 点中键呼叫", L"Move to select · Middle click to call"); break;
                case hd2::TriggerMode::MouseX1:        st.hint_text = TrW(L"滑动选区 · 点侧键X1呼叫", L"Move to select · Click Mouse X1"); break;
                case hd2::TriggerMode::MouseX2:        st.hint_text = TrW(L"滑动选区 · 点侧键X2呼叫", L"Move to select · Click Mouse X2"); break;
                case hd2::TriggerMode::CustomKey:      st.hint_text = TrW(L"滑动选区 · 按确认键呼叫", L"Move to select · Press confirm key"); break;
            }
        }
        if (!overlay.Render(st)) {
            AppendDiskLog("WheelOverlay::Render UpdateLayeredWindow failed gle=" +
                          std::to_string(overlay.LastUpdateError()));
        }
        last_rendered_sector = st.math.sector;
        last_rendered_item_count = st.items.size();
        last_rendered_vx = st.math.vec_x;
        last_rendered_vy = st.math.vec_y;
        last_render_tick = GetTickCount64();
        dirty_render = false;
        force_render = false;
    }

    void StartWikiSyncAsync() {
        if (wiki_sync_busy.exchange(true)) return;
        AddLog(Tr("开始直连 helldivers.wiki.gg 同步战备库...",
                  "Syncing stratagem database from helldivers.wiki.gg..."));
        PushStateToUi();

        hd2::StratagemDatabase copy_db = db;
        HWND notify_hwnd = settings_wnd.Handle();
        auto shared = wiki_state;
        std::thread([shared = std::move(shared), copy_db = std::move(copy_db), notify_hwnd]() mutable {
            const auto res = copy_db.SyncFromHelldiversWiki();
            if (!shared->alive.load(std::memory_order_acquire)) return;
            {
                std::lock_guard<std::mutex> lk(shared->mtx);
                shared->res = res;
                shared->db_snapshot = std::move(copy_db);
            }
            if (notify_hwnd && shared->alive.load(std::memory_order_acquire)) {
                PostMessageW(notify_hwnd, kWmWikiSyncDone, 0, 0);
            }
        }).detach();
    }

    void FinishWikiSyncOnMainThread() {
        hd2::WikiSyncResult res;
        {
            std::lock_guard<std::mutex> lk(wiki_state->mtx);
            res = wiki_state->res;
            if (res.ok) {
                db = std::move(wiki_state->db_snapshot);
                RefreshDbSnapshot();
            }
        }
        wiki_sync_busy.store(false);

        if (res.ok) {
            std::string save_err;
            db.SaveToFile(db_path, save_err);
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
                {"min_score", it.min_arrow_score},
            });
        }

        nlohmann::json unk_arr = nlohmann::json::array();
        for (const auto& u : unknown_discovered) {
            unk_arr.push_back({
                {"code", u.code},
                {"color", hd2::ColorToString(u.color)},
            });
        }

        nlohmann::json log_arr = nlohmann::json::array();
        {
            std::lock_guard<std::mutex> lk(logs_mtx);
            for (const auto& l : logs) log_arr.push_back(l);
        }

        nlohmann::json root = {
            {"type", "state"},
            {"config", hd2::ConfigToJson(cfg)},
            {"stratagems", std::move(strat_arr)},
            {"last_hud_items", std::move(hud_arr)},
            {"unknown_discovered", std::move(unk_arr)},
            {"logs", std::move(log_arr)},
            {"status", {
                {"game_foreground", last_game_fg},
                {"synced_at_utc", db.SyncedAtUtc()},
                {"cached_icon_count", cached_icon_count},
                {"debug_capture_count", debug_capture_count},
                {"log_file_bytes", GetDiskLogBytes()},
                {"last_capture_ms", last_capture_ms},
                {"last_hud_ms", last_hud_ms},
            }},
        };
        settings_wnd.PostJsonToUi(root.dump());
    }

    void HandleWebMessage(const std::string& raw_json) {
        try {
            const auto msg = nlohmann::json::parse(raw_json);
            const std::string type = msg.value("type", "");
            if (type == "init") {
                PushStateToUi();
            } else if (type == "set_language" && msg.contains("language") && msg["language"].is_string()) {
                const hd2::UiLanguage next_lang = hd2::StringToLanguage(msg["language"].get<std::string>());
                if (next_lang != cfg.language) {
                    cfg.language = next_lang;
                    std::string err;
                    hd2::SaveConfigFile(config_path, cfg, err);
                    ApplyLanguageToNativeUi();
                    AddLog(Tr("界面语言已切换为简体中文", "Language switched to English"));
                }
                PushStateToUi();
            } else if (type == "save_config" && msg.contains("config")) {
                const bool was_file_log = cfg.enable_file_logging;
                hd2::ConfigFromJson(msg["config"], cfg);
                SyncFileLoggingFlag();
                if (!was_file_log && cfg.enable_file_logging) {
                    AppendDiskLog("=== File logging enabled (pid=" + std::to_string(GetCurrentProcessId()) + ") ===");
                }
                if (cfg.capture_backend == hd2::CaptureBackend::GdiSafe) {
                    capturer.ReleaseDuplication();
                    RequestWorkerReleaseDxgi();
                }
                std::string err;
                hd2::SaveConfigFile(config_path, cfg, err);
                input.ApplyConfig(cfg);
                ApplyLanguageToNativeUi();
                AddLog(Tr("设置已保存", "Settings saved"));
                PushStateToUi();
            } else if (type == "sync_wiki") {
                StartWikiSyncAsync();
            } else if (type == "add_custom_stratagem" && msg.contains("entry")) {
                const auto& j = msg["entry"];
                hd2::StratagemEntry e;
                e.name_zh = j.value("name_zh", "");
                e.name_en = j.value("name_en", "");
                if (e.name_en.empty()) e.name_en = e.name_zh;
                e.code = hd2::StringToCode(j.value("code", ""));
                e.color = hd2::StringToColor(j.value("color", "yellow"));
                e.source = j.value("source", "custom");
                if (e.code.size() >= 2) {
                    db.UpsertCustom(e);
                    RefreshDbSnapshot();
                    const std::string code_str = hd2::CodeToString(e.code);
                    unknown_discovered.erase(
                        std::remove_if(unknown_discovered.begin(), unknown_discovered.end(),
                                       [&](const DiscoveredUnknown& u) { return u.code == code_str; }),
                        unknown_discovered.end());
                    std::string err;
                    db.SaveToFile(db_path, err);
                    AddLog(std::string(Tr("已添加本地战备: ", "Added custom stratagem: ")) + e.DisplayName(cfg.language) + " [" + code_str + "]");
                    PushStateToUi();
                }
            } else if (type == "delete_custom_stratagem") {
                const std::string id = msg.value("id", "");
                if (db.DeleteCustom(id)) {
                    RefreshDbSnapshot();
                    std::string err;
                    db.SaveToFile(db_path, err);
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
                    std::string err;
                    hd2::SaveConfigFile(config_path, cfg, err);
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
                    settings_wnd.PostJsonToUi(nlohmann::json{{"type", "toast"}, {"message", toast}}.dump());
                }
            } else if (type == "clear_loadout_calibration") {
                cfg.loadout_anchor_rect = {};
                std::string err;
                hd2::SaveConfigFile(config_path, cfg, err);
                AddLog(Tr("已重置备战界面标定，下次按扫描热键将重新自动标定",
                          "Loadout screen calibration reset. It will recalibrate on the next scan hotkey press."));
                settings_wnd.PostJsonToUi(nlohmann::json{
                    {"type", "toast"},
                    {"message", Tr("已重置选装界面标定", "Loadout calibration reset")},
                }.dump());
                PushStateToUi();
            } else if (type == "clear_icon_cache") {
                const int removed = loadout_rec.ClearIconCache(icon_cache_dir);
                cached_icon_count = CountIconCacheFiles();
                cached_hud_items.clear();
                cached_hud_tick = 0;
                const std::string n_str = std::to_string(removed);
                AddLog(IsEn()
                           ? ("Cleared " + n_str + " cached icon(s). Icons will re-cache automatically during your next HUD scan.")
                           : ("已清理 " + n_str + " 张游戏图标缓存，下次进战局按呼出键将自动重新缓存"));
                const std::string toast = IsEn()
                                              ? ("Cleared " + n_str + " cached icon(s)")
                                              : ("已清理 " + n_str + " 张图标缓存");
                settings_wnd.PostJsonToUi(nlohmann::json{{"type", "toast"}, {"message", toast}}.dump());
                PushStateToUi();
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
                PushStateToUi();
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
                PushStateToUi();
            } else if (type == "preview_wheel") {
                wheel_active = true;
                wheel_preview_mode = true;
                preview_end_tick = GetTickCount64() + 2600;
                active_items = !cached_hud_items.empty() ? cached_hud_items : BuildLoadout4Plus6Items();
                tracker.Configure(static_cast<int>(active_items.size()), cfg.wheel_deadzone_px, cfg.wheel_max_radius_px);
                tracker.Reset();
                tracker.AddDelta(65.0f, -65.0f);
                overlay.CenterOnMonitorOf(settings_wnd.Handle(), cfg.wheel_scale);
                RenderWheel();
            } else if (type == "quit") {
                PostQuitMessage(0);
            }
        } catch (...) {
        }
    }

    void OnMainTimer() {
        const uint64_t now = GetTickCount64();

        if (wheel_preview_mode) {
            if (now >= preview_end_tick) {
                CloseWheel(false, false);
            }
            return;
        }

        HWND game_fg_hwnd = nullptr;
        const bool game_fg = hd2::InputEngine::IsForegroundHelldivers2(&game_fg_hwnd);
        if (game_fg != last_game_fg) {
            last_game_fg = game_fg;
            if (game_fg) {
                game_fg_since_tick = now;
                game_bg_since_tick = 0;
            } else {
                game_bg_since_tick = now;
                game_fg_since_tick = 0;
            }
            if (settings_wnd.IsVisible()) PushStateToUi();
        }

        // Keep the layered overlay persistently WS_VISIBLE (transparent standby) while HD2 is
        // foreground so in-combat Ctrl presses perform pure pixel updates (0 ShowWindow/SetWindowPos).
        if (!wheel_active) {
            constexpr uint64_t kStandbyArmDelayMs = 800;
            constexpr uint64_t kStandbyDisarmDelayMs = 1000;
            if (game_fg && game_fg_hwnd) {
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
            } else if (overlay.IsWindowShown()) {
                if (game_bg_since_tick == 0) game_bg_since_tick = now;
                if ((now - game_bg_since_tick) >= kStandbyDisarmDelayMs) {
                    overlay.Hide();
                    AppendDiskLog("Overlay standby disarmed (game left foreground)");
                }
            }
        }

        if (wheel_active) {
            HWND fg = nullptr;
            if (!IsGameAllowed(&fg)) {
                CloseWheel(false, false);
                return;
            }

            if (pending_hud_refresh && !hud_scan_in_flight && now >= next_hud_scan_tick) {
                DispatchHudScanAsync(fg, true);
            }

            // Never push UpdateLayeredWindow concurrently with a BitBlt desktop readback,
            // and throttle pointer-only redraws to <= ~40Hz unless sector/items actually changed.
            if (dirty_render && !wheel_hidden_for_scan && !hud_scan_in_flight) {
                const hd2::WheelMathResult m = tracker.Evaluate();
                const bool sector_changed = (m.sector != last_rendered_sector) ||
                                            (active_items.size() != last_rendered_item_count);
                const float move_sq = (m.vec_x - last_rendered_vx) * (m.vec_x - last_rendered_vx) +
                                      (m.vec_y - last_rendered_vy) * (m.vec_y - last_rendered_vy);
                const bool pointer_moved_enough = (move_sq >= 9.0f) && ((now - last_render_tick) >= 24);
                if (force_render || sector_changed || pointer_moved_enough) {
                    RenderWheel();
                }
            }
        }
    }

    void OnHudPollTimer() {
        if (!cfg.hud_always_visible_poll || wheel_active || hud_scan_in_flight) return;
        if (cfg.wheel_source_mode != hd2::WheelSourceMode::DynamicHud) return;
        HWND fg = nullptr;
        if (!hd2::InputEngine::IsForegroundHelldivers2(&fg)) return;
        DispatchHudScanAsync(fg, false);
    }
};

}  // namespace

int WINAPI wWinMain(HINSTANCE hinst, HINSTANCE, PWSTR cmd_line, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    DisableBackgroundTimerThrottling();
    ComScope com_scope;

    const std::wstring cmd(cmd_line ? cmd_line : L"");
    const bool smoke_mode = (cmd.find(L"--smoke") != std::wstring::npos);

    HANDLE single_mutex = nullptr;
    if (!smoke_mode) {
        single_mutex = CreateMutexW(nullptr, TRUE, L"Local\\HD2StratagemWheelSingleInstanceMutex");
        if (single_mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
            if (HWND existing = FindWindowW(L"HD2StratagemWheelSettingsHostWnd", nullptr)) {
                ShowWindow(existing, SW_RESTORE);
                SetForegroundWindow(existing);
            }
            CloseHandle(single_mutex);
            return 0;
        }
    }

    Application app;
    app.base_dir = ResolveBaseDir();
    app.config_path = app.base_dir / L"config.json";
    app.log_path = app.base_dir / L"app.log";
    app.db_path = app.base_dir / L"data" / L"stratagems.json";
    app.icon_cache_dir = app.base_dir / L"data" / L"icon_cache";
    app.debug_capture_dir = app.base_dir / L"debug_captures";
    app.html_path = app.base_dir / L"ui" / L"index.html";
    std::string err;
    if (!hd2::LoadConfigFile(app.config_path, app.cfg, err)) {
        hd2::SaveConfigFile(app.config_path, app.cfg, err);
    }
    if (!smoke_mode) {
        wcsncpy_s(g_crash_log_path, app.log_path.c_str(), _TRUNCATE);
        app.SyncFileLoggingFlag();
        SetUnhandledExceptionFilter(&UnhandledCrashFilter);
        app.AppendDiskLog("=== HD2StratagemWheel starting (pid=" + std::to_string(GetCurrentProcessId()) + ") ===");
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
    app.debug_capture_count = app.CountDebugCaptureFiles();

    if (!app.overlay.Initialize(hinst, err)) {
        if (!smoke_mode) {
            const std::string msg = std::string(app.Tr("浮层初始化失败: ", "Overlay initialization failed: ")) + err;
            MessageBoxW(nullptr, hd2::Utf8ToWide(msg).c_str(), app.TrW(L"HD2 战备轮盘", L"HD2 Stratagem Wheel"), MB_ICONERROR);
        }
        if (single_mutex) CloseHandle(single_mutex);
        return 1;
    }

    hd2::InputCallbacks icb{};
    icb.on_raw_mouse_delta = [&](int dx, int dy) {
        if (!app.wheel_active || app.wheel_preview_mode) return;
        app.tracker.AddDelta(static_cast<float>(dx), static_cast<float>(dy));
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
    icb.on_macro_done = [&](bool ok, const std::string& info) {
        if (!ok) {
            app.AddLog(std::string(app.Tr("发键异常: ", "Input error: ")) + info);
        }
    };

    if (!app.input.Initialize(hinst, std::move(icb), err)) {
        if (!smoke_mode) {
            const std::string msg = std::string(app.Tr("输入引擎初始化失败: ", "Input engine initialization failed: ")) + err;
            MessageBoxW(nullptr, hd2::Utf8ToWide(msg).c_str(), app.TrW(L"HD2 战备轮盘", L"HD2 Stratagem Wheel"), MB_ICONERROR);
        }
        app.overlay.Shutdown();
        if (single_mutex) CloseHandle(single_mutex);
        return 2;
    }
    app.input.ApplyConfig(app.cfg);

    if (smoke_mode) {
        // Non-interactive smoke test: verify config, DB, overlay standby/render/clear lifecycle, and clean COM shutdown.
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
        // Verify a second render cycle after ClearToTransparent (steady-state UpdateLayeredWindow path).
        app.RenderWheel();
        const bool rerender_ok = app.overlay.IsWheelPainted() && (app.overlay.LastUpdateError() == 0);
        Sleep(40);
        app.overlay.Hide();
        app.input.Shutdown();
        app.overlay.Shutdown();
        app.capturer.ReleaseDuplication();
        if (!arm_ok || !render_ok || !clear_ok || !rerender_ok) return 4;
        return app.db.Entries().empty() ? 3 : 0;
    }

    auto on_tray_or_cmd = [&](UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == hd2::TrayIcon::kWmTrayCallback) {
            app.tray.HandleTrayMessage(lp, app.cfg.wheel_source_mode == hd2::WheelSourceMode::DynamicHud);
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
        }
    };

    if (!app.settings_wnd.Initialize(
            hinst, nullptr, app.html_path,
            [&](const std::string& json_utf8) { app.HandleWebMessage(json_utf8); },
            on_tray_or_cmd, err, app.SettingsWindowTitle())) {
        const std::string msg = std::string(app.Tr("设置窗口初始化失败: ", "Settings window initialization failed: ")) + err;
        MessageBoxW(nullptr, hd2::Utf8ToWide(msg).c_str(), app.TrW(L"HD2 战备轮盘", L"HD2 Stratagem Wheel"), MB_ICONERROR);
        app.input.Shutdown();
        app.overlay.Shutdown();
        if (single_mutex) CloseHandle(single_mutex);
        return 3;
    }

    hd2::TrayCallbacks tcb{};
    tcb.on_open_settings = [&]() {
        app.settings_wnd.ShowAndFocus();
        app.PushStateToUi();
    };
    tcb.on_toggle_mode = [&]() {
        app.cfg.wheel_source_mode = (app.cfg.wheel_source_mode == hd2::WheelSourceMode::DynamicHud)
                                        ? hd2::WheelSourceMode::Loadout4Plus6
                                        : hd2::WheelSourceMode::DynamicHud;
        std::string serr;
        hd2::SaveConfigFile(app.config_path, app.cfg, serr);
        const bool is_dyn = (app.cfg.wheel_source_mode == hd2::WheelSourceMode::DynamicHud);
        app.AddLog(app.IsEn()
                       ? (std::string("Tray switched mode -> ") + (is_dyn ? "Live HUD Scan" : "4 Loadout + 6 Custom"))
                       : (std::string("托盘切换模式 -> ") + (is_dyn ? "战局实时全识别" : "4自带+6自定义")));
        app.PushStateToUi();
    };
    tcb.on_sync_wiki = [&]() { app.StartWikiSyncAsync(); };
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

    app.StartBackgroundWorkers();

    // Bind timers to settings HWND so timer IDs match, KillTimer succeeds,
    // and unrelated WM_TIMER messages (e.g. WebView2/COM) remain dispatched normally.
    const HWND main_hwnd = app.settings_wnd.Handle();
    SetTimer(main_hwnd, kTimerMainTick, 16, nullptr);
    SetTimer(main_hwnd, kTimerHudPoll, 550, nullptr);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    KillTimer(main_hwnd, kTimerMainTick);
    KillTimer(main_hwnd, kTimerHudPoll);
    app.wiki_state->alive.store(false, std::memory_order_release);
    app.CloseWheel(false, false);
    app.StopBackgroundWorkers();
    app.settings_wnd.Shutdown();
    app.tray.Destroy();
    app.input.Shutdown();
    app.overlay.Shutdown();
    app.capturer.ReleaseDuplication();
    app.capturer.ReleaseGdiCache();
    app.AppendDiskLog("=== HD2StratagemWheel clean exit ===");

    if (single_mutex) {
        ReleaseMutex(single_mutex);
        CloseHandle(single_mutex);
    }
    return 0;
}
