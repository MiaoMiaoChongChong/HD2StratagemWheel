#include "capture.hpp"
#include "config.hpp"
#include "debug_log.hpp"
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

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr UINT kWmWikiSyncDone = WM_APP + 60;
constexpr UINT kWmHudScanDone = WM_APP + 61;
constexpr UINT kWmLoadoutScanDone = WM_APP + 62;
constexpr UINT kWmMacroEvent = WM_APP + 63;

constexpr UINT_PTR kTimerMainTick = 1;
constexpr UINT_PTR kTimerHudPoll = 2;

struct ComScope {
    HRESULT hr = E_FAIL;
    explicit ComScope(DWORD coinit = COINIT_APARTMENTTHREADED) {
        hr = CoInitializeEx(nullptr, coinit);
    }
    ~ComScope() {
        if (SUCCEEDED(hr)) CoUninitialize();
    }
    ComScope(const ComScope&) = delete;
    ComScope& operator=(const ComScope&) = delete;
};

std::filesystem::path ResolveBaseDir() {
    wchar_t buf[MAX_PATH * 2]{};
    const DWORD len = GetModuleFileNameW(nullptr, buf, _countof(buf));
    std::filesystem::path exe_dir =
        (len > 0) ? std::filesystem::path(std::wstring_view(buf, len)).parent_path()
                  : std::filesystem::current_path();
    std::error_code ec;
    // Support running directly from build/ during development as well as packaged root folder.
    if (std::filesystem::exists(exe_dir / L"ui" / L"index.html", ec)) return exe_dir;
    if (std::filesystem::exists(exe_dir.parent_path() / L"ui" / L"index.html", ec)) return exe_dir.parent_path();
    return exe_dir;
}

std::string TimeStampHms() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%02u:%02u:%02u", st.wHour, st.wMinute, st.wSecond);
    return std::string(buf);
}

struct DiscoveredUnknown {
    std::string code;
    hd2::StratagemColor color = hd2::StratagemColor::Yellow;
};

// Shared heap-owned state for Wiki HTTPS sync: detached thread NEVER holds raw pointer to Application.
struct WikiSyncShared {
    std::mutex mtx;
    std::atomic<bool> cancelled{false};
    HWND notify_hwnd = nullptr;
    bool fetch_ok = false;
    std::string raw_json;
    std::string error;
};

struct HudScanOutput {
    bool ok = false;
    bool from_wheel_open = false;
    double capture_ms = 0.0;
    double hud_ms = 0.0;
    uint64_t completed_tick = 0;
    int cached_icon_count = 0;
    std::vector<hd2::WheelItem> items;
    std::vector<DiscoveredUnknown> unknowns;
};

struct LoadoutScanOutput {
    bool capture_ok = false;
    std::string capture_error;
    hd2::LoadoutScanResult result;
};

// Dedicated capture & OCR worker thread so DXGI, WIC disk I/O, and 4K loadout scanning
// NEVER block the UI message pump or low-level input hooks, and all COM/D3D11/WIC objects
// stay strictly thread-affine.
class ScanWorker {
public:
    ScanWorker(hd2::HudStratagemRecognizer& hud_rec, hd2::LoadoutRecognizer& loadout_rec)
        : hud_rec_(hud_rec), loadout_rec_(loadout_rec) {}

    ~ScanWorker() { Stop(); }

    ScanWorker(const ScanWorker&) = delete;
    ScanWorker& operator=(const ScanWorker&) = delete;

    void Start(HWND notify_hwnd, const std::filesystem::path& icon_cache_dir) {
        Stop();
        {
            std::lock_guard<std::mutex> lk(mtx_);
            stop_ = false;
            notify_hwnd_ = notify_hwnd;
            icon_cache_dir_ = icon_cache_dir;
            pending_init_cache_ = true;
            pending_hud_ = false;
            pending_loadout_ = false;
            has_hud_output_ = false;
            has_loadout_output_ = false;
        }
        worker_ = std::thread(&ScanWorker::ThreadMain, this);
    }

