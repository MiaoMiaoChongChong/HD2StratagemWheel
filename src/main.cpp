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
#include <shellapi.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr UINT kWmWikiSyncDone = WM_APP + 60;
constexpr UINT_PTR kTimerMainTick = 1;
constexpr UINT_PTR kTimerHudPoll = 2;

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

std::string TimeStampFileCompact() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04u%02u%02u_%02u%02u%02u_%03u",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    return std::string(buf);
}

struct DiscoveredUnknown {
    std::string code;
    hd2::StratagemColor color = hd2::StratagemColor::Yellow;
};

class Application {
public:
    std::filesystem::path base_dir;
    std::filesystem::path config_path;
    std::filesystem::path db_path;
    std::filesystem::path icon_cache_dir;
    std::filesystem::path debug_capture_dir;
    std::filesystem::path html_path;

    hd2::AppConfig cfg;
    hd2::StratagemDatabase db;
    hd2::FastScreenCapturer capturer;
    hd2::HudStratagemRecognizer hud_rec;
    hd2::LoadoutRecognizer loadout_rec;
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
    int hud_scan_attempts = 0;
    uint64_t next_hud_scan_tick = 0;
    bool dirty_render = false;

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

    std::vector<DiscoveredUnknown> unknown_discovered;
    std::mutex logs_mtx;
    std::deque<std::string> logs;

    std::atomic<bool> wiki_sync_busy{false};
    std::mutex wiki_mtx;
    hd2::WikiSyncResult pending_wiki_res;
    std::string pending_wiki_json_body;
    hd2::StratagemDatabase pending_wiki_db_snapshot;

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

