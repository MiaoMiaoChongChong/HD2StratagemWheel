#include "hud_scan_service.hpp"

#include "app_runtime_utils.hpp"
#include "input_engine.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <fstream>

namespace hd2 {

HudScanService::~HudScanService() {
    Stop();
}

void HudScanService::ConfigureDebugDir(std::filesystem::path debug_capture_dir) {
    std::lock_guard<std::mutex> lk(debug_fs_mtx_);
    debug_capture_dir_ = std::move(debug_capture_dir);
}

void HudScanService::Start(const HudScanServiceNotify& notify) {
    Stop();
    notify_ = notify;
    hud_stop_atomic_.store(false, std::memory_order_release);
    if (!hud_wait_wake_event_) {
        hud_wait_wake_event_ = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    {
        std::lock_guard<std::mutex> lk(hud_mtx_);
        hud_stop_ = false;
        hud_req_pending_ = false;
        loadout_req_pending_ = false;
        pending_warmup_ = {};
        hud_release_session_req_ = false;
        hud_reset_grid_hint_req_ = false;
    }
    {
        std::lock_guard<std::mutex> lk(debug_mtx_);
        debug_stop_ = false;
    }
    hud_thread_ = std::thread(&HudScanService::HudWorkerLoop, this);
    debug_thread_ = std::thread(&HudScanService::DebugWorkerLoop, this);
}

void HudScanService::Stop() {
    hud_stop_atomic_.store(true, std::memory_order_release);
    if (hud_wait_wake_event_) ::SetEvent(hud_wait_wake_event_);
    {
        std::lock_guard<std::mutex> lk(hud_mtx_);
        hud_stop_ = true;
        hud_req_pending_ = false;
        loadout_req_pending_ = false;
    }
    hud_cv_.notify_all();
    if (hud_thread_.joinable()) hud_thread_.join();
    if (hud_wait_wake_event_) {
        ::CloseHandle(hud_wait_wake_event_);
        hud_wait_wake_event_ = nullptr;
    }

    {
        std::lock_guard<std::mutex> lk(debug_mtx_);
        debug_stop_ = true;
        icon_save_queue_.clear();
        debug_save_queue_.clear();
    }
    debug_cv_.notify_all();
    if (debug_thread_.joinable()) debug_thread_.join();
}

void HudScanService::SetActiveWheelSession(uint64_t session_id) {
    active_wheel_session_id_.store(session_id, std::memory_order_release);
    if (hud_wait_wake_event_) ::SetEvent(hud_wait_wake_event_);
}

void HudScanService::SetActiveDisruptorCall(uint64_t call_id) {
    active_disruptor_call_id_.store(call_id, std::memory_order_release);
    if (hud_wait_wake_event_) ::SetEvent(hud_wait_wake_event_);
}

void HudScanService::CancelHudScanLocked(const HudScanRequest& req) {
    HudScanResponse resp{};
    resp.generation = req.generation;
    resp.wheel_session_id = req.wheel_session_id;
    resp.from_wheel_open = req.from_wheel_open;
    resp.is_disruptor_call_capture = req.is_disruptor_call_capture;
    resp.disruptor_call_id = req.disruptor_call_id;
    resp.cancelled = true;
    resp.attempt_num = req.attempt_num;
    completed_hud_resps_.push_back(std::move(resp));
    if (notify_.hwnd && notify_.wm_hud_scan_done) {
        ::PostMessageW(notify_.hwnd, notify_.wm_hud_scan_done, 0, 0);
    }
}

void HudScanService::SubmitHudScan(HudScanRequest req) {
    {
        std::lock_guard<std::mutex> lk(hud_mtx_);
        // Deferred Disruptor work may preempt a wheel scan before the worker takes it.
        // The main thread still needs the completion to release its in-flight flag.
        if (hud_req_pending_) CancelHudScanLocked(pending_hud_req_);
        pending_hud_req_ = std::move(req);
        hud_req_pending_ = true;
    }
    hud_cv_.notify_one();
}

void HudScanService::SubmitLoadoutScan(LoadoutScanRequest req) {
    {
        std::lock_guard<std::mutex> lk(hud_mtx_);
        pending_loadout_req_ = std::move(req);
        loadout_req_pending_ = true;
    }
    hud_cv_.notify_one();
}

void HudScanService::RequestCaptureWarmup(HWND game, float roi_w, float roi_h) {
    {
        std::lock_guard<std::mutex> lk(hud_mtx_);
        pending_warmup_ = {game, roi_w, roi_h};
    }
    hud_cv_.notify_one();
}

void HudScanService::RequestReleaseCaptureSession() {
    {
        std::lock_guard<std::mutex> lk(hud_mtx_);
        pending_warmup_ = {};
        hud_release_session_req_ = true;
    }
    hud_cv_.notify_one();
}

void HudScanService::RequestResetGridHint() {
    {
        std::lock_guard<std::mutex> lk(hud_mtx_);
        hud_reset_grid_hint_req_ = true;
    }
    hud_cv_.notify_one();
}

std::deque<HudScanResponse> HudScanService::DrainHudResponses() {
    std::deque<HudScanResponse> out;
    std::lock_guard<std::mutex> lk(hud_mtx_);
    out.swap(completed_hud_resps_);
    return out;
}

std::deque<HudCooldownScanResponse> HudScanService::DrainCooldownResponses() {
    std::deque<HudCooldownScanResponse> out;
    std::lock_guard<std::mutex> lk(hud_mtx_);
    out.swap(completed_cooldown_resps_);
    return out;
}

std::deque<LoadoutScanResponse> HudScanService::DrainLoadoutResponses() {
    std::deque<LoadoutScanResponse> out;
    std::lock_guard<std::mutex> lk(hud_mtx_);
    out.swap(completed_loadout_resps_);
    return out;
}

void HudScanService::EnqueueIconSave(std::string stratagem_id, std::filesystem::path path, BgraImage image) {
    if (path.empty() || image.Empty()) return;
    const uint64_t gen = icon_cache_gen_.load(std::memory_order_acquire);
    {
        std::lock_guard<std::mutex> lk(debug_mtx_);
        if (debug_stop_) return;
        icon_save_queue_.push_back({std::move(stratagem_id), std::move(path), std::move(image), gen});
    }
    debug_cv_.notify_one();
}

std::vector<std::string> HudScanService::DrainSavedIconIds() {
    std::vector<std::string> out;
    std::lock_guard<std::mutex> lk(debug_mtx_);
    out.swap(saved_icon_ids_);
    return out;
}

int HudScanService::ClearIconCacheSafe(LoadoutRecognizer& rec,
                                       const std::filesystem::path& icon_cache_dir,
                                       int& out_remaining) {
    icon_cache_gen_.fetch_add(1, std::memory_order_acq_rel);
    {
        // Drain queued async writes before deleting files so deleted PNGs are never resurrected.
        std::lock_guard<std::mutex> lk(debug_mtx_);
        icon_save_queue_.clear();
        saved_icon_ids_.clear();
    }
    std::lock_guard<std::mutex> fs_lk(icon_fs_mtx_);
    const int removed = rec.ClearIconCache(icon_cache_dir);
    out_remaining = CountIconCacheFiles(icon_cache_dir);
    return removed;
}

void HudScanService::EnqueueAutoEquipCapture(AutoEquipDebugTask save) {
    {
        std::lock_guard<std::mutex> lk(debug_mtx_);
        // Bound the number of retained full-resolution frames across consecutive F9 runs.
        if (debug_stop_ || auto_equip_saves_.size() >= 8) return;
        auto_equip_saves_.push_back(std::move(save));
    }
    debug_cv_.notify_one();
}

void HudScanService::EnqueueDebugCapture(DebugCaptureJob job) {
    {
        std::lock_guard<std::mutex> lk(debug_mtx_);
        if (debug_stop_) return;
        while (debug_save_queue_.size() >= 2) debug_save_queue_.pop_front();
        debug_save_queue_.push_back(std::move(job));
    }
    debug_cv_.notify_one();
}

std::deque<DebugSaveDoneEvent> HudScanService::DrainDebugSaveEvents() {
    std::deque<DebugSaveDoneEvent> out;
    std::lock_guard<std::mutex> lk(debug_mtx_);
    out.swap(debug_done_events_);
    return out;
}

int HudScanService::CountIconCacheFiles(const std::filesystem::path& icon_cache_dir) {
    std::error_code ec;
    if (!std::filesystem::exists(icon_cache_dir, ec) || ec) return 0;
    int n = 0;
    for (std::filesystem::directory_iterator it(icon_cache_dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code f_ec;
        if (it->is_regular_file(f_ec) && !f_ec && it->path().extension() == L".png") ++n;
    }
    return n;
}

int HudScanService::CountDebugCaptureFilesUnlocked() const {
    std::error_code ec;
    if (debug_capture_dir_.empty() || !std::filesystem::exists(debug_capture_dir_, ec) || ec) return 0;
    int n = 0;
    for (std::filesystem::directory_iterator it(debug_capture_dir_, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code f_ec;
        if (it->is_regular_file(f_ec) && !f_ec && it->path().extension() == L".png") ++n;
    }
    return n;
}

int HudScanService::CountDebugCaptureFiles() const {
    std::lock_guard<std::mutex> fs_lk(debug_fs_mtx_);
    return CountDebugCaptureFilesUnlocked();
}

int HudScanService::ClearDebugCaptures(int& out_remaining) {
    std::lock_guard<std::mutex> fs_lk(debug_fs_mtx_);
    {
        std::lock_guard<std::mutex> lk(debug_mtx_);
        ++debug_generation_;
        auto_equip_saves_.clear();
        debug_save_queue_.clear();
        debug_done_events_.clear();
    }
    int removed = 0;
    std::error_code ec;
    if (!debug_capture_dir_.empty() && std::filesystem::exists(debug_capture_dir_, ec) && !ec) {
        for (std::filesystem::directory_iterator it(debug_capture_dir_, ec), end; !ec && it != end; it.increment(ec)) {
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
    }
    out_remaining = CountDebugCaptureFilesUnlocked();
    return removed;
}

void HudScanService::PruneOldDebugCapturesUnlocked(size_t max_keep) const {
    std::error_code ec;
    if (debug_capture_dir_.empty() || !std::filesystem::exists(debug_capture_dir_, ec) || ec) return;
    std::vector<std::filesystem::path> pngs;
    for (std::filesystem::directory_iterator it(debug_capture_dir_, ec), end; !ec && it != end; it.increment(ec)) {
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

void HudScanService::HudWorkerLoop() {
    RoMtaScope ro_mta;
    FastScreenCapturer worker_cap;
    HudStratagemRecognizer worker_rec;
    HudCooldownReader worker_cd_reader;
    HANDLE wait_timer = CreateHudHighResWaitTimer();

    auto wait_until_capture_deadline = [&](bool is_disruptor_call,
                                           uint64_t expected_id,
                                           std::chrono::steady_clock::time_point target_tp) -> bool {
        while (true) {
            if (hud_stop_atomic_.load(std::memory_order_acquire)) return false;
            const uint64_t cur_id = is_disruptor_call
                                        ? active_disruptor_call_id_.load(std::memory_order_acquire)
                                        : active_wheel_session_id_.load(std::memory_order_acquire);
            if (cur_id != expected_id) return false;
            const auto now_tp = std::chrono::steady_clock::now();
            if (now_tp >= target_tp) return true;
            const auto rem_us = std::chrono::duration_cast<std::chrono::microseconds>(target_tp - now_tp).count();
            if (rem_us <= 400) {
                ::SwitchToThread();
                continue;
            }
            if (wait_timer && hud_wait_wake_event_) {
                LARGE_INTEGER due{};
                due.QuadPart = -rem_us * 10LL;
                if (::SetWaitableTimer(wait_timer, &due, 0, nullptr, nullptr, FALSE)) {
                    HANDLE handles[2] = {hud_wait_wake_event_, wait_timer};
                    const DWORD timeout_ms = static_cast<DWORD>(std::min<int64_t>(rem_us / 1000 + 50, 2000));
                    const DWORD wr = ::WaitForMultipleObjects(2, handles, FALSE, timeout_ms);
                    if (wr == WAIT_OBJECT_0) {
                        ::CancelWaitableTimer(wait_timer);
                    }
                    continue;
                }
            }
            if (hud_wait_wake_event_) {
                ::WaitForSingleObject(hud_wait_wake_event_, static_cast<DWORD>(std::max<int64_t>(1, rem_us / 1000)));
            } else {
                ::Sleep(static_cast<DWORD>(std::max<int64_t>(1, rem_us / 1000)));
            }
        }
    };

    double last_warmup_ms = 0;
    while (true) {
        WarmupRequest warmup{};
        HudScanRequest req{};
        LoadoutScanRequest lreq{};
        bool do_scan = false;
        bool do_loadout = false;
        bool do_release_session = false;
        bool do_reset_grid_hint = false;
        {
            std::unique_lock<std::mutex> lk(hud_mtx_);
            hud_cv_.wait(lk, [&]() {
                return hud_stop_ || hud_req_pending_ || loadout_req_pending_ ||
                       pending_warmup_.game || hud_release_session_req_ || hud_reset_grid_hint_req_;
            });
            if (hud_stop_) break;
            if (hud_release_session_req_) {
                hud_release_session_req_ = false;
                do_release_session = true;
            }
            if (hud_reset_grid_hint_req_) {
                hud_reset_grid_hint_req_ = false;
                do_reset_grid_hint = true;
            }
            if (hud_req_pending_) {
                req = std::move(pending_hud_req_);
                hud_req_pending_ = false;
                pending_warmup_ = {};
                do_scan = true;
            } else if (loadout_req_pending_) {
                lreq = std::move(pending_loadout_req_);
                loadout_req_pending_ = false;
                do_loadout = true;
            } else {
                warmup = pending_warmup_;
                pending_warmup_ = {};
            }
        }

        if (do_release_session) {
            worker_cap.ReleaseCaptureSession();
            last_warmup_ms = 0;
        }
        if (do_reset_grid_hint) {
            worker_rec.ResetGridHint();
        }

        // A very early Ctrl press can beat the idle warmup. Overlap setup with the
        // original absolute settle deadline, then recheck the session and focus below.
        if (do_scan && req.backend == CaptureBackend::WgcHdr &&
            req.from_wheel_open && req.attempt_num == 1 && !req.is_disruptor_call_capture &&
            req.wheel_session_id == active_wheel_session_id_.load() &&
            req.capture_not_before > std::chrono::steady_clock::now() && !worker_cap.HasWgcSession()) {
            warmup = {req.fg_wnd, req.roi_w, req.roi_h};
        }
        HWND foreground = nullptr;
        if (warmup.game && InputEngine::IsForegroundHelldivers2(&foreground) && foreground == warmup.game) {
            const auto start = std::chrono::steady_clock::now();
            worker_cap.PrepareHudCapture(warmup.game, warmup.roi_w, warmup.roi_h);
            last_warmup_ms = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - start).count();
            if (::GetForegroundWindow() != warmup.game) {
                worker_cap.ReleaseCaptureSession();
                last_warmup_ms = 0;
            }
        }

        if (do_loadout) {
            // F8 loadout screen is always a dark Hellpod UI; use GdiSafe directly without
            // disturbing the persistent HUD WGC HDR session or allocating a 4K staging buffer.
            const auto cap = worker_cap.CaptureFullFrame(lreq.fg_wnd, CaptureBackend::GdiSafe);
            LoadoutScanResponse lresp{};
            lresp.generation = lreq.generation;
            lresp.cap_ok = cap.ok && !cap.image.Empty();
            lresp.cap_error = cap.error;
            if (lresp.cap_ok && lreq.db && lreq.loadout_rec) {
                lresp.res = lreq.loadout_rec->RecognizeLoadout(
                    cap.image, lreq.anchor_rect, *lreq.db, lreq.language);
            }
            {
                std::lock_guard<std::mutex> lk(hud_mtx_);
                completed_loadout_resps_.push_back(std::move(lresp));
            }
            if (notify_.hwnd && notify_.wm_loadout_scan_done) {
                ::PostMessageW(notify_.hwnd, notify_.wm_loadout_scan_done, 0, 0);
            }
            continue;
        }

        if (!do_scan) continue;

        const bool timed_wait_req = (req.from_wheel_open || req.is_disruptor_call_capture);
        const uint64_t expected_wait_id = req.is_disruptor_call_capture ? req.disruptor_call_id : req.wheel_session_id;
        if (timed_wait_req) {
            const bool ready = wait_until_capture_deadline(req.is_disruptor_call_capture,
                                                           expected_wait_id,
                                                           req.capture_not_before);
            const bool still_allowed = ready &&
                                       (!req.only_in_game || InputEngine::IsForegroundHelldivers2());
            if (!still_allowed) {
                std::lock_guard<std::mutex> lk(hud_mtx_);
                CancelHudScanLocked(req);
                continue;
            }
        }

        if (req.backend == CaptureBackend::GdiSafe) {
            worker_cap.ReleaseCaptureSession();
            last_warmup_ms = 0;
        }

        auto cap_start_tp = std::chrono::steady_clock::now();
        uint64_t cap_start_tick = ::GetTickCount64();
        auto cap = worker_cap.CaptureHudRoi(req.fg_wnd, req.roi_w, req.roi_h, req.backend);
        HudScanResponse resp{};
        resp.generation = req.generation;
        resp.wheel_session_id = req.wheel_session_id;
        resp.from_wheel_open = req.from_wheel_open;
        resp.is_disruptor_call_capture = req.is_disruptor_call_capture;
        resp.disruptor_call_id = req.disruptor_call_id;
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
        resp.warmup_ms = last_warmup_ms;
        last_warmup_ms = 0;
        resp.cap_error = cap.error;

        bool queue_debug = false;
        DebugCaptureJob dbg{};

        bool run_phase2_cooldown = false;
        HudGridInfo phase2_grid{};
        std::vector<float> phase2_ready_cys;
        std::vector<std::string> phase2_ready_ids;
        std::vector<StratagemColor> phase2_ready_colors;

        if (resp.cap_ok && req.db) {
            const auto* icon_cands_ptr = req.icon_candidates ? req.icon_candidates.get() : nullptr;
            resp.rec = worker_rec.Recognize(cap.image, cap.full_width, cap.full_height,
                                            *req.db, req.force_disruptor_mode, icon_cands_ptr);

            // Anti-wipe double-frame confirmation for Cognitive Disruptor:
            // Each 2.004s scramble wipes arrows left-to-right over ~133..200ms (~22ms/col).
            // When phase is not yet locked (or a mid-wipe blank gap is seen), verify 38ms later:
            // - Matching codes => guaranteed clean settled frame (+38ms only on unlocked first scan)
            // - Mismatch or blank gap => caught wipe live! Lock phase and grab the crisp post-wipe frame (+195ms).
            auto codes_identical = [](const std::vector<WheelItem>& a, const std::vector<WheelItem>& b) -> bool {
                if (a.size() != b.size() || a.empty()) return false;
                for (size_t i = 0; i < a.size(); ++i) {
                    if (a[i].code != b[i].code) return false;
                }
                return true;
            };
            // Counts genuine arrow-code mutations across matching rows (ignoring mere row-count changes
            // during late HUD slide-in so settle frames never masquerade as live Cognitive Disruptor wipes!).
            auto count_code_diffs = [](const std::vector<WheelItem>& a, const std::vector<WheelItem>& b) -> int {
                if (a.empty() || b.empty()) return 0;
                if (a.size() == b.size()) {
                    int diffs = 0;
                    for (size_t i = 0; i < a.size(); ++i) {
                        if (a[i].code != b[i].code) ++diffs;
                    }
                    return diffs;
                }
                int id_diffs = 0;
                for (const auto& x : a) {
                    if (x.unknown_new || x.stratagem_id.empty()) continue;
                    for (const auto& y : b) {
                        if (!y.unknown_new && y.stratagem_id == x.stratagem_id) {
                            if (x.code != y.code) ++id_diffs;
                            break;
                        }
                    }
                }
                return id_diffs;
            };
            const bool need_anti_wipe =
                resp.rec.disruptor_detected && !resp.rec.hud_sliding_in &&
                (req.from_wheel_open || req.is_disruptor_call_capture) &&
                (resp.rec.wipe_in_progress_detected || (req.verify_disruptor_stable && resp.rec.ok && !resp.rec.items.empty()));
            if (need_anti_wipe) {
                if (resp.rec.wipe_in_progress_detected) {
                    const auto pre_items = resp.rec.items;
                    const uint64_t est_wipe_start = (cap_start_tick > 80ULL) ? (cap_start_tick - 80ULL) : cap_start_tick;
                    const auto settle_tp = std::chrono::steady_clock::now() + std::chrono::milliseconds(185);
                    if (wait_until_capture_deadline(req.is_disruptor_call_capture, expected_wait_id, settle_tp) &&
                        (!req.only_in_game || InputEngine::IsForegroundHelldivers2())) {
                        auto cap_post = worker_cap.CaptureHudRoi(req.fg_wnd, req.roi_w, req.roi_h, req.backend);
                        if (cap_post.ok && !cap_post.image.Empty()) {
                            const auto post_tp = std::chrono::steady_clock::now();
                            const uint64_t post_tick = ::GetTickCount64();
                            auto rec_post = worker_rec.Recognize(
                                cap_post.image, cap_post.full_width, cap_post.full_height,
                                *req.db, true, icon_cands_ptr);
                            if (rec_post.ok) {
                                // Only lock the 2.004s phase when at least one row's arrow sequence actually mutated;
                                // transient single-row occlusion (explosion/beam flash) must never spoof a live wipe.
                                const bool confirmed_wipe = count_code_diffs(pre_items, rec_post.items) >= 1;
                                if (confirmed_wipe) {
                                    resp.disruptor_wipe_observed = true;
                                    resp.observed_wipe_start_tick = est_wipe_start;
                                }
                                cap = std::move(cap_post);
                                cap_start_tp = post_tp;
                                cap_start_tick = post_tick;
                                resp.capture_start_tp = post_tp;
                                resp.capture_start_tick = post_tick;
                                resp.used_hdr = cap.used_hdr;
                                resp.cap_elapsed_ms = cap.elapsed_ms;
                                resp.rec = std::move(rec_post);
                                resp.disruptor_double_frame_verified = !resp.rec.wipe_in_progress_detected;
                            }
                        }
                    }
                } else {
                    const auto check_tp = std::chrono::steady_clock::now() + std::chrono::milliseconds(38);
                    if (wait_until_capture_deadline(req.is_disruptor_call_capture, expected_wait_id, check_tp) &&
                        (!req.only_in_game || InputEngine::IsForegroundHelldivers2())) {
                        auto cap2 = worker_cap.CaptureHudRoi(req.fg_wnd, req.roi_w, req.roi_h, req.backend);
                        if (cap2.ok && !cap2.image.Empty()) {
                            const auto tp2 = std::chrono::steady_clock::now();
                            const uint64_t tick2 = ::GetTickCount64();
                            auto rec2 = worker_rec.Recognize(
                                cap2.image, cap2.full_width, cap2.full_height,
                                *req.db, true, icon_cands_ptr);
                            if (rec2.disruptor_detected && rec2.ok && !rec2.wipe_in_progress_detected &&
                                codes_identical(resp.rec.items, rec2.items)) {
                                cap = std::move(cap2);
                                cap_start_tp = tp2;
                                cap_start_tick = tick2;
                                resp.capture_start_tp = tp2;
                                resp.capture_start_tick = tick2;
                                resp.used_hdr = cap.used_hdr;
                                resp.cap_elapsed_ms = cap.elapsed_ms;
                                resp.rec = std::move(rec2);
                                resp.disruptor_double_frame_verified = true;
                            } else if (rec2.disruptor_detected && !rec2.hud_sliding_in) {
                                const bool genuine_mutation =
                                    rec2.wipe_in_progress_detected ||
                                    (rec2.ok && count_code_diffs(resp.rec.items, rec2.items) >= 1);
                                if (genuine_mutation) {
                                    // The previous codes are already stale if the follow-up capture fails.
                                    resp.rec.wipe_in_progress_detected = true;
                                    // Codes mutated within 38ms -> wait 195ms for wipe to settle, then VERIFY that
                                    // the post-wipe codes truly differ from cap1 before locking the 2.004s phase!
                                    const auto pre_items = resp.rec.items;
                                    const uint64_t est_wipe_start =
                                        (cap_start_tick > 50ULL) ? (cap_start_tick - 50ULL) : cap_start_tick;
                                    const auto settle_tp = std::chrono::steady_clock::now() + std::chrono::milliseconds(195);
                                    if (wait_until_capture_deadline(req.is_disruptor_call_capture, expected_wait_id, settle_tp) &&
                                        (!req.only_in_game || InputEngine::IsForegroundHelldivers2())) {
                                        auto cap3 = worker_cap.CaptureHudRoi(req.fg_wnd, req.roi_w, req.roi_h, req.backend);
                                        if (cap3.ok && !cap3.image.Empty()) {
                                            const auto tp3 = std::chrono::steady_clock::now();
                                            const uint64_t tick3 = ::GetTickCount64();
                                            auto rec3 = worker_rec.Recognize(
                                                cap3.image, cap3.full_width, cap3.full_height,
                                                *req.db, true, icon_cands_ptr);
                                            if (rec3.ok) {
                                                // Never lock phase on a false wipe where post-frame matches pre-frame!
                                                if (count_code_diffs(pre_items, rec3.items) >= 1) {
                                                    resp.disruptor_wipe_observed = true;
                                                    resp.observed_wipe_start_tick = est_wipe_start;
                                                }
                                                cap = std::move(cap3);
                                                cap_start_tp = tp3;
                                                cap_start_tick = tick3;
                                                resp.capture_start_tp = tp3;
                                                resp.capture_start_tick = tick3;
                                                resp.used_hdr = cap.used_hdr;
                                                resp.cap_elapsed_ms = cap.elapsed_ms;
                                                resp.rec = std::move(rec3);
                                                resp.disruptor_double_frame_verified = !resp.rec.wipe_in_progress_detected;
                                            }
                                        }
                                    }
                                } else if (rec2.ok && rec2.items.size() >= resp.rec.items.size()) {
                                    // Row count settled (e.g. 6->7 on late slide-in) without any code mutation:
                                    // adopt the fuller settled frame without falsely locking phase!
                                    cap = std::move(cap2);
                                    cap_start_tp = tp2;
                                    cap_start_tick = tick2;
                                    resp.capture_start_tp = tp2;
                                    resp.capture_start_tick = tick2;
                                    resp.used_hdr = cap.used_hdr;
                                    resp.cap_elapsed_ms = cap.elapsed_ms;
                                    resp.rec = std::move(rec2);
                                }
                            }
                        }
                    }
                }
            }

            // Phase-2 cooldown calibration runs in BOTH normal and Cognitive Disruptor modes
            // (in-game footage confirms MM:SS cooldown timers & icons stay completely unscrambled!).
            if (req.read_cooldowns && !req.is_disruptor_call_capture && !resp.rec.hud_sliding_in &&
                resp.rec.grid.valid && req.cooldown_candidates && !req.cooldown_candidates->empty()) {
                run_phase2_cooldown = true;
                phase2_grid = resp.rec.grid;
                phase2_ready_cys = resp.rec.item_row_cys;
                phase2_ready_ids.reserve(resp.rec.items.size());
                phase2_ready_colors.reserve(resp.rec.items.size());
                for (const auto& it : resp.rec.items) {
                    phase2_ready_ids.push_back(it.unknown_new ? std::string() : it.stratagem_id);
                    phase2_ready_colors.push_back(it.color);
                }
            }

            if (req.save_debug_capture) {
                const uint64_t now_tick = ::GetTickCount64();
                const int n_items = static_cast<int>(resp.rec.items.size());
                const bool should_save = req.from_wheel_open || req.is_disruptor_call_capture ||
                                         ((now_tick - last_poll_debug_save_tick_) >= 3000 &&
                                          (n_items == 0 || n_items != last_poll_debug_item_count_));
                if (should_save) {
                    if (!req.from_wheel_open && !req.is_disruptor_call_capture) {
                        last_poll_debug_save_tick_ = now_tick;
                        last_poll_debug_item_count_ = n_items;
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
                    dbg.auto_disruptor_detected = resp.rec.auto_disruptor_detected;
                    dbg.disruptor_detected = resp.rec.disruptor_detected;
                    dbg.red_header_detected = resp.rec.red_header_detected;
                    dbg.wipe_in_progress_detected = resp.rec.wipe_in_progress_detected;
                    dbg.disruptor_double_frame_verified = resp.disruptor_double_frame_verified;
                    dbg.disruptor_wipe_observed = resp.disruptor_wipe_observed;
                    dbg.crisp_unknown_rows = resp.rec.crisp_unknown_rows;
                    dbg.color_conflict_rows = resp.rec.color_conflict_rows;
                    dbg.icon_code_conflict_rows = resp.rec.icon_code_conflict_rows;
                    dbg.crisp_clean_exact_rows = resp.rec.crisp_clean_exact_rows;
                    dbg.debug_blobs = std::move(resp.rec.debug_blobs);
                    dbg.items.reserve(resp.rec.items.size());
                    for (const auto& it : resp.rec.items) {
                        dbg.items.push_back({
                            it.stratagem_id,
                            it.name_zh,
                            it.name_en,
                            CodeToString(it.code),
                            ColorToString(it.color),
                            it.db_verified,
                            it.fuzzy_repaired,
                            it.unknown_new,
                            it.scrambled_live,
                            it.min_arrow_score,
                        });
                    }
                    queue_debug = true;
                }
            }
        }

        // Phase 1: Deliver ready stratagems to main thread IMMEDIATELY (0ms added to stratagem callability!).
        resp.cap_setup_ms = cap.setup_ms;
        {
            std::lock_guard<std::mutex> lk(hud_mtx_);
            completed_hud_resps_.push_back(std::move(resp));
        }
        if (notify_.hwnd && notify_.wm_hud_scan_done) {
            ::PostMessageW(notify_.hwnd, notify_.wm_hud_scan_done, 0, 0);
        }

        // Phase 2: Reuse the exact same captured ROI on the background worker to calibrate MM:SS cooldowns!
        if (run_phase2_cooldown && !hud_stop_atomic_.load(std::memory_order_acquire)) {
            std::vector<HudCooldownCandidate> active_cands;
            active_cands.reserve(req.cooldown_candidates->size());
            for (const auto& c : *req.cooldown_candidates) {
                const bool already_ready = std::any_of(
                    phase2_ready_ids.begin(), phase2_ready_ids.end(),
                    [&](const std::string& rid) { return !rid.empty() && rid == c.stratagem_id; });
                if (!already_ready) {
                    active_cands.push_back(c);
                }
            }
            if (!active_cands.empty()) {
                static const std::unordered_map<std::string, int> kEmptySlots;
                const auto& slots_map = req.known_hud_slots ? *req.known_hud_slots : kEmptySlots;
                HudCooldownScanResponse cd_resp{};
                cd_resp.generation = req.generation;
                cd_resp.wheel_session_id = req.wheel_session_id;
                cd_resp.from_wheel_open = req.from_wheel_open;
                cd_resp.capture_start_tick = cap_start_tick;
                cd_resp.result = worker_cd_reader.Analyze(
                    cap.image, phase2_grid,
                    phase2_ready_cys, phase2_ready_ids, phase2_ready_colors,
                    active_cands, slots_map);
                if (cd_resp.result.ok && !cd_resp.result.rows.empty()) {
                    if (queue_debug) {
                        auto kind_str = [](HudRowTimerKind k) -> const char* {
                            switch (k) {
                                case HudRowTimerKind::Cooldown:        return "cooldown";
                                case HudRowTimerKind::InboundOrActive: return "inbound_or_active";
                                case HudRowTimerKind::Depleted:        return "depleted";
                                case HudRowTimerKind::AirDefenseBlocked: return "air_defense_blocked";
                                default:                               return "none";
                            }
                        };
                        for (const auto& r : cd_resp.result.rows) {
                            dbg.cooldown_rows.push_back({
                                kind_str(r.kind),
                                r.seconds_remaining,
                                r.matched_stratagem_id,
                                r.icon_match_score,
                                r.assign_score,
                                r.matched_from_preload,
                            });
                        }
                    }
                    {
                        std::lock_guard<std::mutex> lk(hud_mtx_);
                        completed_cooldown_resps_.push_back(std::move(cd_resp));
                    }
                    if (notify_.hwnd && notify_.wm_hud_cooldown_done) {
                        ::PostMessageW(notify_.hwnd, notify_.wm_hud_cooldown_done, 0, 0);
                    }
                }
            }
        }

        if (queue_debug) {
            dbg.image = std::move(cap.image);
            EnqueueDebugCapture(std::move(dbg));
        }
    }

    if (wait_timer) ::CloseHandle(wait_timer);
    worker_cap.ReleaseCaptureSession();
    worker_cap.ReleaseGdiCache();
}

void HudScanService::DebugWorkerLoop() {
    ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    RoMtaScope ro_mta;
    FastScreenCapturer png_saver;

    while (true) {
        IconSaveJob icon_job{};
        DebugCaptureJob job{};
        AutoEquipDebugTask save_equip;
        uint64_t generation = 0;
        bool has_icon_job = false;
        {
            std::unique_lock<std::mutex> lk(debug_mtx_);
            debug_cv_.wait(lk, [&]() {
                return debug_stop_ || !icon_save_queue_.empty() || !debug_save_queue_.empty() || !auto_equip_saves_.empty();
            });
            // Stop drains accepted F9 screenshots after the producer has joined.
            if (debug_stop_ && auto_equip_saves_.empty()) break;
            generation = debug_generation_;
            if (!icon_save_queue_.empty()) {
                icon_job = std::move(icon_save_queue_.front());
                icon_save_queue_.pop_front();
                has_icon_job = true;
            } else if (!debug_save_queue_.empty()) {
                job = std::move(debug_save_queue_.front());
                debug_save_queue_.pop_front();
            } else {
                save_equip = std::move(auto_equip_saves_.front());
                auto_equip_saves_.pop_front();
            }
        }

        if (has_icon_job) {
            try {
                bool saved = false;
                {
                    std::lock_guard<std::mutex> fs_lk(icon_fs_mtx_);
                    if (icon_job.cache_gen == icon_cache_gen_.load(std::memory_order_acquire)) {
                        std::string save_err;
                        saved = png_saver.SavePng(icon_job.image, icon_job.path, save_err);
                    }
                }
                if (saved && !icon_job.stratagem_id.empty()) {
                    {
                        std::lock_guard<std::mutex> lk(debug_mtx_);
                        saved_icon_ids_.push_back(std::move(icon_job.stratagem_id));
                    }
                    if (notify_.hwnd && notify_.wm_icon_saved) {
                        ::PostMessageW(notify_.hwnd, notify_.wm_icon_saved, 0, 0);
                    }
                }
            } catch (...) {
            }
            continue;
        }
        try {
            if (save_equip) {
                std::lock_guard<std::mutex> fs_lk(debug_fs_mtx_);
                if (generation != debug_generation_) continue;
                save_equip(png_saver);
                DebugSaveDoneEvent ev{};
                ev.auto_equip = true;
                ev.total_debug_files = CountDebugCaptureFilesUnlocked();
                PublishDebugSave(std::move(ev), generation);
                continue;
            }
            const std::string ts = TimeStampFileCompact();
            const std::string backend_tag = job.used_hdr ? "wgc_hdr" : "gdi";
            const std::string stem = "hud_" + ts + "_" + backend_tag +
                                     "_items" + std::to_string(job.items.size()) +
                                     "_blobs" + std::to_string(job.detected_arrow_blobs);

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
                    {"scrambled_live", it.scrambled_live},
                    {"min_arrow_score", it.min_arrow_score},
                });
            }

            nlohmann::json cd_arr = nlohmann::json::array();
            for (const auto& cr : job.cooldown_rows) {
                cd_arr.push_back({
                    {"kind", cr.kind},
                    {"seconds_remaining", cr.seconds_remaining},
                    {"matched_id", cr.matched_id},
                    {"icon_match_score", cr.icon_match_score},
                    {"assign_score", cr.assign_score},
                    {"from_preload", cr.from_preload},
                });
            }

            nlohmann::json blobs_arr = nlohmann::json::array();
            for (const auto& b : job.debug_blobs) {
                blobs_arr.push_back({
                    {"x0", b.x0},
                    {"y0", b.y0},
                    {"x1", b.x1},
                    {"y1", b.y1},
                    {"dir", CodeToString({b.dir})},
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
                std::lock_guard<std::mutex> fs_lk(debug_fs_mtx_);
                if (generation != debug_generation_) continue;
                const auto png_path = debug_capture_dir_ / (stem + ".png");
                const auto json_path = debug_capture_dir_ / (stem + ".json");
                std::error_code ec;
                std::filesystem::create_directories(debug_capture_dir_, ec);
                std::string save_err;
                png_ok = png_saver.SavePng(job.image, png_path, save_err);

                nlohmann::json meta = {
                    {"timestamp", ts},
                    {"source", job.from_wheel_open ? "wheel_open" : "hud_poll"},
                    {"png_file", stem + ".png"},
                    {"png_saved", png_ok},
                    {"configured_backend", CaptureBackendToString(job.configured_backend)},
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
                    {"auto_disruptor_detected", job.auto_disruptor_detected},
                    {"disruptor_detected", job.disruptor_detected},
                    {"red_header_detected", job.red_header_detected},
                    {"wipe_in_progress_detected", job.wipe_in_progress_detected},
                    {"disruptor_double_frame_verified", job.disruptor_double_frame_verified},
                    {"disruptor_wipe_observed", job.disruptor_wipe_observed},
                    {"crisp_unknown_rows", job.crisp_unknown_rows},
                    {"color_conflict_rows", job.color_conflict_rows},
                    {"icon_code_conflict_rows", job.icon_code_conflict_rows},
                    {"crisp_clean_exact_rows", job.crisp_clean_exact_rows},
                    {"item_count", job.items.size()},
                    {"items", std::move(items_arr)},
                    {"cooldown_rows", std::move(cd_arr)},
                    {"debug_blobs", std::move(blobs_arr)},
                };

                std::ofstream ofs(json_path, std::ios::binary | std::ios::trunc);
                if (ofs) {
                    ofs << meta.dump(2);
                }

                PruneOldDebugCapturesUnlocked(40);
                total_files = CountDebugCaptureFilesUnlocked();
            }

            DebugSaveDoneEvent ev{};
            ev.backend_tag = backend_tag;
            ev.item_count = job.items.size();
            ev.detected_blobs = job.detected_arrow_blobs;
            ev.mask_ratio = mask_ratio;
            ev.p90_lum = job.p90_lum;
            ev.stem = stem;
            ev.total_debug_files = total_files;
            PublishDebugSave(std::move(ev), generation);
        } catch (...) {
        }
    }
}

void HudScanService::PublishDebugSave(DebugSaveDoneEvent ev, uint64_t generation) {
    {
        std::lock_guard<std::mutex> lk(debug_mtx_);
        if (debug_stop_ || generation != debug_generation_) return;
        debug_done_events_.push_back(std::move(ev));
    }
    if (notify_.hwnd && notify_.wm_debug_save_done) {
        ::PostMessageW(notify_.hwnd, notify_.wm_debug_save_done, 0, 0);
    }
}

}  // namespace hd2