    void Stop() {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            stop_ = true;
            notify_hwnd_ = nullptr;
        }
        cv_.notify_all();
        if (worker_.joinable()) {
            worker_.join();
        }
    }

    void RequestHudScan(HWND target_wnd, const hd2::StratagemDatabase& db_snapshot, bool from_wheel_open) {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (stop_) return;
            const bool was_pending = pending_hud_;
            pending_hud_ = true;
            hud_req_hwnd_ = target_wnd;
            hud_req_db_ = db_snapshot;
            hud_req_from_wheel_ = was_pending ? (hud_req_from_wheel_ || from_wheel_open) : from_wheel_open;
        }
        cv_.notify_one();
    }

    void RequestLoadoutScan(HWND target_wnd,
                            const hd2::RectI& saved_anchor,
                            const hd2::StratagemDatabase& db_snapshot) {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (stop_) return;
            pending_loadout_ = true;
            loadout_req_hwnd_ = target_wnd;
            loadout_req_anchor_ = saved_anchor;
            loadout_req_db_ = db_snapshot;
        }
        cv_.notify_one();
    }

    bool TakeHudOutput(HudScanOutput& out) {
        std::lock_guard<std::mutex> lk(mtx_);
        if (!has_hud_output_) return false;
        out = std::move(hud_output_);
        has_hud_output_ = false;
        return true;
    }

    bool TakeLoadoutOutput(LoadoutScanOutput& out) {
        std::lock_guard<std::mutex> lk(mtx_);
        if (!has_loadout_output_) return false;
        out = std::move(loadout_output_);
        has_loadout_output_ = false;
        return true;
    }

private:
    void ThreadMain() {
        ComScope com(COINIT_MULTITHREADED);
        hd2::FastScreenCapturer capturer;
        HD2_DLOG("SCAN", "ScanWorker thread started");

        for (;;) {
            bool do_init_cache = false;
            bool do_hud = false;
            bool do_loadout = false;

            std::filesystem::path cache_dir;
            HWND hud_hwnd = nullptr;
            hd2::StratagemDatabase hud_db;
            bool from_wheel = false;

            HWND loadout_hwnd = nullptr;
            hd2::RectI loadout_anchor{};
            hd2::StratagemDatabase loadout_db;

            {
                std::unique_lock<std::mutex> lk(mtx_);
                cv_.wait(lk, [&]() {
                    return stop_ || pending_init_cache_ || pending_hud_ || pending_loadout_;
                });
                if (stop_) break;

                cache_dir = icon_cache_dir_;
                if (pending_init_cache_) {
                    do_init_cache = true;
                    pending_init_cache_ = false;
                } else if (pending_hud_) {
                    do_hud = true;
                    pending_hud_ = false;
                    hud_hwnd = hud_req_hwnd_;
                    hud_db = std::move(hud_req_db_);
                    from_wheel = hud_req_from_wheel_;
                    hud_req_from_wheel_ = false;
                } else if (pending_loadout_) {
                    do_loadout = true;
                    pending_loadout_ = false;
                    loadout_hwnd = loadout_req_hwnd_;
                    loadout_anchor = loadout_req_anchor_;
                    loadout_db = std::move(loadout_req_db_);
                }
            }

            if (do_init_cache) {
                const int loaded = loadout_rec_.LoadIconCache(capturer, cache_dir);
                HD2_DLOG("SCAN", "Loaded cached icons: " + std::to_string(loaded));
                std::lock_guard<std::mutex> lk(mtx_);
                if (!stop_ && notify_hwnd_) {
                    HudScanOutput out{};
                    out.ok = false;
                    out.cached_icon_count = loaded;
                    if (!has_hud_output_) {
                        hud_output_ = std::move(out);
                        has_hud_output_ = true;
                    }
                    PostMessageW(notify_hwnd_, kWmHudScanDone, 0, 0);
                }
                continue;
            }

            if (do_hud) {
                const auto cap = capturer.CaptureHudRoi(hud_hwnd, 0.26f, 0.66f);
                HudScanOutput out{};
                out.from_wheel_open = from_wheel;
                out.capture_ms = cap.elapsed_ms;
                if (cap.ok && !cap.image.Empty()) {
                    const auto rec = hud_rec_.Recognize(cap.image, cap.full_width, cap.full_height, hud_db);
                    out.hud_ms = rec.elapsed_ms;
                    if (rec.ok && !rec.items.empty()) {
                        for (const auto& it : rec.items) {
                            if (it.db_verified && !it.icon.Empty()) {
                                loadout_rec_.CacheIcon(capturer, cache_dir, it.stratagem_id, it.icon);
                            }
                            if (it.unknown_new) {
                                out.unknowns.push_back({hd2::CodeToString(it.code), it.color});
                            }
                        }
                        out.items = rec.items;
                        out.ok = true;
                        out.completed_tick = GetTickCount64();
                    }
                    HD2_DLOG("SCAN", "HUD scan " + std::string(cap.used_dxgi ? "DXGI" : "GDI") +
                                         " cap=" + std::to_string(static_cast<int>(cap.elapsed_ms)) + "ms" +
                                         " rec=" + std::to_string(static_cast<int>(rec.elapsed_ms)) + "ms" +
                                         " blobs=" + std::to_string(rec.detected_arrow_blobs) +
                                         " items=" + std::to_string(out.items.size()));
                } else {
                    HD2_DLOG("SCAN", "HUD capture failed: " + cap.error);
                }
                out.cached_icon_count = loadout_rec_.CachedIconCount();

                std::lock_guard<std::mutex> lk(mtx_);
                if (!stop_) {
                    hud_output_ = std::move(out);
                    has_hud_output_ = true;
                    if (notify_hwnd_) PostMessageW(notify_hwnd_, kWmHudScanDone, 0, 0);
                }
                continue;
            }

            if (do_loadout) {
                const auto cap = capturer.CaptureFullFrame(loadout_hwnd);
                LoadoutScanOutput out{};
                out.capture_ok = cap.ok && !cap.image.Empty();
                out.capture_error = cap.error;
                if (out.capture_ok) {
                    out.result = loadout_rec_.RecognizeLoadout(cap.image, loadout_anchor, loadout_db);
                    HD2_DLOG("SCAN", "Loadout scan done: ok=" + std::string(out.result.ok ? "1" : "0") +
                                         " msg=" + out.result.message);
                } else {
                    HD2_DLOG("SCAN", "Loadout full-frame capture failed: " + cap.error);
                }

                std::lock_guard<std::mutex> lk(mtx_);
                if (!stop_) {
                    loadout_output_ = std::move(out);
                    has_loadout_output_ = true;
                    if (notify_hwnd_) PostMessageW(notify_hwnd_, kWmLoadoutScanDone, 0, 0);
                }
            }
        }

        capturer.ReleaseDuplication();
        HD2_DLOG("SCAN", "ScanWorker thread stopped cleanly");
    }

    hd2::HudStratagemRecognizer& hud_rec_;
    hd2::LoadoutRecognizer& loadout_rec_;

    std::mutex mtx_;
    std::condition_variable cv_;
    std::thread worker_;
    bool stop_ = false;
    HWND notify_hwnd_ = nullptr;
    std::filesystem::path icon_cache_dir_;

    bool pending_init_cache_ = false;
    bool pending_hud_ = false;
    HWND hud_req_hwnd_ = nullptr;
    hd2::StratagemDatabase hud_req_db_;
    bool hud_req_from_wheel_ = false;

    bool pending_loadout_ = false;
    HWND loadout_req_hwnd_ = nullptr;
    hd2::RectI loadout_req_anchor_{};
    hd2::StratagemDatabase loadout_req_db_;

    bool has_hud_output_ = false;
    HudScanOutput hud_output_;

    bool has_loadout_output_ = false;
    LoadoutScanOutput loadout_output_;
};

