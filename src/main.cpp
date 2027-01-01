#include "app_runtime_utils.hpp"
#include "capture.hpp"
#include "config.hpp"
#include "crosshair_overlay.hpp"
#include "gamepad_engine.hpp"
#include "hd2_settings.hpp"
#include "hud_cooldown_reader.hpp"
#include "hud_recognizer.hpp"
#include "hud_scan_service.hpp"
#include "input_engine.hpp"
#include "loadout_auto_equip.hpp"
#include "loadout_picker_overlay.hpp"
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
constexpr UINT kWmIconSaved = WM_APP + 73;
constexpr UINT kWmHudCooldownDone = WM_APP + 74;
constexpr UINT_PTR kTimerMainTick = 1;
constexpr UINT_PTR kTimerHudPoll = 2;

using hd2::ComScope;
using hd2::CopyUtf8ToClipboard;
using hd2::DebugCaptureJob;
using hd2::DebugItemSummary;
using hd2::DebugSaveDoneEvent;
using hd2::DisableBackgroundTimerThrottling;
using hd2::HudScanRequest;
using hd2::HudScanResponse;
using hd2::IconSaveJob;
using hd2::LoadoutScanRequest;
using hd2::LoadoutScanResponse;
using hd2::ResolveBaseDir;
using hd2::RoMtaScope;
using hd2::SafeJsonFloat;
using hd2::SafeJsonString;
using hd2::TimeStampFileCompact;
using hd2::TimeStampFullMs;
using hd2::TimeStampHms;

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
    std::atomic<uint8_t> cancel_source{0};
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

constexpr uint64_t kMinBitBltGapMs = 260;
constexpr uint64_t kFastSlideRetryWgcMs = 35;
constexpr uint64_t kFastSlideRetryGdiMs = 55;
constexpr uint64_t kSyncPulseDurationMs = 260;
constexpr uint64_t kUnverifiedRecoveryPollMs = 600;
constexpr int kMaxUnverifiedRecoveryScans = 15;

struct DiscoveredUnknown {
    std::string code;
    hd2::StratagemColor color = hd2::StratagemColor::Yellow;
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
    hd2::LoadoutPickerOverlay loadout_picker;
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
    bool loadout_picker_active = false;
    int loadout_picker_selected = 0;
    int loadout_picker_scroll = 0;
    uint64_t loadout_picker_opened_tick = 0;
    HWND loadout_picker_target_wnd = nullptr;
    bool aim_rmb_held = false;
    bool aim_mmb_suppressed = false;
    bool gp_aim_lt_held = false;
    bool wheel_opened_by_gamepad = false;
    hd2::GamepadFlickRelease gp_flick;
    bool pending_hud_refresh = false;
    bool fast_settle_retry_pending = false;
    bool hud_scan_in_flight = false;
    uint64_t hud_generation = 0;
    bool loadout_scan_in_flight = false;
    bool wheel_hidden_for_scan = false;
    int hud_scan_attempts = 0;
    int bg_poll_drop_streak = 0;
    std::chrono::steady_clock::time_point next_hud_scan_tp{};
    bool has_last_hud_capture_tp = false;
    std::chrono::steady_clock::time_point last_hud_capture_tp{};
    bool last_hud_capture_from_wheel = false;
    hd2::DisruptorRuntimeState disruptor_state{};
    hd2::DisruptorPhaseTracker disruptor_phase{};
    uint64_t last_disruptor_scan_tick = 0;
    std::vector<hd2::WheelItem> last_disruptor_live_items;
    struct PendingDisruptorCall {
        bool active = false;
        uint64_t call_id = 0;
        uint64_t wheel_session = 0;
        uint64_t created_tick = 0;
        uint64_t deadline_tick = 0;
        bool was_gamepad = false;
        bool triggered_by_release_or_2nd_tap = false;
        bool holding_menu_open = false;
        bool toggle_menu_opened_by_us = false;
        bool needs_menu_preopen = false;
        uint64_t preopen_tick = 0;
        std::string stratagem_id;
        std::string name_zh;
        std::string name_en;
        std::string display_name;
        hd2::StratagemColor color = hd2::StratagemColor::Unknown;
        bool allow_index_fallback = false;
        int fallback_index = -1;
        size_t expected_live_count = 0;
    };
    PendingDisruptorCall pending_disruptor_call{};
    uint64_t next_disruptor_call_id = 0;
    bool status_banner_is_disruptor_defer = false;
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
    hd2::HudCacheVerification hud_verification;
    hd2::HudFollowupPreview followup_preview;
    hd2::PendingHudSelection pending_selection;
    uint64_t mission_pinned_tick = 0;
    hd2::StratagemCooldownTracker cooldown_tracker;
    uint64_t last_cd_render_sec_bucket = 0;
    struct CachedCurtainIconFeats {
        int count = 0;
        std::array<std::array<float, 16 * 16>, 2> feats{};
    };
    std::unordered_map<std::string, CachedCurtainIconFeats> curtain_icon_feat_cache;
    std::shared_ptr<const std::vector<hd2::HudIconCandidate>> hud_icon_candidates_cache;
    bool hud_icon_candidates_dirty = true;

    hd2::MacroJob last_call;
    uint64_t next_call_id = 0;
    uint64_t last_call_tick = 0;
    hd2::HudRowTimerKind last_call_evidence = hd2::HudRowTimerKind::None;

    double last_capture_ms = 0.0;
    double last_hud_ms = 0.0;
    int cached_icon_count = 0;
    int wiki_icon_count = 0;
    int debug_capture_count = 0;
    uint64_t last_poll_debug_save_tick = 0;
    int last_poll_debug_item_count = -1;
    bool last_game_fg = false;
    bool last_settings_visible = false;
    bool ui_state_dirty = false;
    bool ui_status_dirty = false;
    uint64_t game_fg_since_tick = 0;
    uint64_t game_bg_since_tick = 0;
    uint64_t last_hd2_settings_poll_tick = 0;
    bool wgc_idle_released = false;
    HWND wgc_warmup_window = nullptr;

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

    // Dedicated background HUD/Loadout capture & icon/debug archiver service (0-block main & hook threads)
    hd2::HudScanService scan_service;
    uint64_t ui_icon_version = 1;

    const char* IconSourceForId(const std::string& id) const {
        if (id.empty()) return "";
        if (loadout_rec.HasWikiIcon(id)) return "wiki";
        if (loadout_rec.HasInGameIcon(id)) return "cache";
        return "";
    }

    void RefreshDbSnapshot() {
        db_snapshot = std::make_shared<hd2::StratagemDatabase>(db);
        hud_icon_candidates_dirty = true;
    }

    void RefreshLoadoutSnapshot() {
        loadout_snapshot = std::make_shared<hd2::LoadoutRecognizer>(loadout_rec);
    }

    void EnqueueIconSaveJob(std::string stratagem_id, std::filesystem::path path, hd2::BgraImage image) {
        scan_service.EnqueueIconSave(std::move(stratagem_id), std::move(path), std::move(image));
    }

    void StartBackgroundWorkers() {
        scan_service.ConfigureDebugDir(debug_capture_dir);
        hd2::HudScanServiceNotify notify{};
        notify.hwnd = settings_wnd.Handle();
        notify.wm_hud_scan_done = kWmHudScanDone;
        notify.wm_hud_cooldown_done = kWmHudCooldownDone;
        notify.wm_loadout_scan_done = kWmLoadoutScanDone;
        notify.wm_debug_save_done = kWmDebugSaveDone;
        notify.wm_icon_saved = kWmIconSaved;
        scan_service.Start(notify);
    }

    void StopBackgroundWorkers() {
        scan_service.Stop();
    }

    void RequestWorkerReleaseCaptureSession() {
        wgc_warmup_window = nullptr;
        scan_service.RequestReleaseCaptureSession();
    }

    hd2::CaptureBackend EffectiveCaptureBackend() const noexcept {
        return hd2::ResolveEffectiveCaptureBackend(cfg.capture_backend, hd2_settings);
    }

    void RefreshHd2SettingsHot() {
        const hd2::Hd2UserSettings latest = hd2::ReadHd2UserSettings();
        if (!latest.found && !latest.input.file_found) return;
        const hd2::CaptureBackend prev_eff_backend = EffectiveCaptureBackend();
        const bool geom_changed = !hd2_settings.found ||
                                  latest.screen_w != hd2_settings.screen_w ||
                                  latest.screen_h != hd2_settings.screen_h ||
                                  std::fabs(latest.hud_scale - hd2_settings.hud_scale) > 0.01f;
        const bool display_changed = geom_changed ||
                                     latest.found != hd2_settings.found ||
                                     latest.fullscreen != hd2_settings.fullscreen ||
                                     latest.borderless_fullscreen != hd2_settings.borderless_fullscreen ||
                                     latest.hdr_enabled != hd2_settings.hdr_enabled;
        const bool input_changed = (latest.input != hd2_settings.input);
        if (display_changed || input_changed) {
            hd2_settings = latest;
            if (geom_changed) {
                scan_service.RequestResetGridHint();
            }
            if (prev_eff_backend == hd2::CaptureBackend::WgcHdr &&
                EffectiveCaptureBackend() == hd2::CaptureBackend::GdiSafe) {
                RequestWorkerReleaseCaptureSession();
            }
            if (display_changed) {
                AddLog(std::string(Tr("检测到游戏配置变更: ", "Detected updated HD2 config: ")) + hd2_settings.Summary());
            }
            if (input_changed) {
                AddLog(std::string(Tr("检测到游戏键位变更: ", "Detected updated HD2 keybinds: ")) +
                       hd2_settings.KeybindSummary(cfg.language));
            }
            if (settings_wnd.IsVisible()) PushStatusToUi();
        }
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
        if (loadout_picker_active) {
            RenderLoadoutPicker();
        }
        if (wheel_active) {
            RenderWheel();
        }
    }

    void SyncFileLoggingFlag() const {
        hd2::SetCrashLogEnabled(cfg.enable_file_logging);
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
            overlaps_hud,
            550,
            fast_settle_retry_pending);