    void AddLog(const std::string& msg) {
        std::lock_guard<std::mutex> lk(logs_mtx);
        logs.push_back("[" + TimeStampHms() + "] " + msg);
        while (logs.size() > 80) logs.pop_front();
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

    bool RunHudScanNow(HWND fg_wnd, bool from_wheel_open) {
        // Only hide wheel briefly during capture on narrow aspect ratios (e.g. 4:3 / 16:10 at high scale)
        // where the centered wheel actually overlaps the top-left 26% x 66% HUD region.
        const bool temporarily_hid_wheel = wheel_active && overlay.OverlapsHudRoi(fg_wnd, 0.26f, 0.66f);
        if (temporarily_hid_wheel) {
            overlay.Hide();
            Sleep(16);
        }

        const auto cap = capturer.CaptureHudRoi(fg_wnd, 0.26f, 0.66f, cfg.capture_backend);
        if (temporarily_hid_wheel && wheel_active) {
            dirty_render = true;
        }
        if (!cap.ok || cap.image.Empty()) {
            if (cfg.debug_save_hud_captures && from_wheel_open) {
                AddLog(std::string(Tr("调试抓帧失败: ", "Debug HUD capture failed: ")) + cap.error);
            }
            return false;
        }
        last_capture_ms = cap.elapsed_ms;

        const auto rec = hud_rec.Recognize(cap.image, cap.full_width, cap.full_height, db);
        last_hud_ms = rec.elapsed_ms;

        if (cfg.debug_save_hud_captures) {
            const uint64_t now_tick = GetTickCount64();
            const int n_items = static_cast<int>(rec.items.size());
            const bool should_save = from_wheel_open ||
                                     ((now_tick - last_poll_debug_save_tick) >= 3000 &&
                                      (n_items == 0 || n_items != last_poll_debug_item_count));
            if (should_save) {
                SaveHudDebugCapture(cap, rec, from_wheel_open);
                if (!from_wheel_open) {
                    last_poll_debug_save_tick = now_tick;
                    last_poll_debug_item_count = n_items;
                }
            }
        }

        if (!rec.ok || rec.items.empty()) return false;

        // Automatically cache official in-game cropped icons for verified stratagems.
        for (const auto& it : rec.items) {
            if (it.db_verified && !it.icon.Empty()) {
                loadout_rec.CacheIcon(capturer, icon_cache_dir, it.stratagem_id, it.icon);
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
        cached_icon_count = CountIconCacheFiles();

        cached_hud_items = rec.items;
        cached_hud_tick = GetTickCount64();
        return true;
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

    void SaveHudDebugCapture(const hd2::CaptureFrameResult& cap,
                             const hd2::HudRecognitionResult& rec,
                             bool from_wheel_open) {
        std::error_code ec;
        std::filesystem::create_directories(debug_capture_dir, ec);

        const std::string ts = TimeStampFileCompact();
        const std::string backend_tag = cap.used_dxgi ? "dxgi" : "gdi";
        const std::string stem = "hud_" + ts + "_" + backend_tag +
                                 "_items" + std::to_string(rec.items.size()) +
                                 "_blobs" + std::to_string(rec.detected_arrow_blobs);
        const auto png_path = debug_capture_dir / (stem + ".png");
        const auto json_path = debug_capture_dir / (stem + ".json");

        std::string save_err;
        const bool png_ok = capturer.SavePng(cap.image, png_path, save_err);

        nlohmann::json items_arr = nlohmann::json::array();
        for (const auto& it : rec.items) {
            items_arr.push_back({
                {"id", it.stratagem_id},
                {"name_zh", it.name_zh},
                {"name_en", it.name_en},
                {"code", hd2::CodeToString(it.code)},
                {"color", hd2::ColorToString(it.color)},
                {"db_verified", it.db_verified},
                {"fuzzy_repaired", it.fuzzy_repaired},
                {"unknown_new", it.unknown_new},
                {"min_arrow_score", it.min_arrow_score},
            });
        }

        nlohmann::json blobs_arr = nlohmann::json::array();
        for (const auto& b : rec.debug_blobs) {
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

        const double mask_ratio = (rec.scan_pixels > 0)
                                      ? (static_cast<double>(rec.mask_pixels) / static_cast<double>(rec.scan_pixels))
                                      : 0.0;
        const uint64_t held_ms = (from_wheel_open && wheel_opened_tick > 0)
                                     ? (GetTickCount64() - wheel_opened_tick)
                                     : 0;

        nlohmann::json meta = {
            {"timestamp", ts},
            {"source", from_wheel_open ? "wheel_open" : "hud_poll"},
            {"png_file", stem + ".png"},
            {"png_saved", png_ok},
            {"configured_backend", hd2::CaptureBackendToString(cfg.capture_backend)},
            {"used_dxgi", cap.used_dxgi},
            {"full_width", cap.full_width},
            {"full_height", cap.full_height},
            {"roi_width", cap.image.width},
            {"roi_height", cap.image.height},
            {"capture_ms", cap.elapsed_ms},
            {"recognize_ms", rec.elapsed_ms},
            {"hud_settle_delay_ms", cfg.hud_settle_delay_ms},
            {"wheel_held_ms", held_ms},
            {"scan_pixels", rec.scan_pixels},
            {"mask_pixels", rec.mask_pixels},
            {"mask_ratio", mask_ratio},
            {"mean_lum", rec.mean_lum},
            {"p50_lum", rec.p50_lum},
            {"p90_lum", rec.p90_lum},
            {"p99_lum", rec.p99_lum},
            {"detected_arrow_blobs", rec.detected_arrow_blobs},
            {"candidate_rows", rec.candidate_rows},
            {"item_count", rec.items.size()},
            {"items", std::move(items_arr)},
            {"debug_blobs", std::move(blobs_arr)},
        };

        std::ofstream ofs(json_path, std::ios::binary | std::ios::trunc);
        if (ofs) {
            ofs << meta.dump(2);
        }

        PruneOldDebugCaptures(40);
        debug_capture_count = CountDebugCaptureFiles();

        char summary[160];
        std::snprintf(summary, sizeof(summary),
                      "%s [%s] items=%zu blobs=%d mask=%.1f%% p90Y=%d -> %s.png",
                      IsEn() ? "Debug capture" : "调试抓帧",
                      backend_tag.c_str(),
                      rec.items.size(),
                      rec.detected_arrow_blobs,
                      mask_ratio * 100.0,
                      rec.p90_lum,
                      stem.c_str());
        AddLog(summary);
        if (settings_wnd.IsVisible()) PushStateToUi();
    }

    void OpenWheel() {
        HWND fg = nullptr;
        if (!IsGameAllowed(&fg)) return;

        wheel_preview_mode = false;
        wheel_active = true;
        wheel_opened_tick = GetTickCount64();
        tracker.Reset();

        if (cfg.wheel_source_mode == hd2::WheelSourceMode::DynamicHud) {
            // Instant 0ms display if we already have a recent HUD cache (< 120s old), plus silent live refresh after HUD animation settles!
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

        tracker.Configure(static_cast<int>(active_items.size()), cfg.wheel_deadzone_px, cfg.wheel_max_radius_px);
        overlay.CenterOnMonitorOf(fg, cfg.wheel_scale);

        // Arm confirm click/key swallow gate ONLY when TriggerMode uses mouse click or custom key.
        const bool need_click_gate = (cfg.trigger_mode != hd2::TriggerMode::ReleaseOpenKey);
        input.SetWheelConfirmGate(need_click_gate, cfg.trigger_mode, cfg.trigger_custom_vk, 12000);
        dirty_render = true;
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
        hud_scan_attempts = 0;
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
        job.open_action = (cfg.open_key_behavior == hd2::OpenKeyBehavior::Toggle)
                              ? hd2::MacroOpenAction::TapToggleOpenKey
                              : hd2::MacroOpenAction::HoldOpenKeyDuring;
        const std::string strat_name = e->DisplayName(cfg.language);
        job.label = std::string(Tr("快捷槽", "Slot ")) + std::to_string(slot_idx + 1) + ":" + strat_name;
        input.EnqueueMacro(std::move(job));
        AddLog(std::string(Tr("一键快捷呼叫: ", "Hotkey call: ")) + strat_name + " [" + hd2::CodeToString(e->code) + "]");
        PushStateToUi();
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
        overlay.Render(st);
        dirty_render = false;
    }

    void StartWikiSyncAsync() {
        if (wiki_sync_busy.exchange(true)) return;
        AddLog(Tr("开始直连 helldivers.wiki.gg 同步战备库...",
                  "Syncing stratagem database from helldivers.wiki.gg..."));
        PushStateToUi();

        hd2::StratagemDatabase copy_db = db;
        HWND notify_hwnd = settings_wnd.Handle();
        std::thread([this, copy_db = std::move(copy_db), notify_hwnd]() mutable {
            const auto res = copy_db.SyncFromHelldiversWiki();
            {
                std::lock_guard<std::mutex> lk(wiki_mtx);
                pending_wiki_res = res;
                pending_wiki_db_snapshot = std::move(copy_db);
            }
            if (notify_hwnd) PostMessageW(notify_hwnd, kWmWikiSyncDone, 0, 0);
        }).detach();
    }

    void FinishWikiSyncOnMainThread() {
        hd2::WikiSyncResult res;
        {
            std::lock_guard<std::mutex> lk(wiki_mtx);
            res = pending_wiki_res;
            if (res.ok) {
                db = std::move(pending_wiki_db_snapshot);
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
                hd2::ConfigFromJson(msg["config"], cfg);
                if (cfg.capture_backend == hd2::CaptureBackend::GdiSafe) {
                    capturer.ReleaseDuplication();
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

        const bool game_fg = hd2::InputEngine::IsForegroundHelldivers2();
        if (game_fg != last_game_fg) {
            last_game_fg = game_fg;
            if (settings_wnd.IsVisible()) PushStateToUi();
        }

        if (wheel_active) {
            HWND fg = nullptr;
            if (!IsGameAllowed(&fg)) {
                CloseWheel(false, false);
                return;
            }

            if (pending_hud_refresh && now >= next_hud_scan_tick) {
                const size_t prev_cached_count = cached_hud_items.size();
                const bool prev_cache_recent = (cached_hud_tick > 0) && ((now - cached_hud_tick) < 15000);
                ++hud_scan_attempts;

                if (RunHudScanNow(fg, true)) {
                    active_items = cached_hud_items;
                    tracker.Configure(static_cast<int>(active_items.size()), cfg.wheel_deadzone_px, cfg.wheel_max_radius_px);
                    dirty_render = true;

                    // If item count suddenly plunged >50% within 15s (e.g. brief explosion/flash over part of HUD),
                    // schedule one quick confirmation rescan while wheel remains open.
                    const bool suspicious_drop = (hud_scan_attempts == 1) && prev_cache_recent &&
                                                 (prev_cached_count >= 4) &&
                                                 (cached_hud_items.size() * 2 < prev_cached_count);
                    if (suspicious_drop) {
                        next_hud_scan_tick = now + 110;
                    } else {
                        pending_hud_refresh = false;
                    }
                } else if (hud_scan_attempts < 4) {
                    // Auto-retry while wheel is held (handles slow HUD fade-in during FPS drops or momentary glare).
                    next_hud_scan_tick = now + 95;
                } else {
                    pending_hud_refresh = false;
                }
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
        RunHudScanNow(fg, false);
    }
};

}  // namespace

int WINAPI wWinMain(HINSTANCE hinst, HINSTANCE, PWSTR cmd_line, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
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
    app.db_path = app.base_dir / L"data" / L"stratagems.json";
    app.icon_cache_dir = app.base_dir / L"data" / L"icon_cache";
    app.debug_capture_dir = app.base_dir / L"debug_captures";
    app.html_path = app.base_dir / L"ui" / L"index.html";

    std::string err;
    if (!hd2::LoadConfigFile(app.config_path, app.cfg, err)) {
        hd2::SaveConfigFile(app.config_path, app.cfg, err);
    }
    if (!app.db.LoadFromFile(app.db_path, err)) {
        app.AddLog(app.Tr("初始战备库未找到，将在联网后自动从 Wiki 同步",
                          "Local stratagem database not found; will sync from Wiki once online"));
    } else {
        const std::string count_str = std::to_string(app.db.Entries().size());
        app.AddLog(app.IsEn() ? ("Loaded local stratagem database: " + count_str + " entries")
                              : ("已加载本地战备库: " + count_str + " 条"));
    }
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
        // Non-interactive smoke test: verify config, DB, overlay render, hook lifecycle, and clean COM shutdown.
        app.active_items = app.BuildLoadout4Plus6Items();
        app.tracker.Configure(static_cast<int>(app.active_items.size()), app.cfg.wheel_deadzone_px, app.cfg.wheel_max_radius_px);
        app.tracker.AddDelta(50.0f, -50.0f);
        app.wheel_active = true;
        app.wheel_preview_mode = true;
        app.RenderWheel();
        Sleep(80);
        app.overlay.Hide();
        app.input.Shutdown();
        app.overlay.Shutdown();
        app.capturer.ReleaseDuplication();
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
    app.CloseWheel(false, false);
    app.settings_wnd.Shutdown();
    app.tray.Destroy();
    app.input.Shutdown();
    app.overlay.Shutdown();
    app.capturer.ReleaseDuplication();

    if (single_mutex) {
        ReleaseMutex(single_mutex);
        CloseHandle(single_mutex);
    }
    return 0;
}