class Application {
public:
    std::filesystem::path base_dir;
    std::filesystem::path config_path;
    std::filesystem::path db_path;
    std::filesystem::path icon_cache_dir;
    std::filesystem::path html_path;
    std::filesystem::path debug_log_path;
    bool cli_force_debug_log = false;

    hd2::AppConfig cfg;
    hd2::StratagemDatabase db;
    hd2::HudStratagemRecognizer hud_rec;
    hd2::LoadoutRecognizer loadout_rec;
    ScanWorker scan_worker{hud_rec, loadout_rec};
    hd2::WheelOverlay overlay;
    hd2::InputEngine input;
    hd2::SettingsWindow settings_wnd;
    hd2::TrayIcon tray;
    hd2::RadialWheelTracker tracker;

    bool wheel_active = false;
    bool wheel_preview_mode = false;
    uint64_t wheel_opened_tick = 0;
    uint64_t preview_end_tick = 0;
    bool pending_hud_refresh = false;
    bool dirty_render = false;

    std::vector<hd2::WheelItem> active_items;
    std::vector<hd2::WheelItem> cached_hud_items;
    uint64_t cached_hud_tick = 0;
    double last_capture_ms = 0.0;
    double last_hud_ms = 0.0;
    int cached_icon_count = 0;
    bool last_game_fg = false;

    std::vector<DiscoveredUnknown> unknown_discovered;
    std::deque<std::string> logs;

    // Thread-safe bridge for macro worker -> main UI thread log notifications
    std::atomic<HWND> ui_hwnd_atomic{nullptr};
    std::mutex macro_log_mtx;
    std::deque<std::string> pending_macro_logs;

    // Heap-owned Wiki sync shared state (zero UAF on exit)
    bool wiki_sync_busy = false;
    std::shared_ptr<WikiSyncShared> active_wiki_sync;

    void ApplyDebugLogging() const {
        const bool enable = cfg.debug_log_enabled || cli_force_debug_log;
        hd2::DebugLog().Configure(enable, debug_log_path);
    }

    void AddLog(const std::string& msg) {
        logs.push_back("[" + TimeStampHms() + "] " + msg);
        while (logs.size() > 80) logs.pop_front();
        HD2_DLOG("APP", msg);
    }

    void EnqueueMacroFailureLogFromWorker(const std::string& info) {
        {
            std::lock_guard<std::mutex> lk(macro_log_mtx);
            if (pending_macro_logs.size() < 32) {
                pending_macro_logs.push_back("发键异常: " + info);
            }
        }
        HWND hwnd = ui_hwnd_atomic.load(std::memory_order_acquire);
        if (hwnd) PostMessageW(hwnd, kWmMacroEvent, 0, 0);
    }