        auto effective_tp = (from_wheel_open && pending_hud_refresh && next_hud_scan_tp > now_tp)
                                ? next_hud_scan_tp
                                : now_tp;
        const bool exempt_from_gap =
            from_wheel_open && ((hud_scan_attempts == 0 && !last_hud_capture_from_wheel) || fast_settle_retry_pending);
        if (!exempt_from_gap && has_last_hud_capture_tp) {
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
            if (wheel_sync_state == hd2::WheelSyncState::Unverified ||
                (active_items_are_disruptor && wheel_sync_state == hd2::WheelSyncState::Synced)) {
                // Avoid periodic wheel flicker during calm jammer-recovery or 2s Disruptor polls on narrow screens.
                pending_hud_refresh = false;
                force_render = true;
                dirty_render = true;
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
        req.generation = hud_generation;
        req.wheel_session_id = from_wheel_open ? wheel_session_id : 0;
        req.wheel_opened_tick = from_wheel_open ? wheel_opened_tick : 0;
        req.has_wheel_opened_tp = from_wheel_open;
        req.wheel_opened_tp = wheel_opened_tp;
        req.capture_not_before = effective_tp;
        req.fg_wnd = fg_wnd;
        req.backend = EffectiveCaptureBackend();
        req.from_wheel_open = from_wheel_open;
        req.only_in_game = cfg.only_in_game;
        req.attempt_num = from_wheel_open ? (hud_scan_attempts + 1) : 0;
        req.save_debug_capture = cfg.debug_save_hud_captures;
        req.force_disruptor_mode = disruptor_state.IsStickyActive(now);
        // On normal frames (disruptor_detected == false) the worker skips verification completely (0ms overhead).
        // Under Disruptor, verify 38ms later whenever phase isn't freshly locked, near a wipe boundary, or on
        // periodic 2s live refreshes while the wheel stays held open so Frankenstein mid-wipe hybrids are eliminated.
        req.verify_disruptor_stable =
            !disruptor_phase.IsPhaseFresh(now) ||
            disruptor_phase.IsInWipeWindow(now) ||
            (from_wheel_open && hud_scan_attempts > 0);
        req.roi_w = roi_w;
        req.roi_h = roi_h;
        req.hud_settle_delay_ms = cfg.hud_settle_delay_ms;
        req.db = db_snapshot;
        req.icon_candidates = BuildHudIconCandidatesSnapshot();
        const bool follow_last_call = last_call_tick && now >= last_call_tick && now - last_call_tick <= 15000 &&
                                      last_call_evidence == hd2::HudRowTimerKind::None &&
                                      !last_call.stratagem_id.empty() && last_call.stratagem_id != "reinforce";
        if (cfg.pin_mission_sectors || follow_last_call) {
            req.read_cooldowns = true;
            req.cooldown_candidates = BuildCooldownCandidatesSnapshot(follow_last_call);
            req.known_hud_slots = std::make_shared<std::unordered_map<std::string, int>>(
                cooldown_tracker.KnownHudSlots());
        }

        if (from_wheel_open) {
            ++hud_scan_attempts;
            fast_settle_retry_pending = false;
        }
        hud_scan_in_flight = true;
        scan_service.SubmitHudScan(std::move(req));
    }

    void ShowUnverifiedCall(HWND game) {
        hd2::StatusBannerState bs{};
        bs.tone = hd2::StatusBannerTone::Warning;
        bs.title = TrW(L"战备尚未核验，已取消呼叫", L"Unverified stratagem · Call cancelled");
        bs.detail = TrW(L"重新打开轮盘，等战备亮起再确认", L"Reopen the wheel and wait for HUD sync.");
        status_banner_is_disruptor_defer = false;
        status_banner.Show(game, bs);
        status_banner_hide_tick = GetTickCount64() + 1500;
        UpdateTimerCadence();
    }

    enum class SelectionResult { Cancel, Unverified, Verified };

    void FinishPendingSelection(const char* reason, SelectionResult result = SelectionResult::Cancel) {
        if (!pending_selection.session) return;
        auto selection = std::move(pending_selection);
        pending_selection = {};
        const uint64_t now = GetTickCount64();
        const bool focused = GetForegroundWindow() == selection.window;
        // The hook can consume Esc/RMB before its cancel message reaches this thread.
        const bool cancelled = !input.ClaimDeferredCall();
        input.SetDisruptorCancelGate(false, false, 0);
        scan_service.SetActiveWheelSession(0);
        pending_hud_refresh = false;
        fast_settle_retry_pending = false;
        hud_scan_attempts = 0;
        uint64_t token = 0;
        if (result == SelectionResult::Verified && focused && !cancelled && now < selection.deadline) {
            token = input.TransferWheelHoldToMacro();
        }
        const auto& item = selection.target;
        if (token) {
            auto job = MakeBaseMacroJob(item.code, item.LocalizedName(cfg.language));
            job.hold_token = token;
            job.open_action = hd2::MacroOpenAction::NoneMenuAlreadyOpen;
            job.wheel_session = selection.session;
            job.selected_tick = selection.selected_tick;
            job.only_in_game = true;
            QueueWheelCall(std::move(job), item, false, false);
        } else {
            input.ReleaseWheelHold();
            if (result == SelectionResult::Verified) reason = "cancelled";
            if (result == SelectionResult::Unverified && focused && !cancelled) ShowUnverifiedCall(selection.window);
        }
        AppendDiskLog("SmartHUD session=" + std::to_string(selection.session) + " id=" + item.stratagem_id +
                      " result=" + reason + " wait=" + std::to_string(now - selection.selected_tick) + "ms");
        UpdateTimerCadence();
    }

    void CheckPendingSelection() {
        if (!pending_selection.session) return;
        if (GetForegroundWindow() != pending_selection.window) {
            FinishPendingSelection("focus-lost");
        } else if (GetTickCount64() >= pending_selection.deadline) {
            FinishPendingSelection("timeout", SelectionResult::Unverified);
        } else if (!hud_scan_in_flight) {
            DispatchHudScanAsync(pending_selection.window, true);
        }
    }

    void FinishHudScanOnMainThread() {
        std::deque<HudScanResponse> resps = scan_service.DrainHudResponses();

        const uint64_t now = GetTickCount64();
        const auto now_tp = std::chrono::steady_clock::now();
        for (auto& resp : resps) {
            if (resp.generation != hud_generation) continue;
            if (resp.is_disruptor_call_capture) {
                if (resp.capture_attempted) {
                    last_hud_capture_tp = resp.capture_start_tp;
                    has_last_hud_capture_tp = true;
                    last_hud_capture_from_wheel = false;
                }
                HandlePendingDisruptorCallResponse(resp, now);
                continue;
            }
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
            // Check raw rows before pin merging or moving the result into the cache.
            using Decision = hd2::PendingHudSelection::Decision;
            const auto pending_decision = pending_selection.Check(resp, now);
            if (pending_decision == Decision::Reject) {
                if (resp.cancelled) FinishPendingSelection("scan-cancelled");
                else if (now >= pending_selection.deadline) FinishPendingSelection("timeout", SelectionResult::Unverified);
                else FinishPendingSelection("unverified", SelectionResult::Unverified);
            }
            if (resp.cancelled) continue;

            const bool current_open = wheel_active && resp.from_wheel_open && resp.wheel_session_id == wheel_session_id;

            const auto min_gap_tp = has_last_hud_capture_tp
                                        ? (last_hud_capture_tp + std::chrono::milliseconds(kMinBitBltGapMs))
                                        : now_tp;
            const auto next_retry_tp = std::max(now_tp + std::chrono::milliseconds(200), min_gap_tp);
            const int max_initial_attempts = (active_items.empty() || resp.rec.hud_sliding_in) ? 3 : 2;
            const int max_total_attempts = max_initial_attempts + kMaxUnverifiedRecoveryScans;
            auto handle_wheel_scan_miss = [&]() {
                hud_verification.Observe(resp);
                if (!current_open) {
                    followup_preview = {};
                    return;
                }
                if (followup_preview.RetryWhileOpening(resp, now - wheel_opened_tick)) {
                    // The two early frames can both precede the first visible arrow.
                    // Check again before a quick release, then once at the end of startup.
                    fast_settle_retry_pending = resp.attempt_num == 2;
                    next_hud_scan_tp = fast_settle_retry_pending
                        ? now_tp + std::chrono::milliseconds(100)
                        : std::max(wheel_opened_tp + std::chrono::milliseconds(hd2::HudFollowupPreview::kSettleMs),
                                   min_gap_tp);
                    return;
                }
                if (hud_scan_attempts < max_initial_attempts) {
                    if (resp.attempt_num == 1 || (resp.attempt_num == 2 && resp.rec.hud_sliding_in)) {
                        fast_settle_retry_pending = true;
                        next_hud_scan_tp = now_tp + std::chrono::milliseconds(
                                                        resp.used_hdr ? kFastSlideRetryWgcMs : kFastSlideRetryGdiMs);
                    } else {
                        fast_settle_retry_pending = false;
                        next_hud_scan_tp = next_retry_tp;
                    }
                } else {
                    fast_settle_retry_pending = false;
                    hud_verification = {};
                    deferred_live_update = false;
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
                        force_render = true;
                        dirty_render = true;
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
                char diag[320];
                std::snprintf(diag, sizeof(diag),
                              "HUD scan [%s] attempt=%d wait=%.1fms items=%zu blobs=%d slide=%d mid=%d dis=%d red=%d wipe=%d dfv=%d icc=%d cap=%.1fms rec=%.1fms p50=%d p90=%d setup=%.1fms warmup=%.1fms",
                              resp.used_hdr ? "wgc_hdr" : "gdi",
                              resp.attempt_num,
                              resp.settle_waited_ms,
                              resp.rec.items.size(),
                              resp.rec.detected_arrow_blobs,
                              resp.rec.hud_sliding_in ? 1 : 0,
                              resp.rec.pre_recognized_mid_slide ? 1 : 0,
                              resp.rec.disruptor_detected ? 1 : 0,
                              resp.rec.red_header_detected ? 1 : 0,
                              resp.rec.wipe_in_progress_detected ? 1 : 0,
                              resp.disruptor_double_frame_verified ? 1 : 0,
                              resp.rec.icon_code_conflict_rows,
                              resp.cap_elapsed_ms,
                              resp.rec.elapsed_ms,
                              resp.rec.p50_lum,
                              resp.rec.p90_lum, resp.cap_setup_ms, resp.warmup_ms);
                AppendDiskLog(diag);
            }

            if (pending_decision == Decision::Retry) {
                if (!resp.HasCallableItems()) hud_verification.Observe(resp);
                fast_settle_retry_pending = true;
                next_hud_scan_tp = now_tp + std::chrono::milliseconds(
                    resp.used_hdr ? kFastSlideRetryWgcMs : kFastSlideRetryGdiMs);
                continue;
            }
            if (pending_decision == Decision::Confirm) FinishPendingSelection("verified", SelectionResult::Verified);

            if (!resp.HasCallableItems()) {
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

            // A late partial scan must not replace the next wheel's preview or grey out its pins.
            if (is_sharp_drop) {
                if (resp.DeferWheelDrop(current_open)) {
                    if (current_open) {
                        if (resp.rec.red_header_detected) followup_preview = {};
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
            followup_preview = {};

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
            for (auto& it : resp.rec.items) {
                // Never cache HUD icons during Cognitive Disruptor mode or fuzzy-repaired guesses.
                if (!in_disruptor && it.db_verified && !it.fuzzy_repaired && !it.icon.Empty()) {
                    const float quality = std::clamp(it.min_arrow_score, 0.0f, 1.0f) * frame_glare_factor;
                    if (loadout_rec.RegisterInGameIcon(it.stratagem_id, it.icon, quality)) {
                        cached_icon_count = loadout_rec.InGameIconCount();
                        added_any_icon = true;
                        EnqueueIconSaveJob(it.stratagem_id, icon_cache_dir / hd2::Utf8ToWide(it.stratagem_id + ".png"), it.icon);
                    }
                }
                if (it.icon.Empty() && it.db_verified && !it.stratagem_id.empty()) {
                    if (const auto* cached = loadout_rec.GetCachedIcon(it.stratagem_id)) {
                        it.icon = *cached;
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
                curtain_icon_feat_cache.clear();
                hud_icon_candidates_dirty = true;
            }

            if (in_disruptor) {
                const bool rotated_vs_prev =
                    !last_disruptor_live_items.empty() &&
                    hd2::DidDisruptorCodesRotate(last_disruptor_live_items, resp.rec.items);
                if (resp.disruptor_wipe_observed && resp.observed_wipe_start_tick > 0 &&
                    (last_disruptor_live_items.empty() || rotated_vs_prev)) {
                    disruptor_phase.ObserveExactWipeStart(resp.observed_wipe_start_tick, now);
                    AppendDiskLog("Disruptor phase locked via live wipe observation");
                } else if (rotated_vs_prev && last_disruptor_scan_tick > 0 &&
                           resp.capture_start_tick > last_disruptor_scan_tick) {
                    disruptor_phase.ObserveWipeTransition(last_disruptor_scan_tick, resp.capture_start_tick);
                }
                last_disruptor_live_items = resp.rec.items;
                last_disruptor_scan_tick = resp.capture_start_tick;
            } else {
                disruptor_phase.Reset();
                last_disruptor_live_items.clear();
                last_disruptor_scan_tick = 0;
            }

            const uint64_t frame_tick = resp.capture_start_tick ? resp.capture_start_tick : now;
            // The unpinned path moves rec.items into the cache. Verify the intact result first.
            hud_verification.Observe(resp);
            if (cfg.pin_mission_sectors && !in_disruptor) {
                // Detect if MergePinnedMissionItems resets the mission pin list (new mission loadout / idle timeout)
                // so cooldown timers and relative HUD slot memory reset in lockstep.
                const size_t prev_pin_count = mission_pinned_items.size();
                std::vector<std::string> prev_non_yellow_pins;
                for (const auto& p : mission_pinned_items) {
                    if (p.color != hd2::StratagemColor::Yellow && !p.stratagem_id.empty()) {
                        prev_non_yellow_pins.push_back(p.stratagem_id);
                    }
                }
                const auto live_items_copy = resp.rec.items;
                cached_hud_items = MergePinnedMissionItems(live_items_copy, now);
                if (mission_pinned_items.size() != prev_pin_count) {
                    hud_icon_candidates_dirty = true;
                }
                if (prev_non_yellow_pins.size() >= 2) {
                    bool any_kept = false;
                    for (const auto& old_id : prev_non_yellow_pins) {
                        if (std::any_of(mission_pinned_items.begin(), mission_pinned_items.end(),
                                        [&](const hd2::WheelItem& p) { return p.stratagem_id == old_id; })) {
                            any_kept = true;
                            break;
                        }
                    }
                    if (!any_kept) {
                        ResetCallHistory();
                        cooldown_tracker.Clear();
                        hud_icon_candidates_dirty = true;
                    }
                }
                cooldown_tracker.OnHudReadyItems(live_items_copy, resp.rec.item_row_cys, resp.rec.grid,
                                                 mission_pinned_items, db, frame_tick);
                cooldown_tracker.ApplyToWheelItems(cached_hud_items, db, now);
            } else if (cfg.pin_mission_sectors && in_disruptor && !mission_pinned_items.empty()) {
                // Under Cognitive Disruptor, overlay fresh scrambled codes onto canonical pinned sectors
                // (preserving exact sector clock angles & real names without mutating mission_pinned_items!).
                const auto live_items_copy = resp.rec.items;
                cached_hud_items = hd2::BuildDisruptorPinnedWheelItems(mission_pinned_items, live_items_copy);
                cooldown_tracker.OnHudReadyItems(live_items_copy, resp.rec.item_row_cys, resp.rec.grid,
                                                 mission_pinned_items, db, frame_tick);
                cooldown_tracker.ApplyToWheelItems(cached_hud_items, db, now);
            } else {
                cached_hud_items = std::move(resp.rec.items);
                if (cfg.pin_mission_sectors && in_disruptor) {
                    cooldown_tracker.ApplyToWheelItems(cached_hud_items, db, now);
                }
            }
            cached_hud_tick = now;
            disruptor_state.cached_hud_is_disruptor = in_disruptor;

            if (current_open) {
                // Prevent mid-flick bait-and-switch when sector layout changes while aiming,
                // while still updating cooldown/icons in-place when layout angles are unchanged,
                // and immediately replacing on Cognitive Disruptor transitions or code rotations.
                const bool prev_was_unverified = (wheel_sync_state == hd2::WheelSyncState::Unverified);
                const bool user_already_aiming = !active_items.empty() && (tracker.Evaluate().sector >= 0);
                const bool disruptor_codes_rotated =
                    active_items_are_disruptor && in_disruptor &&
                    hd2::DidDisruptorCodesRotate(active_items, cached_hud_items);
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
                    if (!same_layout) gp_flick = {};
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
                    if (cfg.pin_mission_sectors && !in_disruptor) {
                        hd2::RefreshPendingPinnedCooldowns(active_items, cached_hud_items);
                        cooldown_tracker.ApplyToWheelItems(active_items, db, now);
                    }
                    deferred_live_update = true;
                    wheel_sync_state = hd2::WheelSyncState::UpdatePending;
                    sync_pulse_start_tick = 0;
                    sync_items_changed = true;
                }
                force_render = true;
                dirty_render = true;
                if (in_disruptor) {
                    // Continuously refresh live scrambled codes right after each 2.004s wipe while wheel stays open.
                    pending_hud_refresh = true;
                    fast_settle_retry_pending = false;
                    const uint64_t next_tick = disruptor_phase.NextCleanCaptureTickMs(now);
                    const uint64_t wait_ms = (next_tick > now) ? (next_tick - now) : 350ULL;
                    next_hud_scan_tp = std::max(now_tp + std::chrono::milliseconds(wait_ms), min_gap_tp);
                } else {
                    pending_hud_refresh = false;
                }
            }
        }

        CheckPendingSelection();
        if (wheel_active && pending_hud_refresh && !hud_scan_in_flight &&
            (fast_settle_retry_pending ||
             std::chrono::steady_clock::now() + std::chrono::milliseconds(120) >= next_hud_scan_tp)) {
            HWND fg = nullptr;
            if (IsGameAllowed(&fg)) {
                DispatchHudScanAsync(fg, true);
            }
        }
        if (wheel_active) SyncWheelHoldGuard(now);
        if (wheel_active && dirty_render && !wheel_hidden_for_scan) {
            RenderWheel();
        }
        if (settings_wnd.IsVisible()) {
            PushStatusToUi();
        }
    }

    const CachedCurtainIconFeats& GetOrBuildCurtainIconFeats(const std::string& id) {
        auto cit = curtain_icon_feat_cache.find(id);
        if (cit != curtain_icon_feat_cache.end()) return cit->second;
        CachedCurtainIconFeats built{};
        std::array<const hd2::BgraImage*, 2> imgs{};
        const int n_imgs = loadout_rec.GetIconImages(id, imgs);
        for (int i = 0; i < n_imgs && built.count < 2; ++i) {
            if (imgs[i] && !imgs[i]->Empty() &&
                hd2::HudStratagemRecognizer::BuildCurtainIconFeature16(
                    *imgs[i], 0.0f, 0.0f,
                    static_cast<float>(imgs[i]->width), static_cast<float>(imgs[i]->height),
                    built.feats[static_cast<size_t>(built.count)])) {
                ++built.count;
            }
        }
        return curtain_icon_feat_cache.emplace(id, std::move(built)).first->second;
    }

    std::shared_ptr<const std::vector<hd2::HudIconCandidate>> BuildHudIconCandidatesSnapshot() {
        if (!hud_icon_candidates_dirty && hud_icon_candidates_cache) {
            return hud_icon_candidates_cache;
        }
        auto cands = std::make_shared<std::vector<hd2::HudIconCandidate>>();
        const auto& entries = db.Entries();
        cands->reserve(entries.size());

        const hd2::LoadoutPreset* active_lp = hd2::GetActiveLoadoutPreset(cfg);
        auto is_priority_id = [&](const std::string& id) -> bool {
            if (id.empty()) return false;
            for (const auto& p : mission_pinned_items) {
                if (p.stratagem_id == id) return true;
            }
            for (const auto& lid : cfg.loadout_slots) {
                if (lid == id) return true;
            }
            if (active_lp) {
                for (const auto& lid : active_lp->slots) {
                    if (lid == id) return true;
                }
            }
            static const char* const kUniversalMissionIds[] = {
                "reinforce", "resupply", "sos_beacon", "hellbomb", "seaf_artillery",
                "eagle_rearm", "super_earth_flag", "seismic_probe", "upload_data",
                "prospecting_drill", "hive_breaker_drill", "tectonic_drill",
                "orbital_illumination_flare", "dark_fluid_vessel", "sssd_delivery",
            };
            for (const char* u : kUniversalMissionIds) {
                if (id == u) return true;
            }
            return false;
        };

        const auto& slots_map = cooldown_tracker.KnownHudSlots();
        for (const auto& e : entries) {
            if (e.id.empty()) continue;
            const auto& feats = GetOrBuildCurtainIconFeats(e.id);
            if (feats.count <= 0) continue;
            hd2::HudIconCandidate c{};
            c.stratagem_id = e.id;
            c.name_zh = e.name_zh;
            c.name_en = e.name_en;
            c.canonical_code = e.code;
            c.color = e.color;
            c.is_mission_known = is_priority_id(e.id);
            const auto sit = slots_map.find(e.id);
            if (sit != slots_map.end()) {
                c.has_known_slot = true;
                c.known_slot = sit->second;
            }
            c.feat_count = feats.count;
            c.feats = feats.feats;
            cands->push_back(std::move(c));
        }

        hud_icon_candidates_cache = cands;
        hud_icon_candidates_dirty = false;
        return hud_icon_candidates_cache;
    }

    std::shared_ptr<const std::vector<hd2::HudCooldownCandidate>> BuildCooldownCandidatesSnapshot(bool follow_last_call) {
        auto cands = std::make_shared<std::vector<hd2::HudCooldownCandidate>>();
        const auto& slots_map = cooldown_tracker.KnownHudSlots();

        auto fill_feats = [&](const std::string& id, hd2::HudCooldownCandidate& c) {
            const auto& feats = GetOrBuildCurtainIconFeats(id);
            c.feat_count = feats.count;
            c.feats = feats.feats;
        };

        auto add_candidate = [&](const std::string& id, hd2::StratagemColor color, bool preloaded_only,
                                 bool air_defense_only = false) {
            if (id.empty() || id == "reinforce") return;
            for (const auto& existing : *cands) {
                if (existing.stratagem_id == id) return;
            }
            hd2::HudCooldownCandidate c{};
            c.stratagem_id = id;
            c.color = color;
            c.is_preloaded_only = preloaded_only;
            c.air_defense_only = air_defense_only;
            if (const auto* dbe = db.FindById(id)) {
                c.base_cooldown_sec = hd2::ParseCooldownSeconds(dbe->cooldown);
                if (c.color == hd2::StratagemColor::Unknown) c.color = dbe->color;
            }
            const auto sit = slots_map.find(id);
            if (sit != slots_map.end()) {
                c.has_last_hud_slot = true;
                c.last_hud_slot = sit->second;
            }
            fill_feats(id, c);
            cands->push_back(std::move(c));
        };

        // 1. All currently pinned mission stratagems (primary candidates).
        for (const auto& p : mission_pinned_items) {
            if (!p.db_verified || p.stratagem_id.empty()) continue;
            add_candidate(p.stratagem_id, p.color, false);
        }
        if (follow_last_call) add_candidate(last_call.stratagem_id, hd2::StratagemColor::Unknown, true);
        if (!cfg.pin_mission_sectors) return cands;

        // 2. Preloaded loadout_slots (A/B/C/D) + active F9 preset slots + universal Resupply as
        //    verified-on-sight candidates (only promoted if live HUD shows matching cooldown/inbound icon).
        add_candidate("resupply", hd2::StratagemColor::Yellow, true);
        if (const hd2::LoadoutPreset* active_lp = hd2::GetActiveLoadoutPreset(cfg)) {
            for (const auto& lid : active_lp->slots) {
                if (lid.empty()) continue;
                if (const auto* dbe = db.FindById(lid)) {
                    add_candidate(dbe->id, dbe->color, true);
                }
            }
        }
        for (const auto& lid : cfg.loadout_slots) {
            if (lid.empty()) continue;
            if (const auto* dbe = db.FindById(lid)) {
                add_candidate(dbe->id, dbe->color, true);
            }
        }
        // Free mission aircraft can be blocked before their first ready scan.
        // Keep pinned/loadout candidates above eligible for ordinary timers too.
        for (const auto& entry : db.Entries()) {
            if (hd2::IsAirSupportStratagem(entry.id, entry.color)) {
                add_candidate(entry.id, entry.color, true, true);
            }
        }
        return cands;
    }

    void SyncWheelHoldGuard(uint64_t now) {
        if (wheel_preview_mode || wheel_opened_by_gamepad || cfg.open_key_behavior != hd2::OpenKeyBehavior::Hold) {
            return;
        }
        // Preserve phase-based scheduling for release calls inside an active Disruptor zone.
        const bool phase_controlled = cfg.trigger_mode == hd2::TriggerMode::ReleaseOpenKey &&
            cfg.wheel_source_mode == hd2::WheelSourceMode::DynamicHud && cfg.disruptor_auto_defer_call &&
            !cfg.hud_always_visible_poll && (active_items_are_disruptor || disruptor_state.IsStickyActive(now));
        const bool should_arm = !phase_controlled || disruptor_phase.ShouldArmDeferHoldGuard(
            now, last_disruptor_scan_tick, wheel_sync_state == hd2::WheelSyncState::Scanning,
            wheel_opened_tick, cfg.post_open_delay_ms);
        input.SetWheelHoldGuard(should_arm);
    }

    void CancelPendingDisruptorCall(bool hide_banner = true,
                                    bool user_cancelled = false,
                                    bool close_toggle_menu = true) {
        input.SetDisruptorCancelGate(false, false, 0);
        if (!pending_disruptor_call.active) return;
        const bool was_toggle_open = pending_disruptor_call.toggle_menu_opened_by_us;
        pending_disruptor_call = {};
        scan_service.SetActiveDisruptorCall(0);
        input.ReleaseWheelHold();
        if (close_toggle_menu && was_toggle_open && hd2::InputEngine::IsForegroundHelldivers2()) {
            hd2::MacroJob close_job = MakeBaseMacroJob({}, "DisruptorDeferCancelClose");
            close_job.open_action = hd2::MacroOpenAction::TapToggleOpenKey;
            close_job.pre_open_delay_ms = 0;
            close_job.post_open_delay_ms = 0;
            input.EnqueueMacro(std::move(close_job));
        }
        if (hide_banner && status_banner_is_disruptor_defer) {
            status_banner_is_disruptor_defer = false;
            status_banner_hide_tick = 0;
            status_banner.Hide();
        }
        if (user_cancelled) {
            AppendDiskLog("Pending Disruptor post-wipe call cancelled by user");
        }
        UpdateTimerCadence();
    }

    void ShowDisruptorCallDeferredBanner(HWND fg_wnd, const std::string& strat_name, bool allow_rmb_cancel) {
        hd2::StatusBannerState bs{};
        bs.tone = hd2::StatusBannerTone::Active;
        bs.title = TrW(L"⚡ 干扰换码中 · 稍候自动呼叫", L"⚡ Disruptor Scrambling · Auto-Firing");
        bs.detail = hd2::Utf8ToWide(strat_name.empty() ? std::string(Tr("目标战备", "Stratagem")) : strat_name);
        if (allow_rmb_cancel) {
            bs.cancel_hint = TrW(L"右键 / Esc 秒取消", L"RMB / Esc to cancel");
        } else {
            bs.cancel_hint = TrW(L"Esc / 呼出键取消", L"Esc / Open key to cancel");
        }
        status_banner_is_disruptor_defer = true;
        status_banner.Show(fg_wnd, bs);
        status_banner_hide_tick = GetTickCount64() + 1800u;
        UpdateTimerCadence();
    }

    void ShowDisruptorHotkeyBlockedBanner(HWND fg_wnd, const std::string& strat_name) {
        status_banner_is_disruptor_defer = false;
        hd2::StatusBannerState bs{};
        bs.tone = hd2::StatusBannerTone::Warning;
        bs.title = TrW(L"⚡ 认知干扰中 · 已拦截固定快捷键", L"⚡ Cognitive Disruptor · Static Hotkey Blocked");
        if (IsEn()) {
            bs.detail = hd2::Utf8ToWide(
                (strat_name.empty() ? "Stratagem code" : strat_name) +
                " is scrambled; open the wheel for live codes.");
        } else {
            bs.detail = hd2::Utf8ToWide(
                (strat_name.empty() ? "战备指令" : strat_name) +
                " 已被干扰塔乱码，请打开轮盘查看并呼叫实时码。");
        }
        status_banner.Show(fg_wnd, bs);
        status_banner_hide_tick = GetTickCount64() + 2200u;
        UpdateTimerCadence();
    }

    void ShowDisruptorCallAbortedBanner(HWND fg_wnd, const std::string& strat_name) {
        status_banner_is_disruptor_defer = false;
        hd2::StatusBannerState bs{};
        bs.tone = hd2::StatusBannerTone::Warning;
        bs.title = TrW(L"⚡ 干扰码刚刷新 · 未捕获新码", L"⚡ Disruptor Scrambled · Capture Missed");
        if (IsEn()) {
            bs.detail = hd2::Utf8ToWide(
                (strat_name.empty() ? "Stratagem" : strat_name) +
                " could not be verified post-wipe; reopen wheel to call safely.");
        } else {
            bs.detail = hd2::Utf8ToWide(
                (strat_name.empty() ? "该战备" : strat_name) +
                " 刷新后未捕获到有效新码，已拦截旧码以防误呼。");
        }
        status_banner.Show(fg_wnd, bs);
        status_banner_hide_tick = GetTickCount64() + 1800u;
        UpdateTimerCadence();
    }

    bool TryFindFreshDisruptorLiveCode(const std::string& stratagem_id,
                                       uint64_t now,
                                       std::vector<hd2::Direction>& out_code) const {
        if (stratagem_id.empty() || last_disruptor_live_items.empty() || last_disruptor_scan_tick == 0 ||
            hud_verification.captured_tick != last_disruptor_scan_tick) {
            return false;
        }
        if (now < last_disruptor_scan_tick || (now - last_disruptor_scan_tick) > 1450ULL) {
            return false;
        }
        if (disruptor_phase.IsInWipeWindow(now)) {
            return false;
        }
        if (disruptor_phase.IsPhaseFresh(now)) {
            const uint64_t last_w = disruptor_phase.LastWipeTickMs(now);
            if (last_disruptor_scan_tick < last_w + hd2::DisruptorPhaseTracker::kWipeDurationMs) {
                return false;
            }
            const uint64_t need_lead =
                static_cast<uint64_t>(std::max(0, cfg.post_open_delay_ms)) +
                hd2::DisruptorPhaseTracker::kReopenExtraLeadMs;
            if (disruptor_phase.TimeUntilNextWipeMs(now) <= need_lead) {
                return false;
            }
        }
        for (const auto& it : last_disruptor_live_items) {
            if (!it.unknown_new && !it.on_cooldown && it.stratagem_id == stratagem_id && !it.code.empty()) {
                out_code = it.code;
                return true;
            }
        }
        return false;
    }

    void DispatchPendingDisruptorCallCapture(HWND fg_wnd, uint64_t wait_until_capture_ms) {
        if (!pending_disruptor_call.active) return;
        if (!db_snapshot) RefreshDbSnapshot();
        float roi_w = 0.26f;
        float roi_h = 0.66f;
        ComputeAdaptiveHudRoi(fg_wnd, roi_w, roi_h);

        const uint64_t now = GetTickCount64();
        const auto now_tp = std::chrono::steady_clock::now();
        const uint64_t delay_ms = (wait_until_capture_ms > now) ? (wait_until_capture_ms - now) : 0ULL;

        HudScanRequest req{};
        req.generation = hud_generation;
        req.wheel_session_id = 0;
        req.is_disruptor_call_capture = true;
        req.disruptor_call_id = pending_disruptor_call.call_id;
        req.capture_not_before = now_tp + std::chrono::milliseconds(delay_ms);
        req.fg_wnd = fg_wnd;
        req.backend = EffectiveCaptureBackend();
        req.from_wheel_open = false;
        req.only_in_game = cfg.only_in_game;
        req.save_debug_capture = cfg.debug_save_hud_captures;
        req.force_disruptor_mode = true;
        req.verify_disruptor_stable = true;
        req.roi_w = roi_w;
        req.roi_h = roi_h;
        req.hud_settle_delay_ms = cfg.hud_settle_delay_ms;
        req.db = db_snapshot;
        req.icon_candidates = BuildHudIconCandidatesSnapshot();

        scan_service.SetActiveDisruptorCall(pending_disruptor_call.call_id);
        scan_service.SubmitHudScan(std::move(req));
    }

    void HandlePendingDisruptorCallResponse(HudScanResponse& resp, uint64_t now) {
        if (!pending_disruptor_call.active || resp.disruptor_call_id != pending_disruptor_call.call_id) {
            return;
        }
        if (resp.cancelled) {
            CancelPendingDisruptorCall();
            return;
        }
        const PendingDisruptorCall call = pending_disruptor_call;
        pending_disruptor_call = {};
        scan_service.SetActiveDisruptorCall(0);
        input.SetDisruptorCancelGate(false, false, 0);
        if (status_banner_is_disruptor_defer) {
            status_banner_is_disruptor_defer = false;
            status_banner_hide_tick = 0;
            status_banner.Hide();
        }

        auto cleanup_held_menu = [&](bool game_still_fg) {
            input.ReleaseWheelHold();
            if (call.toggle_menu_opened_by_us && game_still_fg) {
                hd2::MacroJob close_job = MakeBaseMacroJob({}, "DisruptorDeferAbortClose");
                close_job.open_action = hd2::MacroOpenAction::TapToggleOpenKey;
                close_job.pre_open_delay_ms = 0;
                close_job.post_open_delay_ms = 0;
                input.EnqueueMacro(std::move(close_job));
            }
            UpdateTimerCadence();
        };

        HWND fg = nullptr;
        if (!IsGameAllowed(&fg)) {
            cleanup_held_menu(false);
            return;
        }

        const std::string call_label =
            IsEn() ? (!call.name_en.empty() ? call.name_en : call.display_name)
                   : (!call.name_zh.empty() ? call.name_zh : call.display_name);

        hud_verification.Observe(resp);
        if (!resp.HasCallableItems()) {
            cleanup_held_menu(true);
            AppendDiskLog("Pending Disruptor post-wipe capture lacked stable codes; call cancelled");
            ShowDisruptorCallAbortedBanner(fg, call_label);
            return;
        }

        const bool in_disruptor = resp.rec.disruptor_detected;
        disruptor_state.UpdateFromScan(now, resp.rec.auto_disruptor_detected, in_disruptor);
        if (in_disruptor) {
            const bool rotated_vs_prev =
                !last_disruptor_live_items.empty() &&
                hd2::DidDisruptorCodesRotate(last_disruptor_live_items, resp.rec.items);
            if (resp.disruptor_wipe_observed && resp.observed_wipe_start_tick > 0 &&
                (last_disruptor_live_items.empty() || rotated_vs_prev)) {
                disruptor_phase.ObserveExactWipeStart(resp.observed_wipe_start_tick, now);
            } else if (rotated_vs_prev && last_disruptor_scan_tick > 0 &&
                       resp.capture_start_tick > last_disruptor_scan_tick) {
                disruptor_phase.ObserveWipeTransition(last_disruptor_scan_tick, resp.capture_start_tick);
            }
            last_disruptor_live_items = resp.rec.items;
            last_disruptor_scan_tick = resp.capture_start_tick;
        } else {
            disruptor_phase.Reset();
            last_disruptor_live_items.clear();
            last_disruptor_scan_tick = 0;
        }

        if (cfg.pin_mission_sectors && in_disruptor && !mission_pinned_items.empty()) {
            cached_hud_items = hd2::BuildDisruptorPinnedWheelItems(mission_pinned_items, resp.rec.items);
            cooldown_tracker.ApplyToWheelItems(cached_hud_items, db, now);
        } else {
            cached_hud_items = resp.rec.items;
        }
        cached_hud_tick = now;
        disruptor_state.cached_hud_is_disruptor = in_disruptor;

        const hd2::WheelItem* matched = nullptr;
        if (!call.stratagem_id.empty() && !call.allow_index_fallback) {
            for (const auto& it : resp.rec.items) {
                if (!it.unknown_new && !it.on_cooldown && it.stratagem_id == call.stratagem_id && !it.code.empty()) {
                    matched = &it;
                    break;
                }
            }
        } else if (call.allow_index_fallback && call.fallback_index >= 0 &&
                   static_cast<size_t>(call.fallback_index) < resp.rec.items.size() &&
                   resp.rec.items.size() == call.expected_live_count) {
            const auto& cand = resp.rec.items[static_cast<size_t>(call.fallback_index)];
            if (!cand.on_cooldown && !cand.code.empty() &&
                (call.color == hd2::StratagemColor::Unknown || cand.color == call.color)) {
                matched = &cand;
            }
        }

        if (!matched) {
            cleanup_held_menu(true);
            AppendDiskLog("Pending Disruptor post-wipe call could not match target stratagem -> aborted safely");
            ShowDisruptorCallAbortedBanner(fg, call_label);
            return;
        }

        const std::string chosen_name = matched->LocalizedName(cfg.language);
        hd2::MacroJob job = MakeBaseMacroJob(matched->code, chosen_name);
        job.pre_open_delay_ms = 0;

        job.wheel_session = call.wheel_session;
        const bool click_confirm = !call.was_gamepad && !call.triggered_by_release_or_2nd_tap;
        if (call.holding_menu_open || (click_confirm && cfg.open_key_behavior == hd2::OpenKeyBehavior::Hold)) {
            job.hold_token = input.TransferWheelHoldToMacro();
        }
        const bool toggle = cfg.open_key_behavior == hd2::OpenKeyBehavior::Toggle;
        if (job.hold_token || call.toggle_menu_opened_by_us || (click_confirm && toggle)) {
            job.open_action = hd2::MacroOpenAction::NoneMenuAlreadyOpen;
        } else {
            job.open_action = toggle ? hd2::MacroOpenAction::TapToggleOpenKey
                                     : hd2::MacroOpenAction::HoldOpenKeyDuring;
        }

        QueueStratagem(std::move(job), matched->unknown_new ? "" : matched->stratagem_id,
                       matched->name_zh.empty() ? call.name_zh : matched->name_zh,
                       matched->name_en.empty() ? call.name_en : matched->name_en, in_disruptor);
        UpdateTimerCadence();
        AddLog(std::string(Tr("干扰相位同步呼叫: ", "Disruptor phase-synced call: ")) +
               chosen_name + " [" + hd2::CodeToString(matched->code) + "]");
        if (settings_wnd.IsVisible()) PushStatusToUi();
    }

    void FinishHudCooldownScanOnMainThread() {
        std::deque<hd2::HudCooldownScanResponse> resps = scan_service.DrainCooldownResponses();
        const uint64_t now = GetTickCount64();
        if (cfg.wheel_source_mode != hd2::WheelSourceMode::DynamicHud) {
            return;
        }
        const bool in_disruptor = disruptor_state.IsStickyActive(now) ||
                                  disruptor_state.cached_hud_is_disruptor;

        bool any_changed = false;
        bool layout_changed = false;
        for (const auto& cd_resp : resps) {
            if (cd_resp.generation != hud_generation) continue;
            if (!cd_resp.result.ok || cd_resp.result.rows.empty()) continue;
            if (followup_preview.verified_tick && cd_resp.from_wheel_open && cd_resp.wheel_session_id == wheel_session_id) {
                followup_preview.ObserveStatus(cd_resp.result.rows, last_call.stratagem_id);
            }
            if (last_call_evidence == hd2::HudRowTimerKind::None) {
                for (const auto& row : cd_resp.result.rows) {
                    if (!hd2::IsRecentCallObservation(row, last_call.stratagem_id, last_call_tick,
                                                       cd_resp.capture_start_tick)) continue;
                    last_call_evidence = row.kind;
                    AppendDiskLog("MacroHUD call=" + std::to_string(last_call.call_id) + " id=" +
                                  last_call.stratagem_id + " observed=" +
                                  (row.kind == hd2::HudRowTimerKind::Cooldown ? "cooldown" : "inbound"));
                    if (settings_wnd.IsVisible()) PushStatusToUi();
                    break;
                }
            }
            if (!cfg.pin_mission_sectors) continue;

            const auto promoted = cooldown_tracker.OnHudCooldownObservations(
                cd_resp.result.rows, db, cd_resp.capture_start_tick, now);

            int matched_cnt = 0;
            bool confirmed_aa = false;
            for (const auto& r : cd_resp.result.rows) {
                if (r.matched_stratagem_id.empty()) continue;
                const auto* entry = cooldown_tracker.FindEntry(r.matched_stratagem_id);
                if (!entry || entry->kind == hd2::CooldownStateKind::Ready ||
                    entry->last_calibrated_tick_ms > cd_resp.capture_start_tick) continue;
                ++matched_cnt;
                // Phase 2 can confirm an unavailable row even when no ready arrows were visible.
                if (r.kind != hd2::HudRowTimerKind::None) {
                    if (r.kind == hd2::HudRowTimerKind::AirDefenseBlocked) confirmed_aa = true;
                    auto mark_cd = [&](std::vector<hd2::WheelItem>& vec) {
                        for (auto& it : vec) {
                            if (it.stratagem_id == r.matched_stratagem_id && !hd2::IsCooldownExemptStratagem(it)) {
                                it.on_cooldown = true;
                            }
                        }
                    };
                    mark_cd(mission_pinned_items);
                    mark_cd(cached_hud_items);
                    if (wheel_active && !wheel_preview_mode) {
                        mark_cd(active_items);
                    }
                }
            }
            if (matched_cnt > 0) {
                any_changed = true;
                char diag[224];
                std::snprintf(diag, sizeof(diag),
                              "HUD cooldown phase2: rows=%zu matched=%d promoted=%zu dis=%d rec=%.2fms",
                              cd_resp.result.rows.size(), matched_cnt, promoted.size(),
                              in_disruptor ? 1 : 0, cd_resp.result.elapsed_ms);
                AppendDiskLog(diag);
            }

            // No MM:SS expiry is available for AA. Recheck while this wheel is held
            // and let the usual phase-1 ready arrows unlock the same sectors.
            if (confirmed_aa && wheel_active && !wheel_preview_mode && !in_disruptor &&
                cd_resp.from_wheel_open && cd_resp.wheel_session_id == wheel_session_id &&
                !pending_hud_refresh && !hud_scan_in_flight) {
                pending_hud_refresh = true;
                fast_settle_retry_pending = false;
                next_hud_scan_tp = std::chrono::steady_clock::now() + std::chrono::seconds(1);
            }

            // Promote verified preloads and blocked mission aircraft into the pinned layout.
            for (const auto& promo_id : promoted) {
                if (mission_pinned_items.size() >= 12) break;
                const bool exists = std::any_of(
                    mission_pinned_items.begin(), mission_pinned_items.end(),
                    [&](const hd2::WheelItem& p) { return p.stratagem_id == promo_id; });
                if (exists) continue;
                const auto* dbe = db.FindById(promo_id);
                if (!dbe || dbe->code.empty()) continue;

                hd2::WheelItem item{};
                item.stratagem_id = dbe->id;
                item.name_zh = dbe->name_zh;
                item.name_en = dbe->name_en;
                item.display_name = dbe->DisplayName(cfg.language);
                item.code = dbe->code;
                item.color = dbe->color;
                item.db_verified = true;
                item.on_cooldown = true;
                if (const auto* cached_ic = loadout_rec.GetCachedIcon(dbe->id)) {
                    item.icon = *cached_ic;
                }
                if (!hd2::IsPinnableMissionStratagem(item)) continue;

                if (promo_id == "resupply") {
                    // Keep Resupply near top (right after Reinforce if present).
                    auto ins = mission_pinned_items.begin();
                    if (ins != mission_pinned_items.end() && ins->stratagem_id == "reinforce") ++ins;
                    mission_pinned_items.insert(ins, item);
                } else {
                    mission_pinned_items.push_back(item);
                }
                mission_pinned_tick = now;
                hud_icon_candidates_dirty = true;

                // Keep cached_hud_items aligned (pinned items first, dynamic contextual yellows after).
                const bool in_cache = std::any_of(
                    cached_hud_items.begin(), cached_hud_items.end(),
                    [&](const hd2::WheelItem& x) { return x.stratagem_id == promo_id; });
                if (!in_cache) {
                    if (in_disruptor) {
                        item.db_verified = false;
                        item.scrambled_live = true;
                    }
                    if (promo_id == "resupply") {
                        auto ins = cached_hud_items.begin();
                        if (ins != cached_hud_items.end() && ins->stratagem_id == "reinforce") ++ins;
                        cached_hud_items.insert(ins, std::move(item));
                    } else {
                        // Keep the same order as the next scan when a contextual
                        // yellow command (e.g. Rearm) follows the pinned block.
                        const size_t index = std::min(mission_pinned_items.size() - 1, cached_hud_items.size());
                        cached_hud_items.insert(cached_hud_items.begin() + index, std::move(item));
                    }
                    cached_hud_tick = now;
                }
                layout_changed = true;
                any_changed = true;
            }
        }

        if (!any_changed) return;

        cooldown_tracker.ApplyToWheelItems(cached_hud_items, db, now);

        if (wheel_active && !wheel_preview_mode) {
            if (layout_changed && hud_verification.VerifiedFor(wheel_session_id)) {
                const bool user_already_aiming = !active_items.empty() && (tracker.Evaluate().sector >= 0);
                if (!user_already_aiming) {
                    gp_flick = {};
                    active_items = cached_hud_items;
                    tracker.Configure(static_cast<int>(active_items.size()),
                                      cfg.wheel_deadzone_px, cfg.wheel_max_radius_px);
                } else {
                    cooldown_tracker.ApplyToWheelItems(active_items, db, now);
                    deferred_live_update = true;
                    wheel_sync_state = hd2::WheelSyncState::UpdatePending;
                }
            } else {
                cooldown_tracker.ApplyToWheelItems(active_items, db, now);
            }
            force_render = true;
            dirty_render = true;
            if (!wheel_hidden_for_scan) {
                RenderWheel();
            }
        }
        if (settings_wnd.IsVisible()) PushStatusToUi();
    }

    void ResetCallHistory() {
        last_call = {};
        last_call.call_id = next_call_id; // Discard late completions from the previous mission/profile.
        last_call_tick = 0;
        last_call_evidence = hd2::HudRowTimerKind::None;
    }

    void ResetMissionPins() {
        FinishPendingSelection("reset");
        if (wheel_active && !wheel_preview_mode) CloseWheel(false, false);
        CancelPendingDisruptorCall();
        // Both phases of an older scan may still be queued on the main thread.
        ++hud_generation;
        hud_scan_in_flight = false;
        loadout_scan_in_flight = false;
        hud_verification = {};
        mission_pinned_items.clear();
        mission_pinned_tick = 0;
        cooldown_tracker.Clear();
        hud_icon_candidates_dirty = true;
    }

    void ClearMissionHudCache() {
        ResetCallHistory();
        ResetMissionPins();
        cached_hud_items.clear();
        cached_hud_tick = 0;
        last_capture_ms = 0;
        last_hud_ms = 0;
        disruptor_state.cached_hud_is_disruptor = false;
        disruptor_state.active_until_tick = 0;
        disruptor_phase.Reset();
        last_disruptor_live_items.clear();
        last_disruptor_scan_tick = 0;
        bg_poll_drop_streak = 0;
        scan_service.RequestResetGridHint();
    }

    void ApplyDeferredLiveUpdateIfCentered(uint64_t now) {
        if (!wheel_active || wheel_preview_mode || !deferred_live_update) return;
        if (!hud_verification.VerifiedFor(wheel_session_id)) return;
        if (tracker.Evaluate().sector >= 0) return;
        if (cached_hud_items.empty()) {
            deferred_live_update = false;
            return;
        }
        active_items = cached_hud_items;
        active_items_are_disruptor = disruptor_state.cached_hud_is_disruptor;
        if (cfg.wheel_source_mode == hd2::WheelSourceMode::DynamicHud && cfg.pin_mission_sectors) {
            cooldown_tracker.ApplyToWheelItems(active_items, db, now);
        }
        tracker.Configure(static_cast<int>(active_items.size()),
                          cfg.wheel_deadzone_px, cfg.wheel_max_radius_px);
        gp_flick = {};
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
        auto merged = hd2::MergePinnedMissionWheelItems(mission_pinned_items, mission_pinned_tick, live_items, now);
        for (size_t i = 0; i < mission_pinned_items.size(); ++i) {
            if (mission_pinned_items[i].icon.Empty()) {
                if (const auto* cached = loadout_rec.GetCachedIcon(mission_pinned_items[i].stratagem_id)) {
                    mission_pinned_items[i].icon = *cached;
                    if (i < merged.size()) merged[i].icon = *cached;
                }
            }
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

    void QueueStratagem(hd2::MacroJob job, std::string id, std::string zh, std::string en, bool scrambled) {
        job.call_id = ++next_call_id;
        job.stratagem_id = std::move(id);
        job.name_zh = std::move(zh);
        job.name_en = std::move(en);
        job.scrambled = scrambled;
        input.EnqueueMacro(std::move(job));
    }

    void QueueWheelCall(hd2::MacroJob job, const hd2::WheelItem& item, bool gamepad_call, bool scrambled) {
        const auto prefix = gamepad_call ? Tr("手柄轮盘呼叫: ", "Gamepad wheel call: ") : Tr("轮盘呼叫: ", "Wheel call: ");
        const auto message = prefix + job.label + " [" + hd2::CodeToString(item.code) + "]";
        QueueStratagem(std::move(job), item.unknown_new ? "" : item.stratagem_id,
                       item.name_zh.empty() ? item.display_name : item.name_zh,
                       item.name_en.empty() ? item.display_name : item.name_en, scrambled);
        AddLog(message);
        if (settings_wnd.IsVisible()) PushStatusToUi();
    }

    void CommitSentCall(const hd2::MacroResult& result) {
        if (!result.CanCommitAfter(last_call.call_id)) return;
        last_call = result.job;
        last_call_tick = result.finished_tick;
        last_call_evidence = hd2::HudRowTimerKind::None;
        cooldown_tracker.OnStratagemCalled(last_call.stratagem_id, last_call_tick);
        if (last_call.scrambled) disruptor_phase.MarkInputFreezeOccurred();
        if (settings_wnd.IsVisible()) PushStatusToUi();
    }

    void FinishLoadoutScanOnMainThread() {
        std::deque<LoadoutScanResponse> resps = scan_service.DrainLoadoutResponses();
        for (auto& lresp : resps) {
            if (lresp.generation != hud_generation) continue;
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
        if (wheel_active || loadout_picker_active) {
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

        const UINT desired_ms = (wheel_active || wheel_preview_mode || crosshair_preview_mode ||
                                 pending_disruptor_call.active || pending_selection.session)
                                    ? 16u
                                    : ((last_game_fg || loadout_picker_active || status_banner_hide_tick != 0) ? 200u : 1000u);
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
        gp_aim_lt_held = false;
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

    void ResetProfileRuntime() {
        ResetCallHistory();
        ResetMissionPins();
        StripCooldownPlaceholdersFromCache();
        if (cfg.wheel_source_mode != hd2::WheelSourceMode::DynamicHud) RequestWorkerReleaseCaptureSession();
    }

    void SwitchProfileAndApply(const std::string& profile_id) {
        if (cfg.active_profile_id == profile_id || !hd2::SwitchActiveProfile(cfg, profile_id)) return;
        ResetProfileRuntime();
        aim_rmb_held = false;
        aim_mmb_suppressed = false;
        gp_aim_lt_held = false;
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

    void FinishIconSavedOnMainThread() {
        const std::vector<std::string> ids = scan_service.DrainSavedIconIds();
        if (ids.empty()) return;
        ++ui_icon_version;
        if (!settings_wnd.IsVisible()) return;
        nlohmann::json icon_map = nlohmann::json::object();
        for (const auto& id : ids) {
            icon_map[id] = IconSourceForId(id);
        }
        settings_wnd.PostJsonToUi(nlohmann::json{
            {"type", "icons_updated"},
            {"icon_version", ui_icon_version},
            {"icon_map", std::move(icon_map)},
        }.dump());
    }

    void FinishDebugSaveOnMainThread() {
        std::deque<DebugSaveDoneEvent> events = scan_service.DrainDebugSaveEvents();
        for (const auto& ev : events) {
            debug_capture_count = ev.total_debug_files;
            if (ev.auto_equip) continue;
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

    int ClearDebugCaptures() {
        return scan_service.ClearDebugCaptures(debug_capture_count);
    }

    void UpdateGamepadPolling() {
        const bool active_for_game = !cfg.only_in_game || last_game_fg;
        gamepad.SetPollingActive(active_for_game, wheel_active && !wheel_preview_mode, settings_wnd.IsVisible());
    }

    void OpenWheel(bool by_gamepad = false) {
        FinishPendingSelection("reopened");
        if (auto_equip_busy.load(std::memory_order_acquire)) return;
        if (loadout_picker_active) CloseLoadoutPicker();
        CancelPendingDisruptorCall(/*hide_banner=*/true, /*user_cancelled=*/pending_disruptor_call.active,
                                   /*close_toggle_menu=*/false);
        HWND fg = nullptr;
        if (!IsGameAllowed(&fg)) return;

        wheel_preview_mode = false;
        wheel_active = true;
        wheel_opened_by_gamepad = by_gamepad;
        gp_flick = {};
        wheel_hidden_for_scan = false;
        ++wheel_session_id;
        scan_service.SetActiveWheelSession(wheel_session_id);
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
            if (cache_fresh && cfg.hud_cache_policy == hd2::HudCachePolicy::Smart &&
                !active_items_are_disruptor && !disruptor_state.IsStickyActive(wheel_opened_tick) &&
                !last_call.scrambled && !last_call.stratagem_id.empty() &&
                hd2::HudFollowupPreview::IsImmediateReopen(last_call.wheel_session, last_call_tick,
                                                          wheel_session_id, wheel_opened_tick)) {
                followup_preview.verified_tick = hud_verification.captured_tick;
            }
            wheel_sync_state = hd2::WheelSyncState::Scanning;
            sync_pulse_start_tick = 0;
            sync_items_changed = false;
            deferred_live_update = false;
            pending_hud_refresh = true;
            fast_settle_retry_pending = false;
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
            fast_settle_retry_pending = false;
            hud_scan_attempts = 0;
        }

        SyncWheelHoldGuard(wheel_opened_tick);
        // Hide crosshair while wheel is open so it never overlaps the center hub.
        crosshair.ClearToTransparent();

        const bool was_shown = overlay.IsWindowShown();
        if (cfg.wheel_source_mode == hd2::WheelSourceMode::DynamicHud && cfg.pin_mission_sectors) {
            cooldown_tracker.ApplyToWheelItems(active_items, db, wheel_opened_tick);
            last_cd_render_sec_bucket = wheel_opened_tick / 1000ULL;
        }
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
        if (was_gamepad && commit && math.sector < 0) {
            math.sector = gp_flick.ReleaseSector(now);
        }
        const bool has_selection = commit && !was_preview && math.sector >= 0 &&
                                   math.sector < static_cast<int>(active_items.size());
        hd2::WheelItem chosen{};
        if (has_selection) chosen = active_items[math.sector];
        const bool valid_sel = has_selection && !hd2::IsWheelItemBlockedByCooldown(chosen);
        const bool was_disruptor_wheel = active_items_are_disruptor;
        const bool was_scanning_before_close = (wheel_sync_state == hd2::WheelSyncState::Scanning);
        const bool verified_this_open = hud_verification.VerifiedFor(closed_session);
        const bool had_swallowed_open_up = input.HasHeldOpenKey();
        const size_t active_count_before_close = active_items.size();

        HWND game_fg_hwnd = nullptr;
        const bool game_fg = hd2::InputEngine::IsForegroundHelldivers2(&game_fg_hwnd);
        const bool is_disruptor_call = was_disruptor_wheel || chosen.scrambled_live ||
            (cfg.wheel_source_mode == hd2::WheelSourceMode::DynamicHud && disruptor_state.IsStickyActive(now));
        const bool check_live = game_fg && !was_gamepad && cfg.open_key_behavior == hd2::OpenKeyBehavior::Hold &&
            (had_swallowed_open_up || !triggered_by_release_or_2nd_tap) && was_scanning_before_close &&
            !verified_this_open && !is_disruptor_call && cfg.hud_cache_policy == hd2::HudCachePolicy::Smart &&
            !cfg.hud_always_visible_poll;
        const bool use_followup = !hud_verification.captured_tick &&
                                  followup_preview.CanUseFor(chosen, last_call.stratagem_id, held_ms, check_live);
        const uint64_t verified_tick = use_followup ? followup_preview.verified_tick : hud_verification.captured_tick;
        const bool fire = valid_sel && hd2::CanCommitWheelItem(
            cfg.hud_cache_policy, wheel_sync_state, chosen, cached_hud_items, verified_tick, now,
            verified_this_open);
        const bool blocked_cache = valid_sel && !chosen.code.empty() && !fire;
        const bool wait_for_hud = fire && check_live;
        if (!fire || was_gamepad || cfg.open_key_behavior != hd2::OpenKeyBehavior::Hold) {
            input.ReleaseWheelHold();
        }
        wheel_active = false;
        if (wait_for_hud) {
            // Keep the in-flight scan and Ctrl ownership. Only the visual wheel closes.
            const auto deadline = hd2::PendingHudSelection::Deadline(wheel_opened_tick, now, cfg.hud_settle_delay_ms);
            pending_selection = {closed_session, now, deadline, game_fg_hwnd, chosen};
            input.SetDisruptorCancelGate(true, cfg.trigger_mode != hd2::TriggerMode::MouseRight, deadline - now);
            fast_settle_retry_pending = true;
            next_hud_scan_tp = std::max(wheel_opened_tp + std::chrono::milliseconds(cfg.hud_settle_delay_ms),
                                        std::chrono::steady_clock::now());
        } else {
            scan_service.SetActiveWheelSession(0);
            fast_settle_retry_pending = false;
            hud_scan_attempts = 0;
        }
        wheel_preview_mode = false;
        wheel_opened_by_gamepad = false;
        active_items_are_disruptor = false;
        wheel_sync_state = hd2::WheelSyncState::StaticReady;
        sync_pulse_start_tick = 0;
        sync_items_changed = false;
        deferred_live_update = false;
        gp_flick = {};
        wheel_hidden_for_scan = false;
        pending_hud_refresh = wait_for_hud;
        followup_preview = {};
        dirty_render = false;
        force_render = false;
        input.SetWheelConfirmGate(false, hd2::TriggerMode::ReleaseOpenKey, 0, 0);

        // Keep WS_VISIBLE transparent standby while helldivers2.exe stays foreground so
        // releasing/re-pressing Ctrl never triggers SW_HIDE<->SW_SHOW DWM/MPO plane switches.
        const bool keep_standby = !was_preview && game_fg;
        if (keep_standby) {
            overlay.ClearToTransparent();
        } else {
            overlay.Hide();
        }
        SyncCrosshairOverlay(game_fg_hwnd, game_fg);
        UpdateGamepadPolling();
        UpdateTimerCadence();

        if (!was_preview && cfg.enable_file_logging) {
            const char* reason = "selected";
            if (!game_fg && cfg.only_in_game) reason = "focus-lost";
            else if (!commit) reason = triggered_by_release_or_2nd_tap ? "no-confirm" : "cancel";
            else if (active_items.empty()) reason = "no-items";
            else if (math.sector < 0) reason = "deadzone";
            else if (math.sector >= static_cast<int>(active_items.size())) reason = "invalid-sector";
            else if (!valid_sel) reason = "cooldown";
            else if (chosen.code.empty()) reason = "empty-code";
            else if (blocked_cache) reason = "unverified-cache";
            else if (wait_for_hud) reason = use_followup ? "verify-followup" : "verify-cache";
            else if (use_followup) reason = "followup-cache";
            char close_log[256];
            std::snprintf(close_log, sizeof(close_log),
                          "CloseWheel session=%llu src=%s commit=%d held=%llums keep_standby=%d "
                          "sector=%d items=%zu reason=%s deferred_up=%d id=%s",
                          static_cast<unsigned long long>(closed_session), was_gamepad ? "gamepad" : "kbd",
                          fire ? 1 : 0, static_cast<unsigned long long>(held_ms), keep_standby ? 1 : 0,
                          math.sector, active_count_before_close, reason, had_swallowed_open_up ? 1 : 0,
                          chosen.stratagem_id.empty() ? "-" : chosen.stratagem_id.c_str());
            AppendDiskLog(close_log);
        }

        if (wait_for_hud) {
            CheckPendingSelection();
            return;
        }
        if (fire) {
            const bool menu_already_open =
                had_swallowed_open_up || (!was_gamepad && !triggered_by_release_or_2nd_tap);
            const bool reopens_menu = !menu_already_open;
            const int pre_delay = reopens_menu ? cfg.post_open_delay_ms : 0;

            // Smart first-arrow-freeze scheduling under Cognitive Disruptor (opt-out via cfg.disruptor_auto_defer_call):
            // - Fires with 0ms delay whenever active codes are clean and Arrow #1 beats the next wipe.
            // - On the ~15% boundary where a wipe is in-flight/imminent or initial scan isn't done yet,
            //   holds the menu open with 0ms animation (or overlaps pre-open for Toggle/Gamepad) until
            //   the fresh post-wipe code settles, then fires automatically; RMB / Esc / OpenKey cancels instantly.
            if (is_disruptor_call && cfg.disruptor_auto_defer_call && game_fg && game_fg_hwnd) {
                auto timing = disruptor_phase.EvaluateCallTiming(
                    now, last_disruptor_scan_tick, reopens_menu, pre_delay, cfg.post_open_delay_ms);
                if (timing.fire_immediately && was_scanning_before_close &&
                    last_disruptor_scan_tick < wheel_opened_tick &&
                    !disruptor_phase.IsPhaseFresh(now)) {
                    timing.fire_immediately = false;
                    timing.wait_until_capture_ms = now;
                }
                if (!timing.fire_immediately) {
                    uint64_t capture_tick = std::max(now, timing.wait_until_capture_ms);
                    bool needs_preopen = false;
                    uint64_t preopen_tick = 0;
                    if (menu_already_open) {
                        const uint64_t min_settle =
                            cfg.hud_always_visible_poll
                                ? now
                                : (wheel_opened_tick + static_cast<uint64_t>(std::max(0, cfg.hud_settle_delay_ms)));
                        if (capture_tick < min_settle) capture_tick = min_settle;
                    } else if (!cfg.hud_always_visible_poll) {
                        const uint64_t settle_ms = static_cast<uint64_t>(std::max(50, cfg.hud_settle_delay_ms));
                        const uint64_t earliest_preopen =
                            now + static_cast<uint64_t>(std::max(15, cfg.post_open_delay_ms));
                        if (capture_tick >= earliest_preopen + settle_ms) {
                            preopen_tick = capture_tick - settle_ms;
                        } else {
                            preopen_tick = earliest_preopen;
                            capture_tick = preopen_tick + settle_ms;
                        }
                        needs_preopen = true;
                    }

                    PendingDisruptorCall p{};
                    p.active = true;
                    p.call_id = ++next_disruptor_call_id;
                    p.wheel_session = closed_session;
                    p.created_tick = now;
                    p.deadline_tick = std::max(capture_tick + 900ULL, now + 1500ULL);
                    p.was_gamepad = was_gamepad;
                    p.triggered_by_release_or_2nd_tap = triggered_by_release_or_2nd_tap;
                    p.holding_menu_open = had_swallowed_open_up;
                    p.needs_menu_preopen = needs_preopen;
                    p.preopen_tick = preopen_tick;
                    p.stratagem_id = chosen.unknown_new ? std::string() : chosen.stratagem_id;
                    p.name_zh = !chosen.name_zh.empty() ? chosen.name_zh : chosen.display_name;
                    p.name_en = !chosen.name_en.empty() ? chosen.name_en : chosen.display_name;
                    p.display_name = chosen.display_name;
                    p.color = chosen.color;
                    p.allow_index_fallback = chosen.unknown_new || chosen.stratagem_id.empty();
                    p.fallback_index = math.sector;
                    p.expected_live_count = active_count_before_close;
                    pending_disruptor_call = std::move(p);

                    const bool allow_rmb_cancel =
                        was_gamepad || (cfg.trigger_mode != hd2::TriggerMode::MouseRight);
                    input.SetDisruptorCancelGate(true, allow_rmb_cancel, 1800u);
                    ShowDisruptorCallDeferredBanner(
                        game_fg_hwnd, chosen.LocalizedName(cfg.language), allow_rmb_cancel);

                    char defer_log[192];
                    std::snprintf(defer_log, sizeof(defer_log),
                                  "Disruptor call deferred for post-wipe capture (wait=%llums, hold_ext=%d, preopen=%d, id=%s)",
                                  static_cast<unsigned long long>(
                                      (capture_tick > now) ? (capture_tick - now) : 0ULL),
                                  pending_disruptor_call.holding_menu_open ? 1 : 0,
                                  pending_disruptor_call.needs_menu_preopen ? 1 : 0,
                                  pending_disruptor_call.stratagem_id.empty()
                                      ? "<unknown>"
                                      : pending_disruptor_call.stratagem_id.c_str());
                    AppendDiskLog(defer_log);
                    DispatchPendingDisruptorCallCapture(game_fg_hwnd, capture_tick);
                    return;
                }
            }

            const std::string chosen_name = chosen.LocalizedName(cfg.language);
            hd2::MacroJob job = MakeBaseMacroJob(chosen.code, chosen_name);

            job.wheel_session = closed_session;
            job.selected_tick = now;
            const bool kbd_toggle = cfg.open_key_behavior == hd2::OpenKeyBehavior::Toggle;
            const bool active_open_is_toggle =
                was_gamepad ? (cfg.gamepad.open_behavior == hd2::OpenKeyBehavior::Toggle) : kbd_toggle;
            if (!was_gamepad && !kbd_toggle) {
                job.hold_token = input.TransferWheelHoldToMacro();
            }
            if (job.hold_token || (!triggered_by_release_or_2nd_tap && active_open_is_toggle)) {
                job.open_action = hd2::MacroOpenAction::NoneMenuAlreadyOpen;
            } else {
                // Gamepad release/2nd-tap, keyboard toggle tap, or UP already passed through before hook armed.
                job.open_action = kbd_toggle ? hd2::MacroOpenAction::TapToggleOpenKey
                                             : hd2::MacroOpenAction::HoldOpenKeyDuring;
                job.pre_open_delay_ms = triggered_by_release_or_2nd_tap ? cfg.post_open_delay_ms : 0;
            }
            QueueWheelCall(std::move(job), chosen, was_gamepad, is_disruptor_call);
        } else {
            if (blocked_cache && game_fg) ShowUnverifiedCall(game_fg_hwnd);
            if (!was_preview && !was_gamepad && !triggered_by_release_or_2nd_tap &&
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
    }

    bool BlockRecentAirDefenseHotkey(HWND fg, const std::string& id, const std::string& name, uint64_t now) {
        if (cfg.wheel_source_mode != hd2::WheelSourceMode::DynamicHud || !cfg.pin_mission_sectors ||
            !cooldown_tracker.HasFreshAirDefenseBlock(id, now)) return false;
        hd2::StatusBannerState bs{};
        bs.tone = hd2::StatusBannerTone::Warning;
        bs.title = TrW(L"被防空系统阻拦", L"Blocked by enemy anti-air");
        bs.detail = hd2::Utf8ToWide(name);
        status_banner_is_disruptor_defer = false;
        status_banner.Show(fg, bs);
        status_banner_hide_tick = now + 1800u;
        UpdateTimerCadence();
        return true;
    }

    void FireDirectCustomSlot(int slot_idx) {
        if (pending_selection.session || pending_disruptor_call.active) return;
        if (slot_idx < 0 || slot_idx >= 6) return;
        if (wheel_active || loadout_picker_active || auto_equip_busy.load(std::memory_order_acquire)) return;
        HWND fg = nullptr;
        if (!IsGameAllowed(&fg)) return;

        const auto& cs = cfg.custom_slots[slot_idx];
        if (!cs.hotkey_enabled || cs.stratagem_id.empty()) return;
        const auto* e = db.FindById(cs.stratagem_id);
        if (!e || e->code.empty()) return;

        const uint64_t now = GetTickCount64();
        const std::string strat_name = e->DisplayName(cfg.language);
        if (BlockRecentAirDefenseHotkey(fg, e->id, strat_name, now)) return;
        std::vector<hd2::Direction> code_to_fire = e->code;
        bool fired_scrambled = false;

        if (disruptor_state.IsStickyActive(now)) {
            if (TryFindFreshDisruptorLiveCode(e->id, now, code_to_fire)) {
                fired_scrambled = true;
            } else {
                ShowDisruptorHotkeyBlockedBanner(fg, strat_name);
                AddLog(std::string(Tr("认知干扰中已拦截静态快捷键: ",
                                      "Blocked static hotkey under Cognitive Disruptor: ")) + strat_name);
                if (settings_wnd.IsVisible()) PushStatusToUi();
                return;
            }
        }

        hd2::MacroJob job = MakeBaseMacroJob(
            code_to_fire, std::string(Tr("快捷槽", "Slot ")) + std::to_string(slot_idx + 1) + ":" + strat_name);
        job.pre_open_delay_ms = 0;  // Direct hotkey: menu wasn't just closed, open immediately!
        job.open_action = (cfg.open_key_behavior == hd2::OpenKeyBehavior::Toggle)
                              ? hd2::MacroOpenAction::TapToggleOpenKey
                              : hd2::MacroOpenAction::HoldOpenKeyDuring;
        QueueStratagem(std::move(job), e->id, e->DisplayName(hd2::UiLanguage::ZhCn),
                       e->DisplayName(hd2::UiLanguage::En), fired_scrambled);
        AddLog(std::string(fired_scrambled ? Tr("干扰实时快捷呼叫: ", "Disruptor live hotkey call: ")
                                           : Tr("一键快捷呼叫: ", "Hotkey call: ")) +
               strat_name + " [" + hd2::CodeToString(code_to_fire) + "]");
        if (settings_wnd.IsVisible()) PushStatusToUi();
    }

    void FireRepeatLastStratagem(bool ignore_kbd_bind = false) {
        if (pending_selection.session || pending_disruptor_call.active) return;
        if (!ignore_kbd_bind && cfg.repeat_last_hotkey_vk == 0) return;
        if (wheel_active || loadout_picker_active || auto_equip_busy.load(std::memory_order_acquire)) return;
        HWND fg = nullptr;
        if (!IsGameAllowed(&fg)) return;
        if (last_call.code.empty()) return;

        const uint64_t now = GetTickCount64();
        const std::string name = IsEn() ? last_call.name_en : last_call.name_zh;
        if (BlockRecentAirDefenseHotkey(fg, last_call.stratagem_id, name, now)) return;
        std::vector<hd2::Direction> code_to_fire;
        bool fired_scrambled = false;

        if (disruptor_state.IsStickyActive(now)) {
            if (TryFindFreshDisruptorLiveCode(last_call.stratagem_id, now, code_to_fire)) {
                fired_scrambled = true;
            } else {
                ShowDisruptorHotkeyBlockedBanner(fg, name);
                AddLog(std::string(Tr("认知干扰中已拦截重呼热键: ",
                                      "Blocked repeat-last hotkey under Cognitive Disruptor: ")) + name);
                if (settings_wnd.IsVisible()) PushStatusToUi();
                return;
            }
        } else {
            // Outside Disruptor: always resolve the canonical DB code by stratagem ID so a prior
            // Disruptor-scrambled code is NEVER replayed after leaving the tower's range!
            if (!last_call.stratagem_id.empty()) {
                if (const auto* e = db.FindById(last_call.stratagem_id); e && !e->code.empty()) {
                    code_to_fire = e->code;
                }
            }
            if (code_to_fire.empty()) {
                if (last_call.scrambled) return;
                code_to_fire = last_call.code;
            }
        }

        hd2::MacroJob job = MakeBaseMacroJob(code_to_fire, std::string(Tr("重呼:", "Repeat:")) + name);
        job.pre_open_delay_ms = 0;
        job.open_action = (cfg.open_key_behavior == hd2::OpenKeyBehavior::Toggle)
                              ? hd2::MacroOpenAction::TapToggleOpenKey
                              : hd2::MacroOpenAction::HoldOpenKeyDuring;
        QueueStratagem(std::move(job), last_call.stratagem_id, last_call.name_zh, last_call.name_en, fired_scrambled);
        AddLog(std::string(fired_scrambled ? Tr("干扰实时重呼: ", "Disruptor live repeat: ")
                                           : Tr("一键重呼上一个战备: ", "Repeat last stratagem: ")) +
               name + " [" + hd2::CodeToString(code_to_fire) + "]");
        if (settings_wnd.IsVisible()) PushStatusToUi();
    }

    void RunLoadoutScanHotkey() {
        FinishPendingSelection("loadout-scan");
        if (wheel_active || loadout_picker_active || loadout_scan_in_flight ||
            auto_equip_busy.load(std::memory_order_acquire)) return;
        HWND fg = nullptr;
        if (!IsGameAllowed(&fg)) return;
        if (!db_snapshot) RefreshDbSnapshot();
        if (!loadout_snapshot) RefreshLoadoutSnapshot();

        LoadoutScanRequest lreq{};
        lreq.generation = hud_generation;
        lreq.fg_wnd = fg;
        lreq.backend = hd2::CaptureBackend::GdiSafe;
        lreq.anchor_rect = cfg.loadout_anchor_rect;
        lreq.language = cfg.language;
        lreq.db = db_snapshot;
        lreq.loadout_rec = loadout_snapshot;

        loadout_scan_in_flight = true;
        scan_service.SubmitLoadoutScan(std::move(lreq));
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
        st.disruptor_auto_defer_enabled = cfg.disruptor_auto_defer_call;
        st.disruptor_safe_frac = st.disruptor_active
                                     ? disruptor_phase.SafeWindowRemainingFraction(now)
                                     : -1.0f;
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
                        if (st.disruptor_safe_frac >= 0.0f && st.disruptor_safe_frac < 0.24f) {
                            st.mode_badge = cfg.disruptor_auto_defer_call
                                                ? TrW(L"⚡ 干扰即将换码 · 松手将自动等新码",
                                                      L"⚡ Disruptor Wiping Soon · Auto-Defer Ready")
                                                : TrW(L"⚠ 干扰即将换码 · 建议稍候半拍",
                                                      L"⚠ Disruptor Wiping Soon");
                        } else {
                            st.mode_badge = TrW(L"⚡ 认知干扰 · 本轮实时码已更新", L"⚡ Disruptor · Live Codes Updated");
                        }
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
                    if (!active_items.empty() && cfg.hud_cache_policy != hd2::HudCachePolicy::Fast) {
                        st.mode_badge = pending_hud_refresh
                            ? TrW(L"未核验 · 暂停呼叫，等待重试", L"Call paused · Retrying scan")
                            : TrW(L"未核验 · 请重新打开轮盘", L"Unverified · Reopen wheel");
                    } else if (!active_items.empty()) {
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
            if (!cfg.gamepad.ConfirmWithOpenButton()) {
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

    void CancelLoadoutAutoEquip(hd2::AutoEquipCancelSource source = hd2::AutoEquipCancelSource::HotkeyOrUi) {
        input.SetAutoEquipCancelGate(false);
        if (!auto_equip_busy.load(std::memory_order_acquire)) return;
        uint8_t expected = 0;
        auto_equip_state->cancel_source.compare_exchange_strong(
            expected, static_cast<uint8_t>(source), std::memory_order_acq_rel);
        const bool first_cancel = !auto_equip_state->cancel.exchange(true, std::memory_order_acq_rel);
        if (first_cancel) {
            AddLog(Tr("正在中止空投舱自动配装...", "Cancelling Hellpod loadout auto-equip..."));
            PushStatusToUi();
        }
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
                           ? L"AUTO-EQUIPPING · HANDS OFF KEYBOARD"
                           : hd2::Utf8ToWide("AUTO-EQUIPPING [" + preset_name + "]");
            bs.cancel_hint = L"Press Any Key or Right-Click to Abort";
        } else {
            bs.title = preset_name.empty()
                           ? L"空投舱自动配装中 · 请稍候"
                           : hd2::Utf8ToWide("自动配装「" + preset_name + "」· 请稍候");
            bs.cancel_hint = L"按任意键盘键或鼠标右键随时中止";
        }
        bs.detail = hd2::Utf8ToWide(status_text);
        bs.step_done = done;
        bs.step_total = total;
        status_banner_hide_tick = 0;
        status_banner.Show(target_wnd, bs);
    }

    void RefreshLoadoutPickerActivity() {
        if (!loadout_picker_active) return;
        loadout_picker_opened_tick = GetTickCount64();
        input.SetLoadoutPickerGate(true, 20000);
    }

    void CloseLoadoutPicker() {
        if (!loadout_picker_active && !loadout_picker.IsVisible()) return;
        loadout_picker_active = false;
        loadout_picker_opened_tick = 0;
        loadout_picker_target_wnd = nullptr;
        input.SetLoadoutPickerGate(false, 0);
        loadout_picker.Hide();
        UpdateTimerCadence();
    }

    void RenderLoadoutPicker() {
        if (!loadout_picker_active) return;
        hd2::EnsureLoadoutPresetsInitialized(cfg);
        const int count = static_cast<int>(cfg.loadout_presets.size());
        if (count <= 0) {
            CloseLoadoutPicker();
            return;
        }
        loadout_picker_selected = std::clamp(loadout_picker_selected, 0, count - 1);
        loadout_picker_scroll = hd2::LoadoutPickerOverlay::ClampScrollOffset(
            loadout_picker_scroll, count);

        hd2::LoadoutPickerViewState vs{};
        vs.language = cfg.language;
        vs.selected_index = loadout_picker_selected;
        vs.scroll_offset = loadout_picker_scroll;
        vs.presets.reserve(static_cast<size_t>(count));

        for (const auto& lp : cfg.loadout_presets) {
            hd2::LoadoutPickerPresetItem item{};
            item.id = lp.id;
            item.name = hd2::Utf8ToWide(lp.name);
            item.is_active = (lp.id == cfg.active_loadout_preset_id);
            std::wstring summary;
            for (size_t i = 0; i < 4; ++i) {
                const std::string& sid = lp.slots[i];
                if (sid.empty()) continue;
                ++item.filled_count;
                auto& sv = item.slots[i];
                sv.stratagem_id = sid;
                sv.icon = loadout_rec.GetCachedIcon(sid);
                if (const auto* entry = db.FindById(sid)) {
                    sv.color = entry->color;
                    const std::wstring dname = hd2::Utf8ToWide(entry->DisplayName(cfg.language));
                    sv.short_name = dname;
                    if (!summary.empty()) summary += L" · ";
                    summary += dname;
                } else {
                    sv.short_name = hd2::Utf8ToWide(sid);
                    if (!summary.empty()) summary += L" · ";
                    summary += sv.short_name;
                }
            }
            item.summary = std::move(summary);
            vs.presets.push_back(std::move(item));
        }

        if (!loadout_picker.Show(loadout_picker_target_wnd, vs)) {
            CloseLoadoutPicker();
        }
    }

    void OpenLoadoutPicker() {
        FinishPendingSelection("loadout-picker");
        if (wheel_active || auto_equip_busy.load(std::memory_order_acquire)) return;
        HWND fg = nullptr;
        if (!IsGameAllowed(&fg)) return;

        hd2::EnsureLoadoutPresetsInitialized(cfg);
        if (cfg.loadout_presets.empty()) return;

        int active_idx = 0;
        for (size_t i = 0; i < cfg.loadout_presets.size(); ++i) {
            if (cfg.loadout_presets[i].id == cfg.active_loadout_preset_id) {
                active_idx = static_cast<int>(i);
                break;
            }
        }
        loadout_picker_active = true;
        loadout_picker_selected = active_idx;
        loadout_picker_scroll = hd2::LoadoutPickerOverlay::ComputeScrollOffset(
            active_idx, 0, static_cast<int>(cfg.loadout_presets.size()));
        loadout_picker_opened_tick = GetTickCount64();
        loadout_picker_target_wnd = fg;
        input.SetLoadoutPickerGate(true, 20000);
        UpdateTimerCadence();
        RenderLoadoutPicker();
    }

    void OnLoadoutEquipHotkey() {
        if (auto_equip_busy.load(std::memory_order_acquire)) {
            CancelLoadoutAutoEquip(hd2::AutoEquipCancelSource::HotkeyOrUi);
            return;
        }
        if (loadout_picker_active) {
            CloseLoadoutPicker();
            return;
        }
        OpenLoadoutPicker();
    }

    void ConfirmLoadoutPickerSelection(int idx, UINT trigger_vk = 0) {
        if (!loadout_picker_active) return;
        hd2::EnsureLoadoutPresetsInitialized(cfg);
        if (idx < 0 || idx >= static_cast<int>(cfg.loadout_presets.size())) return;

        const std::string chosen_id = cfg.loadout_presets[static_cast<size_t>(idx)].id;
        const std::string chosen_name = cfg.loadout_presets[static_cast<size_t>(idx)].name;
        HWND target_wnd = loadout_picker_target_wnd;
        CloseLoadoutPicker();

        if (hd2::SwitchActiveLoadoutPreset(cfg, chosen_id)) {
            hud_icon_candidates_dirty = true;
            std::string err;
            SaveConfigChecked(err);
            AddLog(IsEn() ? ("Quick-picked loadout preset [" + chosen_name + "]")
                          : ("游戏内快选配装预设「" + chosen_name + "」"));
            if (settings_wnd.IsVisible()) PushStateToUi();
        }

        const hd2::LoadoutPreset* active_preset = hd2::GetActiveLoadoutPreset(cfg);
        int filled = 0;
        if (active_preset) {
            for (const auto& s : active_preset->slots) {
                if (!s.empty()) ++filled;
            }
        }
        if (filled == 0) {
            hd2::StatusBannerState bs{};
            bs.tone = hd2::StatusBannerTone::Warning;
            bs.title = TrW(L"所选配装方案为空", L"Selected Loadout Preset Is Empty");
            bs.detail = IsEn()
                            ? hd2::Utf8ToWide("Preset [" + chosen_name + "] has no stratagems configured yet.")
                            : hd2::Utf8ToWide("方案「" + chosen_name + "」尚未配置战备，请先在设置面板添加。");
            status_banner.Show(target_wnd, bs);
            status_banner_hide_tick = GetTickCount64() + 2200u;
            UpdateTimerCadence();
            return;
        }
        StartLoadoutAutoEquip(trigger_vk);
    }

    void OnLoadoutPickerKey(UINT vk) {
        if (!loadout_picker_active) return;
        const int count = static_cast<int>(cfg.loadout_presets.size());
        if (count <= 0) {
            CloseLoadoutPicker();
            return;
        }
        if (vk == VK_ESCAPE) {
            CloseLoadoutPicker();
            return;
        }
        if (vk == VK_UP) {
            RefreshLoadoutPickerActivity();
            loadout_picker_selected = hd2::LoadoutPickerOverlay::ComputeNextIndex(loadout_picker_selected, -1, count);
            loadout_picker_scroll = hd2::LoadoutPickerOverlay::ComputeScrollOffset(
                loadout_picker_selected, loadout_picker_scroll, count);
            RenderLoadoutPicker();
            return;
        }
        if (vk == VK_DOWN) {
            RefreshLoadoutPickerActivity();
            loadout_picker_selected = hd2::LoadoutPickerOverlay::ComputeNextIndex(loadout_picker_selected, 1, count);
            loadout_picker_scroll = hd2::LoadoutPickerOverlay::ComputeScrollOffset(
                loadout_picker_selected, loadout_picker_scroll, count);
            RenderLoadoutPicker();
            return;
        }
        if (vk == VK_PRIOR || vk == VK_NEXT) {
            RefreshLoadoutPickerActivity();
            const int step = (vk == VK_PRIOR) ? -hd2::LoadoutPickerOverlay::kMaxVisibleRows
                                              : hd2::LoadoutPickerOverlay::kMaxVisibleRows;
            loadout_picker_scroll = hd2::LoadoutPickerOverlay::ClampScrollOffset(
                loadout_picker_scroll + step, count);
            loadout_picker_selected = std::clamp(loadout_picker_selected + step, 0, count - 1);
            RenderLoadoutPicker();
            return;
        }
        if (vk == VK_RETURN || vk == VK_SPACE) {
            ConfirmLoadoutPickerSelection(loadout_picker_selected, vk);
            return;
        }
        const int num_idx = hd2::LoadoutPickerOverlay::MapNumberVkToSlot(vk);
        if (num_idx >= 0 && num_idx < count) {
            ConfirmLoadoutPickerSelection(num_idx, vk);
        }
    }

    void StartLoadoutAutoEquip(UINT trigger_vk = 0) {
        FinishPendingSelection("auto-equip");
        if (auto_equip_busy.load(std::memory_order_acquire)) {
            CancelLoadoutAutoEquip(hd2::AutoEquipCancelSource::HotkeyOrUi);
            return;
        }
        if (wheel_active) return;
        if (loadout_picker_active) CloseLoadoutPicker();
        HWND fg = nullptr;
        if (!IsGameAllowed(&fg)) return;

        if (!auto_equip_busy.exchange(true)) {
            if (auto_equip_thread.joinable()) auto_equip_thread.join();
            if (!db_snapshot) RefreshDbSnapshot();
            if (!loadout_snapshot) RefreshLoadoutSnapshot();

            const hd2::LoadoutPreset* active_preset = hd2::GetActiveLoadoutPreset(cfg);
            const std::string preset_name = active_preset ? active_preset->name : std::string();

            auto shared = auto_equip_state;
            shared->cancel.store(false, std::memory_order_release);
            shared->cancel_source.store(0, std::memory_order_release);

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
            req.enqueue_debug_capture = [this](hd2::AutoEquipDebugTask save) {
                scan_service.EnqueueAutoEquipCapture(std::move(save));
            };
            req.cancel_source = &shared->cancel_source;

            int planned_count = 0;
            for (const auto& s : req.target_slots) {
                if (!s.empty()) ++planned_count;
            }

            shared->step_done.store(0, std::memory_order_release);
            shared->step_total.store(planned_count, std::memory_order_release);
            {
                std::lock_guard<std::mutex> lk(shared->mtx);
                shared->target_wnd = fg;
                shared->preset_name = preset_name;
                shared->status_text = Tr("正在定位空投舱战备选择列表...",
                                         "Detecting Hellpod stratagem picker...");
            }
            input.SetAutoEquipCancelGate(true, trigger_vk, 90000);
            ShowAutoEquipProgressBanner();
            AddLog(preset_name.empty()
                       ? std::string(Tr("开始空投舱一键自动配装（按任意键盘键或鼠标右键可随时中止）",
                                        "Starting Hellpod loadout auto-equip (press any key or right-click to cancel)"))
                       : (IsEn()
                              ? ("Starting Hellpod auto-equip preset [" + preset_name + "] (press any key or right-click to cancel)")
                              : ("开始空投舱一键自动配装「" + preset_name + "」（按任意键盘键或鼠标右键可随时中止）")));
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
        input.SetAutoEquipCancelGate(false);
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
            const int purged = loadout_rec.PurgeMismatchedInGameIcons(icon_cache_dir);
            if (purged > 0) {
                cached_icon_count = loadout_rec.InGameIconCount();
                const std::string p_str = std::to_string(purged);
                AddLog(IsEn()
                           ? ("Auto-cleaned " + p_str + " mismatched cached icon(s) against Wiki icons")
                           : ("已自动清理 " + p_str + " 张与官方 Wiki 图标冲突的旧缓存"));
            }
            ++ui_icon_version;
            overlay.ClearBitmapCache();
            loadout_picker.ClearBitmapCache();
            loadout_snapshot.reset();
            curtain_icon_feat_cache.clear();
            hud_icon_candidates_dirty = true;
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
        if (!res.fetched_icons.empty()) {
            PushStateToUi();
        } else {
            PushStatusToUi();
        }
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
                {"scrambled_live", it.scrambled_live},
                {"on_cooldown", it.on_cooldown},
                {"air_defense_blocked", it.cooldown_kind == hd2::CooldownStateKind::AirDefenseBlocked},
                {"min_score", it.min_arrow_score},
                {"icon_source", IconSourceForId(it.stratagem_id)},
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
        const hd2::Hd2ConfigMismatch hd2_mm = hd2::ComputeHd2ConfigMismatch(cfg, hd2_settings);
        const hd2::CaptureBackend eff_backend = EffectiveCaptureBackend();
        return {
            {"game_foreground", last_game_fg},
            {"is_elevated", is_elevated},
            {"fg_access_denied", fg_access_denied},
            {"synced_at_utc", db.SyncedAtUtc()},
            {"cached_icon_count", cached_icon_count},
            {"wiki_icon_count", wiki_icon_count},
            {"icon_asset_base", "https://hd2-data.local"},
            {"icon_version", ui_icon_version},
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
            {"hd2_hdr_enabled", hd2_settings.found && hd2_settings.hdr_enabled},
            {"effective_capture_backend", hd2::CaptureBackendToString(eff_backend)},
            {"hd2_keybinds_found", hd2_settings.HasKeybindInfo()},
            {"hd2_input_file_found", hd2_settings.input.file_found},
            {"hd2_keybind_summary", hd2_settings.KeybindSummary(cfg.language)},
            {"hd2_open_key_vk", hd2_settings.input.open_key_vk},
            {"hd2_open_key_behavior",
             hd2_settings.input.open_key_behavior == hd2::OpenKeyBehavior::Toggle ? "toggle" : "hold"},
            {"hd2_direction_preset", static_cast<int>(hd2_settings.input.EffectiveDirectionPreset())},
            {"hd2_dir_up_vk", hd2_settings.input.dir_up_vk},
            {"hd2_dir_down_vk", hd2_settings.input.dir_down_vk},
            {"hd2_dir_left_vk", hd2_settings.input.dir_left_vk},
            {"hd2_dir_right_vk", hd2_settings.input.dir_right_vk},
            {"hd2_gamepad_open_from_file", hd2_settings.input.gamepad_open_from_file},
            {"hd2_gamepad_open_button", static_cast<int>(hd2_settings.input.gamepad_open_button)},
            {"hd2_mismatch", {
                {"any", hd2_mm.Any()},
                {"open_key", hd2_mm.open_key_mismatch},
                {"open_behavior", hd2_mm.open_behavior_mismatch},
                {"directions", hd2_mm.directions_mismatch},
                {"hdr", hd2_mm.hdr_mismatch},
            }},
            {"config_load_warning", config_load_warning},
            {"gamepad_available", gamepad.IsAvailable()},
            {"gamepad_connected", gamepad.IsConnected()},
            {"gamepad_index", gamepad.ActiveControllerIndex()},
            {"auto_equip_busy", auto_equip_busy.load(std::memory_order_acquire)},
            {"auto_equip_status", [&]() -> std::string {
                std::lock_guard<std::mutex> lk(auto_equip_state->mtx);
                return auto_equip_state->status_text;
            }()},
            {"last_called_name", IsEn() ? last_call.name_en : last_call.name_zh},
            {"last_call_evidence", static_cast<int>(last_call_evidence)},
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
        if (!settings_wnd.IsVisible()) {
            ui_status_dirty = true;
            return;
        }
        ui_status_dirty = false;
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
        if (!settings_wnd.IsVisible()) {
            ui_state_dirty = true;
            return;
        }
        ui_state_dirty = false;
        ui_status_dirty = false;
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
                {"icon_source", IconSourceForId(e.id)},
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
                FinishPendingSelection("config-change");
                const bool was_file_log = cfg.enable_file_logging;
                const bool was_pin = cfg.pin_mission_sectors;
                const auto prev_profile = cfg.active_profile_id;
                const auto prev_mode = cfg.wheel_source_mode;
                hd2::ConfigFromJson(msg["config"], cfg);
                hud_icon_candidates_dirty = true;
                SyncFileLoggingFlag();
                if (!was_file_log && cfg.enable_file_logging) {
                    AppendDiskLog("=== File logging enabled (pid=" + std::to_string(GetCurrentProcessId()) + ") ===");
                }
                if (prev_profile != cfg.active_profile_id) {
                    ResetProfileRuntime();
                } else if (prev_mode != cfg.wheel_source_mode || (was_pin && !cfg.pin_mission_sectors)) {
                    ResetMissionPins();
                    StripCooldownPlaceholdersFromCache();
                }
                if (EffectiveCaptureBackend() == hd2::CaptureBackend::GdiSafe ||
                    cfg.wheel_source_mode != hd2::WheelSourceMode::DynamicHud) {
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
                ResetProfileRuntime();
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
                    if (deleting_active) ResetProfileRuntime();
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
                    hud_icon_candidates_dirty = true;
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
            } else if (type == "delete_loadout_presets") {
                std::vector<std::string> ids;
                if (msg.contains("ids") && msg["ids"].is_array()) {
                    for (const auto& v : msg["ids"]) {
                        if (v.is_string()) ids.push_back(v.get<std::string>());
                    }
                }
                const int deleted = hd2::DeleteLoadoutPresets(cfg, ids);
                if (deleted > 0) {
                    std::string err;
                    SaveConfigChecked(err);
                    const std::string n_str = std::to_string(deleted);
                    AddLog(IsEn() ? ("Batch-deleted " + n_str + " auto-equip loadout preset(s)")
                                  : ("已批量删除 " + n_str + " 套自动配装预设"));
                    settings_wnd.PostJsonToUi(nlohmann::json{
                        {"type", "toast"},
                        {"message", IsEn() ? ("Deleted " + n_str + " loadout preset(s)")
                                           : ("已批量删除 " + n_str + " 套配装预设")},
                    }.dump());
                } else {
                    settings_wnd.PostJsonToUi(nlohmann::json{
                        {"type", "toast"},
                        {"message", Tr("无法删除全部预设，请至少保留 1 套配装预设",
                                       "Cannot delete all presets; at least 1 loadout preset must remain")},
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
                    hud_icon_candidates_dirty = true;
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
                    hud_icon_candidates_dirty = true;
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
            } else if (type == "copy_loadout_share_code") {
                const std::string pid = SafeJsonString(msg, "id", cfg.active_loadout_preset_id);
                const hd2::LoadoutPreset* found = nullptr;
                for (const auto& p : cfg.loadout_presets) {
                    if (p.id == pid) {
                        found = &p;
                        break;
                    }
                }
                if (!found) found = hd2::GetActiveLoadoutPreset(cfg);
                int filled = 0;
                if (found) {
                    for (const auto& s : found->slots) {
                        if (!s.empty()) ++filled;
                    }
                }
                if (!found || filled == 0) {
                    settings_wnd.PostJsonToUi(nlohmann::json{
                        {"type", "toast"},
                        {"message", Tr("当前配装方案为空，请先选择至少 1 个战备",
                                       "Active loadout preset is empty; pick at least 1 stratagem first")},
                    }.dump());
                } else {
                    const std::string code = hd2::EncodeLoadoutShareCode(*found);
                    const bool copied = CopyUtf8ToClipboard(settings_wnd.Handle(), code);
                    settings_wnd.PostJsonToUi(nlohmann::json{
                        {"type", "loadout_share_copied"},
                        {"ok", copied},
                        {"code", code},
                        {"count", 1},
                        {"skipped_empty", 0},
                        {"name", found->name},
                    }.dump());
                }
            } else if (type == "copy_loadout_share_codes") {
                std::vector<std::string> ids;
                if (msg.contains("ids") && msg["ids"].is_array()) {
                    for (const auto& v : msg["ids"]) {
                        if (v.is_string()) ids.push_back(v.get<std::string>());
                    }
                }
                std::vector<const hd2::LoadoutPreset*> chosen;
                for (const auto& p : cfg.loadout_presets) {
                    if (std::find(ids.begin(), ids.end(), p.id) != ids.end()) {
                        chosen.push_back(&p);
                    }
                }
                int skipped_empty = 0;
                const std::string codes = hd2::EncodeLoadoutShareCodes(chosen, &skipped_empty);
                const int exported_count = static_cast<int>(chosen.size()) - skipped_empty;
                if (codes.empty() || exported_count <= 0) {
                    settings_wnd.PostJsonToUi(nlohmann::json{
                        {"type", "toast"},
                        {"message", Tr("所选配装方案均为空，请先配置至少 1 个战备",
                                       "All selected presets are empty; configure at least 1 stratagem first")},
                    }.dump());
                } else {
                    const bool copied = CopyUtf8ToClipboard(settings_wnd.Handle(), codes);
                    std::string single_name;
                    if (exported_count == 1) {
                        for (const auto* p : chosen) {
                            bool has_any = false;
                            for (const auto& s : p->slots) {
                                if (!s.empty()) { has_any = true; break; }
                            }
                            if (has_any) { single_name = p->name; break; }
                        }
                    }
                    settings_wnd.PostJsonToUi(nlohmann::json{
                        {"type", "loadout_share_copied"},
                        {"ok", copied},
                        {"code", codes},
                        {"count", exported_count},
                        {"skipped_empty", skipped_empty},
                        {"name", single_name},
                    }.dump());
                }
            } else if (type == "import_loadout_share_code") {
                const std::string raw = SafeJsonString(msg, "code");
                const hd2::LoadoutShareBatchDecodeResult batch = hd2::DecodeLoadoutShareCodes(raw, &db);
                if (!batch.ok || batch.items.empty()) {
                    settings_wnd.PostJsonToUi(nlohmann::json{
                        {"type", "loadout_share_imported"},
                        {"ok", false},
                        {"error", batch.error},
                    }.dump());
                } else {
                    int total_slots = 0;
                    int skipped_unknown = 0;
                    int skipped_mission = 0;
                    int skipped_duplicate = 0;
                    std::string last_id;
                    std::string last_name;
                    for (const auto& dec : batch.items) {
                        last_id = hd2::CreateLoadoutPreset(cfg, dec.name, dec.slots);
                        if (const hd2::LoadoutPreset* created = hd2::GetActiveLoadoutPreset(cfg)) {
                            last_name = created->name;
                        } else {
                            last_name = dec.name;
                        }
                        total_slots += dec.valid_slot_count;
                        skipped_unknown += dec.skipped_unknown;
                        skipped_mission += dec.skipped_mission;
                        skipped_duplicate += dec.skipped_duplicate;
                    }
                    std::string err;
                    SaveConfigChecked(err);
                    const int imported_count = static_cast<int>(batch.items.size());
                    if (imported_count == 1) {
                        AddLog(IsEn()
                                   ? ("Imported loadout share preset [" + last_name + "] (" +
                                      std::to_string(total_slots) + " slot(s))")
                                   : ("已导入配装短码为新预设「" + last_name + "」（" +
                                      std::to_string(total_slots) + " 个战备）"));
                    } else {
                        AddLog(IsEn()
                                   ? ("Batch-imported " + std::to_string(imported_count) + " loadout presets (" +
                                      std::to_string(total_slots) + " total stratagem(s))")
                                   : ("已批量导入 " + std::to_string(imported_count) + " 套配装预设（共 " +
                                      std::to_string(total_slots) + " 个战备）"));
                    }
                    settings_wnd.PostJsonToUi(nlohmann::json{
                        {"type", "loadout_share_imported"},
                        {"ok", true},
                        {"id", last_id},
                        {"name", last_name},
                        {"imported_count", imported_count},
                        {"valid_count", total_slots},
                        {"skipped_unknown", skipped_unknown},
                        {"skipped_mission", skipped_mission},
                        {"skipped_duplicate", skipped_duplicate},
                        {"skipped_invalid", batch.skipped_invalid},
                    }.dump());
                    PushStateToUi();
                }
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
            } else if (type == "refresh_hd2_settings") {
                const hd2::CaptureBackend prev_eff = EffectiveCaptureBackend();
                hd2_settings = hd2::ReadHd2UserSettings();
                if (prev_eff == hd2::CaptureBackend::WgcHdr &&
                    EffectiveCaptureBackend() == hd2::CaptureBackend::GdiSafe) {
                    RequestWorkerReleaseCaptureSession();
                }
                if (hd2_settings.HasKeybindInfo() || hd2_settings.found) {
                    const std::string kb = hd2_settings.KeybindSummary(cfg.language);
                    AddLog(std::string(Tr("重新检测游戏配置完成: ", "Refreshed HD2 config: ")) +
                           hd2_settings.Summary() + " | " + kb);
                    settings_wnd.PostJsonToUi(nlohmann::json{
                        {"type", "toast"},
                        {"message", IsEn() ? ("Detected game bindings: " + kb)
                                           : ("已重新检测游戏键位：" + kb)},
                    }.dump());
                } else {
                    settings_wnd.PostJsonToUi(nlohmann::json{
                        {"type", "toast"},
                        {"message", Tr("未检测到《绝地潜兵 2》本地配置文件",
                                       "Helldivers 2 config files not found on this PC")},
                    }.dump());
                }
                PushStatusToUi();
            } else if (type == "sync_from_hd2_settings") {
                const bool sync_keys = msg.value("sync_keybinds", true);
                const bool sync_hdr = msg.value("sync_hdr", true);
                const bool sync_gp = msg.value("sync_gamepad", true);
                hd2_settings = hd2::ReadHd2UserSettings();
                if (!hd2_settings.HasKeybindInfo() && !hd2_settings.found) {
                    settings_wnd.PostJsonToUi(nlohmann::json{
                        {"type", "sync_hd2_done"},
                        {"ok", false},
                    }.dump());
                    settings_wnd.PostJsonToUi(nlohmann::json{
                        {"type", "toast"},
                        {"message", Tr("未检测到《绝地潜兵 2》本地配置文件，请先启动一次游戏",
                                       "Helldivers 2 config files not found; launch the game once first")},
                    }.dump());
                    PushStatusToUi();
                } else {
                    const bool changed = hd2::ApplyHd2SettingsToConfig(cfg, hd2_settings, sync_keys, sync_hdr, sync_gp);
                    if (EffectiveCaptureBackend() == hd2::CaptureBackend::GdiSafe) {
                        RequestWorkerReleaseCaptureSession();
                    }
                    std::string err;
                    const bool saved_ok = SaveConfigChecked(err);
                    input.ApplyConfig(cfg);
                    gamepad.ApplyConfig(cfg.gamepad);
                    const std::string kb = hd2_settings.KeybindSummary(cfg.language);
                    AddLog(std::string(Tr("已同步游戏键位与 HDR 设置: ", "Synced keybinds & HDR from HD2: ")) + kb +
                           (hd2_settings.found ? (hd2_settings.hdr_enabled ? " | HDR=on" : " | HDR=off") : ""));
                    settings_wnd.PostJsonToUi(nlohmann::json{
                        {"type", "sync_hd2_done"},
                        {"ok", saved_ok},
                        {"changed", changed},
                        {"error", err},
                    }.dump());
                    settings_wnd.PostJsonToUi(nlohmann::json{
                        {"type", "toast"},
                        {"message", saved_ok
                                        ? (IsEn() ? ("Synced from Helldivers 2: " + kb)
                                                  : ("已自动同步游戏设置：" + kb))
                                        : (IsEn() ? ("Sync save failed: " + err)
                                                  : ("同步保存失败：" + err))},
                    }.dump());
                    PushStateToUi();
                }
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
                    hud_icon_candidates_dirty = true;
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
                const int removed = scan_service.ClearIconCacheSafe(loadout_rec, icon_cache_dir, cached_icon_count);
                ++ui_icon_version;
                loadout_snapshot.reset();
                curtain_icon_feat_cache.clear();
                hud_icon_candidates_dirty = true;
                overlay.ClearBitmapCache();
                loadout_picker.ClearBitmapCache();
                ClearMissionHudCache();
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
                FinishPendingSelection("preview");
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
        CheckPendingSelection();
        const uint64_t now = GetTickCount64();

        if (status_banner_hide_tick != 0 && now >= status_banner_hide_tick) {
            status_banner_hide_tick = 0;
            status_banner_is_disruptor_defer = false;
            status_banner.Hide();
            UpdateTimerCadence();
        }

        if (pending_disruptor_call.active) {
            HWND defer_fg = nullptr;
            if (!IsGameAllowed(&defer_fg)) {
                AppendDiskLog("Pending Disruptor post-wipe call aborted (game left foreground)");
                CancelPendingDisruptorCall(true, false, false);
            } else if (now >= pending_disruptor_call.deadline_tick) {
                AppendDiskLog("Pending Disruptor post-wipe call hit safety deadline -> cancelled");
                CancelPendingDisruptorCall(true, false, true);
            } else if (pending_disruptor_call.needs_menu_preopen &&
                       now >= pending_disruptor_call.preopen_tick) {
                pending_disruptor_call.needs_menu_preopen = false;
                if (cfg.open_key_behavior == hd2::OpenKeyBehavior::Toggle) {
                    hd2::MacroJob open_job = MakeBaseMacroJob({}, "DisruptorDeferPreOpen");
                    open_job.open_action = hd2::MacroOpenAction::TapToggleOpenKey;
                    open_job.pre_open_delay_ms = 0;
                    open_job.post_open_delay_ms = 0;
                    input.EnqueueMacro(std::move(open_job));
                    pending_disruptor_call.toggle_menu_opened_by_us = true;
                } else if (input.BeginSyntheticDisruptorHoldDown(cfg.open_key_vk)) {
                    pending_disruptor_call.holding_menu_open = true;
                }
            }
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
            const bool became_game_fg = game_fg && !last_game_fg;
            last_game_fg = game_fg;
            if (game_fg) {
                game_fg_since_tick = now;
                game_bg_since_tick = 0;
                if (became_game_fg) {
                    last_hd2_settings_poll_tick = now;
                    RefreshHd2SettingsHot();
                }
            } else {
                game_bg_since_tick = now;
                game_fg_since_tick = 0;
                wgc_warmup_window = nullptr;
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

        // Low-frequency (10s) hot-reload of HD2 user_settings.config while idle in-game so in-menu HUD scale
        // or resolution changes take effect without requiring Alt-Tab.
        if (!wheel_active && game_fg && (now - last_hd2_settings_poll_tick) >= 10000ULL) {
            last_hd2_settings_poll_tick = now;
            RefreshHd2SettingsHot();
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
                if (cfg.wheel_source_mode == hd2::WheelSourceMode::DynamicHud &&
                    EffectiveCaptureBackend() == hd2::CaptureBackend::WgcHdr &&
                    game_fg_hwnd != wgc_warmup_window && !auto_equip_busy.load() &&
                    game_fg_since_tick > 0 && now - game_fg_since_tick >= kStandbyArmDelayMs) {
                    float roi_w = 0.26f, roi_h = 0.66f;
                    ComputeAdaptiveHudRoi(game_fg_hwnd, roi_w, roi_h);
                    scan_service.RequestCaptureWarmup(game_fg_hwnd, roi_w, roi_h);
                    wgc_warmup_window = game_fg_hwnd;
                }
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
                if (!wgc_idle_released && EffectiveCaptureBackend() == hd2::CaptureBackend::WgcHdr &&
                    cfg.only_in_game && (now - game_bg_since_tick) >= kWgcBgReleaseDelayMs) {
                    wgc_idle_released = true;
                    RequestWorkerReleaseCaptureSession();
                    AppendDiskLog("WGC HDR session released after 20s out of game");
                }
            }
        }

        if (loadout_picker_active) {
            HWND fg_picker = nullptr;
            if (!IsGameAllowed(&fg_picker)) {
                CloseLoadoutPicker();
            } else if (loadout_picker_opened_tick > 0 && (now - loadout_picker_opened_tick) >= 20000u) {
                AppendDiskLog("Loadout picker reached 20s safety timeout -> auto-closing");
                CloseLoadoutPicker();
            }
        }

        if (wheel_active) {
            HWND fg = nullptr;
            if (!IsGameAllowed(&fg)) {
                CloseWheel(false, false);
                return;
            }
            SyncWheelHoldGuard(now);
            // Keep wheel visibility strictly aligned with InputEngine's 12s confirm swallow-gate timeout
            // so a click after timeout never passes through to fire a weapon in-game.
            if (!wheel_opened_by_gamepad && cfg.trigger_mode != hd2::TriggerMode::ReleaseOpenKey &&
                wheel_opened_tick > 0 && (now - wheel_opened_tick) >= 12000u) {
                AppendDiskLog("Wheel confirm gate reached 12s safety timeout -> auto-closing wheel");
                CloseWheel(false, false);
                return;
            }

            if (pending_hud_refresh && !hud_scan_in_flight &&
                (fast_settle_retry_pending ||
                 std::chrono::steady_clock::now() + std::chrono::milliseconds(120) >= next_hud_scan_tp)) {
                DispatchHudScanAsync(fg, true);
            }

            // Only pause wheel rendering when the wheel itself was temporarily cleared because it overlaps
            // the top-left HUD ROI (narrow 4:3 / 16:10 screens); on 16:9 / 21:9 keep cursor feedback silky smooth!
            if (!wheel_hidden_for_scan) {
                ApplyDeferredLiveUpdateIfCentered(now);

                bool anim_needs_render = false;
                if (wheel_sync_state == hd2::WheelSyncState::Scanning) {
                    if ((now - last_render_tick) >= 15u) {
                        anim_needs_render = true;
                    }
                } else if (wheel_sync_state == hd2::WheelSyncState::Synced && sync_pulse_start_tick > 0) {
                    if ((now - sync_pulse_start_tick) >= kSyncPulseDurationMs) {
                        // Commit one final crisp static frame after lock-on pulse ends, then drop back to 0Hz idle.
                        sync_pulse_start_tick = 0;
                        force_render = true;
                        dirty_render = true;
                    } else if ((now - last_render_tick) >= 15u) {
                        anim_needs_render = true;
                    }
                } else if (!wheel_preview_mode &&
                           cfg.wheel_source_mode == hd2::WheelSourceMode::DynamicHud &&
                           (disruptor_state.IsStickyActive(now) || active_items_are_disruptor) &&
                           disruptor_phase.IsPhaseFresh(now)) {
                    // Smooth 25Hz countdown for the inner electric-violet Disruptor safe-window arc (0 COM allocs).
                    if ((now - last_render_tick) >= 40u) {
                        anim_needs_render = true;
                    }
                }

                // 1Hz live countdown refresh while wheel stays open and at least one pinned sector is cooling down.
                if (!wheel_preview_mode && cfg.wheel_source_mode == hd2::WheelSourceMode::DynamicHud &&
                    cfg.pin_mission_sectors) {
                    const uint64_t sec_bucket = now / 1000ULL;
                    if (sec_bucket != last_cd_render_sec_bucket) {
                        last_cd_render_sec_bucket = sec_bucket;
                        int cd_pos_before = 0;
                        for (const auto& it : active_items) {
                            if (it.cooldown_remaining_sec > 0) ++cd_pos_before;
                        }
                        const bool any_cd_now = cooldown_tracker.ApplyToWheelItems(active_items, db, now);
                        int cd_pos_after = 0;
                        for (const auto& it : active_items) {
                            if (it.cooldown_remaining_sec > 0) ++cd_pos_after;
                        }
                        if (cd_pos_before > 0 || any_cd_now) {
                            force_render = true;
                            dirty_render = true;
                        }
                        // When any pinned cooldown ticks from >0s down to 0s while wheel stays open,
                        // trigger one live HUD rescan so the newly-ready stratagem unlocks immediately!
                        if (cd_pos_after < cd_pos_before && !pending_hud_refresh && !hud_scan_in_flight) {
                            pending_hud_refresh = true;
                            fast_settle_retry_pending = false;
                            next_hud_scan_tp = std::chrono::steady_clock::now();
                        }
                    }
                }

                if (dirty_render || anim_needs_render) {
                    const hd2::WheelMathResult m = tracker.Evaluate();
                    const bool sector_changed = (m.sector != last_rendered_sector) ||
                                                (active_items.size() != last_rendered_item_count);
                    const float move_sq = (m.vec_x - last_rendered_vx) * (m.vec_x - last_rendered_vx) +
                                          (m.vec_y - last_rendered_vy) * (m.vec_y - last_rendered_vy);
                    const bool pointer_moved_enough = (move_sq >= 9.0f) && ((now - last_render_tick) >= 15u);
                    if (force_render || anim_needs_render || sector_changed || pointer_moved_enough) {
                        RenderWheel();
                    }
                }
            }
        }
    }

    void OnHudPollTimer() {
        if (!cfg.hud_always_visible_poll || wheel_active || hud_scan_in_flight ||
            pending_disruptor_call.active || auto_equip_busy.load(std::memory_order_acquire)) {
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
    app.hd2_settings = hd2::ReadHd2UserSettings();
    std::string err;
    bool config_missing = false;
    bool first_run_hd2_synced = false;
    if (!hd2::LoadConfigFile(app.config_path, app.cfg, err, &config_missing)) {
        if (config_missing) {
            if (app.hd2_settings.HasKeybindInfo() || app.hd2_settings.found) {
                hd2::ApplyHd2SettingsToConfig(app.cfg, app.hd2_settings,
                                              /*sync_keybinds=*/true,
                                              /*sync_hdr=*/true,
                                              /*sync_gamepad=*/true);
                first_run_hd2_synced = true;
            }
            std::string save_err;
            hd2::SaveConfigFile(app.config_path, app.cfg, save_err);
        } else {
            app.config_load_warning = app.IsEn()
                ? ("config.json could not be parsed and was backed up to config.json.corrupt.bak (" + err + ")")
                : ("原 config.json 损坏，已自动备份为 config.json.corrupt.bak 并临时使用默认配置 (" + err + ")");
            app.AddLog(app.config_load_warning);
        }
    }
    if (app.hd2_settings.found) {
        app.AddLog(std::string(app.Tr("检测到游戏配置: ", "Detected HD2 config: ")) + app.hd2_settings.Summary());
        if (app.hd2_settings.IsExclusiveFullscreen()) {
            app.AddLog(app.Tr("警告：检测到游戏当前为「独占全屏」，轮盘/准星浮层无法叠加显示，请在游戏设置中改为「无边框窗口」",
                              "Warning: Helldivers 2 is set to Exclusive Fullscreen; overlays cannot display. Switch to Borderless Windowed in-game."));
        }
    }
    if (app.hd2_settings.HasKeybindInfo()) {
        const std::string kb = app.hd2_settings.KeybindSummary(app.cfg.language);
        if (first_run_hd2_synced) {
            const std::string hdr_tag = app.hd2_settings.found
                                            ? (app.hd2_settings.hdr_enabled
                                                   ? (app.IsEn() ? " | HDR Auto (Active)" : " | HDR 自动（已开启）")
                                                   : (app.IsEn() ? " | HDR Auto (SDR/GDI)" : " | HDR 自动（SDR/GDI）"))
                                            : std::string();
            app.AddLog(std::string(app.Tr("首次启动：已自动匹配游戏键位与显示设置 -> ",
                                          "First run: auto-matched HD2 bindings & display -> ")) +
                       kb + hdr_tag);
        } else {
            app.AddLog(std::string(app.Tr("检测到游戏键位: ", "Detected HD2 keybinds: ")) + kb);
            const hd2::Hd2ConfigMismatch mm = hd2::ComputeHd2ConfigMismatch(app.cfg, app.hd2_settings);
            if (mm.Any()) {
                app.AddLog(app.Tr("提示：当前插件设置与游戏内键位/HDR 存在差异，可在总览页或设置页一键同步",
                                  "Notice: Plugin keybinds/HDR differ from Helldivers 2 settings; use One-Click Sync in Overview or Controls."));
            }
        }
    }
    if (!smoke_mode) {
        hd2::InstallCrashLogFilter(app.log_path);
        app.SyncFileLoggingFlag();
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
    if (const int purged = app.loadout_rec.PurgeMismatchedInGameIcons(app.icon_cache_dir); purged > 0) {
        app.cached_icon_count = app.loadout_rec.InGameIconCount();
        const std::string p_str = std::to_string(purged);
        app.AddLog(app.IsEn()
                       ? ("Auto-cleaned " + p_str + " mismatched cached icon(s) against Wiki icons")
                       : ("启动自检：已自动清理 " + p_str + " 张与官方 Wiki 图标冲突的旧缓存（防止干扰误识别）"));
    }
    app.loadout_snapshot.reset();
    app.scan_service.ConfigureDebugDir(app.debug_capture_dir);
    app.debug_capture_count = app.scan_service.CountDebugCaptureFiles();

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
    {
        hd2::LoadoutPickerCallbacks lpcb{};
        lpcb.on_hover_index = [&](int idx) {
            if (!app.loadout_picker_active) return;
            app.RefreshLoadoutPickerActivity();
            if (idx >= 0 && idx < static_cast<int>(app.cfg.loadout_presets.size()) &&
                idx != app.loadout_picker_selected) {
                app.loadout_picker_selected = idx;
                app.RenderLoadoutPicker();
            }
        };
        lpcb.on_click_index = [&](int idx) {
            app.ConfirmLoadoutPickerSelection(idx, 0);
        };
        lpcb.on_wheel_scroll = [&](int delta, int visual_row_under_cursor) {
            if (!app.loadout_picker_active) return;
            const int cnt = static_cast<int>(app.cfg.loadout_presets.size());
            if (cnt <= 0) return;
            app.RefreshLoadoutPickerActivity();
            const int next_scroll = hd2::LoadoutPickerOverlay::ClampScrollOffset(
                app.loadout_picker_scroll + delta, cnt);
            if (next_scroll == app.loadout_picker_scroll) return;
            app.loadout_picker_scroll = next_scroll;
            if (visual_row_under_cursor >= 0 && (next_scroll + visual_row_under_cursor) < cnt) {
                app.loadout_picker_selected = next_scroll + visual_row_under_cursor;
            }
            app.RenderLoadoutPicker();
        };
        lpcb.on_cancel = [&]() {
            app.CloseLoadoutPicker();
        };
        if (!app.loadout_picker.Initialize(hinst, std::move(lpcb), err)) {
            app.AppendDiskLog("LoadoutPicker overlay init warning: " + err);
        }
    }

    hd2::InputCallbacks icb{};
    icb.on_raw_mouse_delta = [&](int dx, int dy) {
        if (!app.wheel_active || app.wheel_preview_mode || app.wheel_opened_by_gamepad) return;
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
                } else if (!app.wheel_preview_mode && !app.wheel_opened_by_gamepad) {
                    const bool commit = (app.cfg.trigger_mode == hd2::TriggerMode::ReleaseOpenKey);
                    app.CloseWheel(commit, true);
                }
            }
        } else {
            if (down) {
                if (!app.wheel_active) app.OpenWheel();
            } else {
                if (app.wheel_active && !app.wheel_preview_mode && !app.wheel_opened_by_gamepad) {
                    const bool commit = (app.cfg.trigger_mode == hd2::TriggerMode::ReleaseOpenKey);
                    app.CloseWheel(commit, true);
                }
            }
        }
    };
    icb.on_wheel_confirm_trigger = [&]() {
        if (app.wheel_active && !app.wheel_preview_mode && !app.wheel_opened_by_gamepad) {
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
        app.OnLoadoutEquipHotkey();
    };
    icb.on_picker_key = [&](UINT vk) {
        app.OnLoadoutPickerKey(vk);
    };
    icb.on_auto_equip_user_cancel = [&](hd2::AutoEquipUserCancelReason reason) {
        hd2::AutoEquipCancelSource src = hd2::AutoEquipCancelSource::HotkeyOrUi;
        if (reason == hd2::AutoEquipUserCancelReason::Escape) {
            src = hd2::AutoEquipCancelSource::EscapeKey;
        } else if (reason == hd2::AutoEquipUserCancelReason::Keyboard) {
            src = hd2::AutoEquipCancelSource::KeyboardKey;
        } else if (reason == hd2::AutoEquipUserCancelReason::RightClick) {
            src = hd2::AutoEquipCancelSource::MouseRightClick;
        }
        app.CancelLoadoutAutoEquip(src);
    };
    icb.on_disruptor_defer_cancel = [&](bool by_rmb) {
        app.FinishPendingSelection(by_rmb ? "right-click" : "escape");
        if (app.pending_disruptor_call.active) {
            app.AppendDiskLog(by_rmb ? "Pending Disruptor call cancelled via RMB"
                                     : "Pending Disruptor call cancelled via Esc");
            app.CancelPendingDisruptorCall(/*hide_banner=*/true, /*user_cancelled=*/true, /*close_toggle_menu=*/true);
        }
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
    icb.on_macro_done = [&](const hd2::MacroResult& result) {
        app.CommitSentCall(result);
        if (result.ok || result.error_code == ERROR_CANCELLED) {
            if (app.cfg.enable_file_logging) app.AppendDiskLog("MacroInput " + result.info);
        } else {
            app.AddLog(std::string(app.Tr("发键异常: ", "Input error: ")) + result.info);
            if (result.error_code == ERROR_ACCESS_DENIED && !app.is_elevated) {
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

        // Exercise pure-software Direct2D loadout quick-picker lifecycle (show -> hide).
        hd2::LoadoutPickerViewState smoke_picker{};
        smoke_picker.language = hd2::UiLanguage::ZhCn;
        smoke_picker.selected_index = 0;
        hd2::LoadoutPickerPresetItem sp{};
        sp.id = "smoke_p1";
        sp.name = L"Smoke Bot Preset";
        sp.summary = L"500KG · Laser";
        sp.is_active = true;
        sp.filled_count = 2;
        sp.slots[0] = {"eagle_500kg_bomb", L"500KG", hd2::StratagemColor::Red, nullptr};
        sp.slots[1] = {"orbital_laser", L"Laser", hd2::StratagemColor::Red, nullptr};
        smoke_picker.presets.push_back(std::move(sp));
        const bool picker_ok = app.loadout_picker.Show(nullptr, smoke_picker) && app.loadout_picker.IsVisible();
        app.loadout_picker.Hide();

        // Exercise pure-software Direct2D 1.3 SVG rasterizer.
        hd2::BgraImage svg_out;
        const std::string sample_svg =
            "<svg viewBox=\"0 0 64 64\" xmlns=\"http://www.w3.org/2000/svg\">"
            "<rect width=\"64\" height=\"64\" fill=\"#081901\"/>"
            "<circle cx=\"32\" cy=\"32\" r=\"20\" fill=\"#facc15\"/></svg>";
        const bool svg_ok = hd2::WikiIconFetcher::RasterizeSvgToBgra(sample_svg, 96, svg_out) &&
                            svg_out.width == 96 && svg_out.height == 96;

        app.input.Shutdown();
        app.loadout_picker.Shutdown();
        app.status_banner.Shutdown();
        app.crosshair.Shutdown();
        app.overlay.Shutdown();
        app.capturer.ReleaseCaptureSession();
        if (!arm_ok || !render_ok || !clear_ok || !rerender_ok) return 4;
        if (!ch_arm || !ch_show || !ch_clear) return 5;
        if (!svg_ok) return 6;
        if (!banner_ok) return 7;
        if (!picker_ok) return 8;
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
        } else if (msg == kWmHudCooldownDone) {
            app.FinishHudCooldownScanOnMainThread();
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
        } else if (msg == kWmIconSaved) {
            app.FinishIconSavedOnMainThread();
        } else if (msg == WM_SHOWWINDOW && wp == TRUE) {
            app.UpdateGamepadPolling();
            if (app.ui_state_dirty) {
                app.PushStateToUi();
            } else if (app.ui_status_dirty) {
                app.PushStatusToUi();
            }
        } else if (msg == WM_DISPLAYCHANGE) {
            app.RequestWorkerReleaseCaptureSession();
            app.RefreshHd2SettingsHot();
        } else if (msg != 0 && msg == app.tray.TaskbarCreatedMsg()) {
            app.tray.ReaddAfterExplorerRestart();
        }
    };

    if (!app.settings_wnd.Initialize(
            hinst, nullptr, app.html_path,
            [&](const std::string& json_utf8) { app.HandleWebMessage(json_utf8); },
            on_tray_or_cmd, err, app.SettingsWindowTitle(), app.base_dir / L"data")) {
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
                } else if (!app.wheel_preview_mode && app.wheel_opened_by_gamepad) {
                    app.CloseWheel(app.cfg.gamepad.ConfirmWithOpenButton(), true);
                }
            }
        } else {
            if (down) {
                if (!app.wheel_active) app.OpenWheel(true);
            } else {
                if (app.wheel_active && !app.wheel_preview_mode && app.wheel_opened_by_gamepad) {
                    app.CloseWheel(app.cfg.gamepad.ConfirmWithOpenButton(), true);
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
        const uint64_t now = GetTickCount64();
        if (mag > 0.01f) {
            // Map stick magnitude past its analog deadzone directly outside the wheel's pixel deadzone!
            const float eff_r = app.cfg.wheel_deadzone_px + 6.0f +
                                mag * std::max(8.0f, max_r - app.cfg.wheel_deadzone_px - 6.0f);
            app.gp_flick = {};
            app.tracker.SetVector((nx / mag) * eff_r, (ny / mag) * eff_r);
        } else {
            app.gp_flick.OnCenter(app.tracker.Evaluate().sector, now);
            app.tracker.Reset();
        }
        app.ApplyDeferredLiveUpdateIfCentered(now);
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
        app.ui_state_dirty = true;
        app.settings_wnd.ShowAndFocus();
        app.UpdateGamepadPolling();
        if (app.ui_state_dirty) app.PushStateToUi();
    };
    tcb.on_toggle_mode = [&]() {
        app.FinishPendingSelection("mode-change");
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
    app.FinishPendingSelection("shutdown");
    app.CloseWheel(false, false);
    app.CloseLoadoutPicker();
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
    app.loadout_picker.Shutdown();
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