    void DrainMacroLogsOnMainThread() {
        std::deque<std::string> batch;
        {
            std::lock_guard<std::mutex> lk(macro_log_mtx);
            batch.swap(pending_macro_logs);
        }
        if (batch.empty()) return;
        for (const auto& s : batch) AddLog(s);
        PushStateToUi();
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
            it.display_name = e->DisplayName();
            it.name_en = e->name_en;
            it.code = e->code;
            it.color = e->color;
            it.db_verified = true;
            loadout_rec.CopyCachedIcon(e->id, it.icon);
            items.push_back(std::move(it));
        };
        for (const auto& id : cfg.loadout_slots) push_id(id);
        for (const auto& cs : cfg.custom_slots) push_id(cs.stratagem_id);
        return items;
    }

    void HandleHudScanDoneOnMainThread() {
        HudScanOutput out;
        if (!scan_worker.TakeHudOutput(out)) return;

        cached_icon_count = out.cached_icon_count;
        if (out.capture_ms > 0.0) last_capture_ms = out.capture_ms;
        if (out.hud_ms > 0.0) last_hud_ms = out.hud_ms;

        if (!out.ok || out.items.empty()) {
            if (settings_wnd.IsVisible()) PushStateToUi();
            return;
        }

        for (const auto& u : out.unknowns) {
            bool seen = false;
            for (const auto& existing : unknown_discovered) {
                if (existing.code == u.code) { seen = true; break; }
            }
            if (!seen && unknown_discovered.size() < 12) {
                unknown_discovered.push_back(u);
            }
        }

        cached_hud_items = std::move(out.items);
        cached_hud_tick = out.completed_tick ? out.completed_tick : GetTickCount64();

        if (wheel_active && !wheel_preview_mode &&
            cfg.wheel_source_mode == hd2::WheelSourceMode::DynamicHud) {
            active_items = cached_hud_items;
            tracker.Configure(static_cast<int>(active_items.size()),
                              cfg.wheel_deadzone_px, cfg.wheel_max_radius_px);
            dirty_render = true;
            RenderWheel();
        }
        if (settings_wnd.IsVisible()) PushStateToUi();
    }

    void HandleLoadoutScanDoneOnMainThread() {
        LoadoutScanOutput out;
        if (!scan_worker.TakeLoadoutOutput(out)) return;

        if (!out.capture_ok) {
            AddLog("备战界面截屏失败: " + out.capture_error);
            PushStateToUi();
            return;
        }

        const auto& res = out.result;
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

    void OpenWheel() {
        HWND fg = nullptr;
        if (!IsGameAllowed(&fg)) return;

        wheel_preview_mode = false;
        wheel_active = true;
        wheel_opened_tick = GetTickCount64();
        tracker.Reset();

        if (cfg.wheel_source_mode == hd2::WheelSourceMode::DynamicHud) {
            // Instant 0ms display if we already have a recent HUD cache (< 45s old), plus silent live refresh after HUD animation settles!
            const bool cache_fresh = !cached_hud_items.empty() && ((wheel_opened_tick - cached_hud_tick) < 45000);
            active_items = cache_fresh ? cached_hud_items : std::vector<hd2::WheelItem>{};
            pending_hud_refresh = true;
        } else {
            active_items = BuildLoadout4Plus6Items();
            pending_hud_refresh = false;
        }

        tracker.Configure(static_cast<int>(active_items.size()), cfg.wheel_deadzone_px, cfg.wheel_max_radius_px);
        overlay.CenterOnMonitorOf(fg, cfg.wheel_scale);

        // Arm confirm click/key swallow gate ONLY when TriggerMode uses mouse click or custom key.
        const bool need_click_gate = (cfg.trigger_mode != hd2::TriggerMode::ReleaseOpenKey);
        input.SetWheelConfirmGate(need_click_gate, cfg.trigger_mode, cfg.trigger_custom_vk, 12000);
        dirty_render = true;
        HD2_DLOG("WHEEL", "OpenWheel items=" + std::to_string(active_items.size()) +
                              " pending_hud=" + std::string(pending_hud_refresh ? "1" : "0"));
        RenderWheel();
    }

    void CloseWheel(bool commit, bool triggered_by_release_or_2nd_tap) {
        if (!wheel_active) return;

        const hd2::WheelMathResult math = tracker.Evaluate();
        const bool valid_sel = commit && !wheel_preview_mode &&
                               math.sector >= 0 && math.sector < static_cast<int>(active_items.size());
        hd2::WheelItem chosen{};
        if (valid_sel) chosen = active_items[math.sector];

        wheel_active = false;
        wheel_preview_mode = false;
        pending_hud_refresh = false;
        dirty_render = false;
        input.SetWheelConfirmGate(false, hd2::TriggerMode::ReleaseOpenKey, 0, 0);
        overlay.Hide();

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
            job.require_game_fg = cfg.only_in_game;
            job.label = chosen.display_name;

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
            AddLog("轮盘呼叫: " + chosen.display_name + " [" + hd2::CodeToString(chosen.code) + "]");
            PushStateToUi();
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
        job.require_game_fg = cfg.only_in_game;
        job.open_action = (cfg.open_key_behavior == hd2::OpenKeyBehavior::Toggle)
                              ? hd2::MacroOpenAction::TapToggleOpenKey
                              : hd2::MacroOpenAction::HoldOpenKeyDuring;
        job.label = "快捷槽" + std::to_string(slot_idx + 1) + ":" + e->DisplayName();
        input.EnqueueMacro(std::move(job));
        AddLog("一键快捷呼叫: " + e->DisplayName() + " [" + hd2::CodeToString(e->code) + "]");
        PushStateToUi();
    }

    void RunLoadoutScanHotkey() {
        HWND fg = nullptr;
        if (!IsGameAllowed(&fg)) return;
        AddLog("已触发后台选装界面识别...");
        PushStateToUi();
        scan_worker.RequestLoadoutScan(fg, cfg.loadout_anchor_rect, db);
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
        st.mode_badge = (cfg.wheel_source_mode == hd2::WheelSourceMode::DynamicHud)
                            ? L"战局实时识别 · 双向校验"
                            : L"备战 4自带 + 6自定义";
        if (wheel_preview_mode) {
            st.hint_text = L"预览模式（2.5秒后自动隐藏）";
        } else {
            switch (cfg.trigger_mode) {
                case hd2::TriggerMode::ReleaseOpenKey: st.hint_text = L"滑动选区 · 松手呼叫"; break;
                case hd2::TriggerMode::MouseLeft:      st.hint_text = L"滑动选区 · 点左键呼叫"; break;
                case hd2::TriggerMode::MouseRight:     st.hint_text = L"滑动选区 · 点右键呼叫"; break;
                case hd2::TriggerMode::MouseMiddle:    st.hint_text = L"滑动选区 · 点中键呼叫"; break;
                case hd2::TriggerMode::MouseX1:        st.hint_text = L"滑动选区 · 点侧键X1呼叫"; break;
                case hd2::TriggerMode::MouseX2:        st.hint_text = L"滑动选区 · 点侧键X2呼叫"; break;
                case hd2::TriggerMode::CustomKey:      st.hint_text = L"滑动选区 · 按确认键呼叫"; break;
            }
        }
        overlay.Render(st);
        dirty_render = false;
    }

    void CancelWikiSync() {
        if (!active_wiki_sync) return;
        std::lock_guard<std::mutex> lk(active_wiki_sync->mtx);
        active_wiki_sync->cancelled.store(true, std::memory_order_release);
        active_wiki_sync->notify_hwnd = nullptr;
        active_wiki_sync.reset();
        wiki_sync_busy = false;
    }

    void StartWikiSyncAsync() {
        if (wiki_sync_busy) return;
        wiki_sync_busy = true;
        AddLog("开始直连 helldivers.wiki.gg 同步战备库...");
        PushStateToUi();

        auto shared = std::make_shared<WikiSyncShared>();
        shared->notify_hwnd = settings_wnd.Handle();
        active_wiki_sync = shared;

        // Thread captures ONLY heap-owned shared_ptr -> zero UAF even if app exits mid-request.
        std::thread([shared]() {
            std::string body;
            std::string err;
            const bool ok = hd2::StratagemDatabase::FetchWikiCargoJson(body, err, &shared->cancelled);
            std::lock_guard<std::mutex> lk(shared->mtx);
            if (shared->cancelled.load(std::memory_order_acquire)) return;
            shared->fetch_ok = ok;
            shared->raw_json = std::move(body);
            shared->error = std::move(err);
            if (shared->notify_hwnd) {
                PostMessageW(shared->notify_hwnd, kWmWikiSyncDone, 0, 0);
            }
        }).detach();
    }

    void FinishWikiSyncOnMainThread() {
        bool fetch_ok = false;
        std::string raw_json;
        std::string fetch_err;
        if (active_wiki_sync) {
            std::lock_guard<std::mutex> lk(active_wiki_sync->mtx);
            fetch_ok = active_wiki_sync->fetch_ok;
            raw_json = std::move(active_wiki_sync->raw_json);
            fetch_err = std::move(active_wiki_sync->error);
            active_wiki_sync.reset();
        }
        wiki_sync_busy = false;

        hd2::WikiSyncResult res{};
        if (fetch_ok) {
            // Merge directly on main thread so custom edits made during download are never overwritten.
            res = db.MergeWikiCargoJson(raw_json);
        } else {
            res.error = fetch_err.empty() ? "Wiki sync cancelled or failed" : fetch_err;
        }

        if (res.ok) {
            std::string save_err;
            db.SaveToFile(db_path, save_err);
            AddLog("Wiki 同步成功: 共 " + std::to_string(res.total_count) +
                   " 条战备 (新增 " + std::to_string(res.added_count) +
                   ", 更新 " + std::to_string(res.updated_count) + ")");
        } else {
            AddLog("Wiki 同步失败: " + res.error);
        }

        nlohmann::json msg = {
            {"type", "wiki_sync_done"},
            {"ok", res.ok},
            {"total", res.total_count},
            {"added", res.added_count},
            {"updated", res.updated_count},
            {"error", res.error},
        };
        settings_wnd.PostJsonToUi(msg.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
        PushStateToUi();
    }

    void PushStateToUi() {
        try {
            nlohmann::json strat_arr = nlohmann::json::array();
            for (const auto& e : db.Entries()) {
                strat_arr.push_back({
                    {"id", e.id},
                    {"name_en", e.name_en},
                    {"name_zh", e.name_zh},
                    {"display_name", e.DisplayName()},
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
                    {"display_name", it.display_name},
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
            for (const auto& l : logs) log_arr.push_back(l);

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
                    {"last_capture_ms", last_capture_ms},
                    {"last_hud_ms", last_hud_ms},
                    {"wiki_sync_busy", wiki_sync_busy},
                    {"debug_log_active", hd2::DebugLog().Enabled()},
                }},
            };
            settings_wnd.PostJsonToUi(root.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
        } catch (const std::exception& ex) {
            HD2_DLOG("UI", std::string("PushStateToUi serialization error: ") + ex.what());
        }
    }

    void HandleWebMessage(const std::string& raw_json) {
        try {
            const auto msg = nlohmann::json::parse(raw_json);
            const std::string type = msg.value("type", "");
            if (type == "init") {
                settings_wnd.MarkUiReady();
                PushStateToUi();
            } else if (type == "save_config" && msg.contains("config")) {
                hd2::ConfigFromJson(msg["config"], cfg);
                ApplyDebugLogging();
                std::string err;
                hd2::SaveConfigFile(config_path, cfg, err);
                input.ApplyConfig(cfg);
                AddLog("设置已保存");
                PushStateToUi();
            } else if (type == "sync_wiki") {
                StartWikiSyncAsync();
            } else if (type == "add_custom_stratagem" && msg.contains("entry")) {
                const auto& j = msg["entry"];
                hd2::StratagemEntry e;
                e.name_zh = j.value("name_zh", "");
                e.name_en = j.value("name_en", e.name_zh);
                e.code = hd2::StringToCode(j.value("code", ""));
                e.color = hd2::StringToColor(j.value("color", "yellow"));
                e.source = j.value("source", "custom");
                if (e.code.size() >= 2) {
                    db.UpsertCustom(e);
                    const std::string code_str = hd2::CodeToString(e.code);
                    unknown_discovered.erase(
                        std::remove_if(unknown_discovered.begin(), unknown_discovered.end(),
                                       [&](const DiscoveredUnknown& u) { return u.code == code_str; }),
                        unknown_discovered.end());
                    std::string err;
                    db.SaveToFile(db_path, err);
                    AddLog("已添加本地战备: " + e.DisplayName() + " [" + code_str + "]");
                    PushStateToUi();
                }
            } else if (type == "delete_custom_stratagem") {
                const std::string id = msg.value("id", "");
                if (db.DeleteCustom(id)) {
                    std::string err;
                    db.SaveToFile(db_path, err);
                    AddLog("已删除自定义战备: " + id);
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
                    AddLog("已从最近战局同步 " + std::to_string(filled) + " 个携带战备");
                    settings_wnd.PostJsonToUi(nlohmann::json{{"type", "toast"}, {"message", "已同步 " + std::to_string(filled) + " 个自带战备"}}.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
                    PushStateToUi();
                } else {
                    settings_wnd.PostJsonToUi(nlohmann::json{{"type", "toast"}, {"message", "暂无战局识别记录，请先进战局按一次 Ctrl"}}.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
                }
            } else if (type == "clear_loadout_calibration") {
                cfg.loadout_anchor_rect = {};
                std::string err;
                hd2::SaveConfigFile(config_path, cfg, err);
                AddLog("已重置备战界面标定，下次按扫描热键将重新自动标定");
                settings_wnd.PostJsonToUi(nlohmann::json{{"type", "toast"}, {"message", "已重置选装界面标定"}}.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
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
        } catch (const std::exception& ex) {
            HD2_DLOG("UI", std::string("HandleWebMessage error: ") + ex.what());
        } catch (...) {
            HD2_DLOG("UI", "HandleWebMessage unknown exception");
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

        const bool game_fg = hd2::InputEngine::IsForegroundHelldivers2();
        if (game_fg != last_game_fg) {
            last_game_fg = game_fg;
            input.SyncStuckKeyStates();
            HD2_DLOG("APP", std::string("Foreground helldivers2.exe -> ") + (game_fg ? "TRUE" : "FALSE"));
            if (settings_wnd.IsVisible()) PushStateToUi();
        }

        if (wheel_active) {
            HWND fg = nullptr;
            if (!IsGameAllowed(&fg)) {
                CloseWheel(false, false);
                return;
            }

            // Safety auto-close if wheel stays open > 15s (e.g. missed key-up across UAC).
            if ((now - wheel_opened_tick) > 15000) {
                input.SyncStuckKeyStates();
                CloseWheel(false, false);
                return;
            }

            if (pending_hud_refresh &&
                (now - wheel_opened_tick) >= static_cast<uint64_t>(cfg.hud_settle_delay_ms)) {
                pending_hud_refresh = false;
                scan_worker.RequestHudScan(fg, db, true);
            }

            if (dirty_render) {
                RenderWheel();
            }
        }
    }

    void OnHudPollTimer() {
        if (!cfg.hud_always_visible_poll || wheel_active) return;
        if (cfg.wheel_source_mode != hd2::WheelSourceMode::DynamicHud) return;
        HWND fg = nullptr;
        if (!hd2::InputEngine::IsForegroundHelldivers2(&fg)) return;
        scan_worker.RequestHudScan(fg, db, false);
    }
};

}  // namespace

int WINAPI wWinMain(HINSTANCE hinst, HINSTANCE, PWSTR cmd_line, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    ComScope com_scope(COINIT_APARTMENTTHREADED);

    const std::wstring cmd(cmd_line ? cmd_line : L"");
    const bool smoke_mode = (cmd.find(L"--smoke") != std::wstring::npos);
    const bool cli_debug_log = (cmd.find(L"--debug-log") != std::wstring::npos);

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
    app.cli_force_debug_log = cli_debug_log;
    app.base_dir = ResolveBaseDir();
    app.config_path = app.base_dir / L"config.json";
    app.db_path = app.base_dir / L"data" / L"stratagems.json";
    app.icon_cache_dir = app.base_dir / L"data" / L"icon_cache";
    app.html_path = app.base_dir / L"ui" / L"index.html";
    app.debug_log_path = app.base_dir / L"debug.log";

    std::string err;
    if (!hd2::LoadConfigFile(app.config_path, app.cfg, err)) {
        hd2::SaveConfigFile(app.config_path, app.cfg, err);
    }
    app.ApplyDebugLogging();
    HD2_DLOG("APP", "Starting HD2StratagemWheel (elevated=" +
                        std::string(hd2::InputEngine::IsProcessElevated() ? "1" : "0") + ")");

    if (!app.db.LoadFromFile(app.db_path, err)) {
        app.AddLog("初始战备库未找到，将在联网后自动从 Wiki 同步");
    } else {
        app.AddLog("已加载本地战备库: " + std::to_string(app.db.Entries().size()) + " 条");
    }

    if (!app.overlay.Initialize(hinst, err)) {
        HD2_DLOG("APP", "Overlay init failed: " + err);
        if (!smoke_mode) MessageBoxW(nullptr, hd2::Utf8ToWide("浮层初始化失败: " + err).c_str(), L"HD2 战备轮盘", MB_ICONERROR);
        hd2::DebugLog().Shutdown();
        if (single_mutex) { ReleaseMutex(single_mutex); CloseHandle(single_mutex); }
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
            app.EnqueueMacroFailureLogFromWorker(info);
        }
    };

    if (!app.input.Initialize(hinst, std::move(icb), err)) {
        HD2_DLOG("APP", "InputEngine init failed: " + err);
        if (!smoke_mode) MessageBoxW(nullptr, hd2::Utf8ToWide("输入引擎初始化失败: " + err).c_str(), L"HD2 战备轮盘", MB_ICONERROR);
        app.overlay.Shutdown();
        hd2::DebugLog().Shutdown();
        if (single_mutex) { ReleaseMutex(single_mutex); CloseHandle(single_mutex); }
        return 2;
    }
    app.input.ApplyConfig(app.cfg);

    if (smoke_mode) {
        // Non-interactive smoke test: verify config, DB, Chinese custom ID, overlay render, hook thread, ScanWorker, and clean COM shutdown.
        app.scan_worker.Start(nullptr, app.icon_cache_dir);
        app.active_items = app.BuildLoadout4Plus6Items();
        app.tracker.Configure(static_cast<int>(app.active_items.size()), app.cfg.wheel_deadzone_px, app.cfg.wheel_max_radius_px);
        app.tracker.AddDelta(50.0f, -50.0f);
        app.wheel_active = true;
        app.wheel_preview_mode = true;
        app.RenderWheel();
        Sleep(80);
        app.overlay.Hide();
        app.scan_worker.Stop();
        app.input.Shutdown();
        app.overlay.Shutdown();
        hd2::DebugLog().Shutdown();
        return app.db.Entries().empty() ? 3 : 0;
    }

    auto on_window_msg = [&](UINT msg, WPARAM wp, LPARAM lp) -> bool {
        if (msg == WM_TIMER) {
            if (wp == kTimerMainTick) {
                app.OnMainTimer();
                return true;
            }
            if (wp == kTimerHudPoll) {
                app.OnHudPollTimer();
                return true;
            }
            return false;
        }
        if (msg == hd2::TrayIcon::kWmTrayCallback) {
            app.tray.HandleTrayMessage(lp, app.cfg.wheel_source_mode == hd2::WheelSourceMode::DynamicHud);
            return true;
        }
        if (msg == WM_COMMAND) {
            return app.tray.HandleCommand(LOWORD(wp));
        }
        if (msg == kWmWikiSyncDone) {
            app.FinishWikiSyncOnMainThread();
            return true;
        }
        if (msg == kWmHudScanDone) {
            app.HandleHudScanDoneOnMainThread();
            return true;
        }
        if (msg == kWmLoadoutScanDone) {
            app.HandleLoadoutScanDoneOnMainThread();
            return true;
        }
        if (msg == kWmMacroEvent) {
            app.DrainMacroLogsOnMainThread();
            return true;
        }
        return false;
    };

    if (!app.settings_wnd.Initialize(
            hinst, nullptr, app.html_path,
            [&](const std::string& json_utf8) { app.HandleWebMessage(json_utf8); },
            on_window_msg, err)) {
        HD2_DLOG("APP", "SettingsWindow init failed: " + err);
        MessageBoxW(nullptr, hd2::Utf8ToWide("设置窗口初始化失败: " + err).c_str(), L"HD2 战备轮盘", MB_ICONERROR);
        app.input.Shutdown();
        app.overlay.Shutdown();
        hd2::DebugLog().Shutdown();
        if (single_mutex) { ReleaseMutex(single_mutex); CloseHandle(single_mutex); }
        return 3;
    }

    HWND main_hwnd = app.settings_wnd.Handle();
    app.ui_hwnd_atomic.store(main_hwnd, std::memory_order_release);
    app.scan_worker.Start(main_hwnd, app.icon_cache_dir);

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
        app.AddLog(std::string("托盘切换模式 -> ") +
                   (app.cfg.wheel_source_mode == hd2::WheelSourceMode::DynamicHud ? "战局实时全识别" : "4自带+6自定义"));
        app.PushStateToUi();
    };
    tcb.on_sync_wiki = [&]() { app.StartWikiSyncAsync(); };
    tcb.on_quit = [&]() { PostQuitMessage(0); };
    app.tray.Create(main_hwnd, std::move(tcb));

    // Attach our tactical icon to the settings window title bar & taskbar too.
    if (HICON ic = app.tray.IconHandle()) {
        SendMessageW(main_hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(ic));
        SendMessageW(main_hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(ic));
    }

    app.settings_wnd.ShowAndFocus();
    app.AddLog("系统就绪 (仅 helldivers2.exe 前台生效: " + std::string(app.cfg.only_in_game ? "开" : "关") + ")");
    if (app.cfg.auto_sync_wiki_on_start) {
        app.StartWikiSyncAsync();
    }

    // Bind timers to main_hwnd so IDs are exact, KillTimer succeeds, and WebView2/COM WM_TIMERs are never hijacked.
    SetTimer(main_hwnd, kTimerMainTick, 16, nullptr);
    SetTimer(main_hwnd, kTimerHudPoll, 550, nullptr);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    HD2_DLOG("APP", "Shutting down...");
    app.ui_hwnd_atomic.store(nullptr, std::memory_order_release);
    KillTimer(main_hwnd, kTimerMainTick);
    KillTimer(main_hwnd, kTimerHudPoll);
    app.CancelWikiSync();
    app.CloseWheel(false, false);
    app.input.Shutdown();
    app.scan_worker.Stop();
    app.overlay.Shutdown();
    // Destroy settings window BEFORE destroying tray HICON referenced via WM_SETICON.
    app.settings_wnd.Shutdown();
    app.tray.Destroy();
    hd2::DebugLog().Shutdown();

    if (single_mutex) {
        ReleaseMutex(single_mutex);
        CloseHandle(single_mutex);
    }
    return 0;
}
