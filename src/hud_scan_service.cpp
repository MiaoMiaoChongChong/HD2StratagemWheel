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
        hud_release_session_req_ = false;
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

void HudScanService::SubmitHudScan(HudScanRequest req) {
    {
        std::lock_guard<std::mutex> lk(hud_mtx_);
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

void HudScanService::RequestReleaseCaptureSession() {
    {
        std::lock_guard<std::mutex> lk(hud_mtx_);
        hud_release_session_req_ = true;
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

    auto wait_until_capture_deadline = [&](uint64_t expected_session,
                                           std::chrono::steady_clock::time_point target_tp) -> bool {
        while (true) {
            if (hud_stop_atomic_.load(std::memory_order_acquire)) return false;
            if (active_wheel_session_id_.load(std::memory_order_acquire) != expected_session) return false;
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

    while (true) {
        HudScanRequest req{};
        LoadoutScanRequest lreq{};
        bool do_scan = false;
        bool do_loadout = false;
        bool do_release_session = false;
        {
            std::unique_lock<std::mutex> lk(hud_mtx_);
            hud_cv_.wait(lk, [&]() {
                return hud_stop_ || hud_req_pending_ || loadout_req_pending_ || hud_release_session_req_;
            });
            if (hud_stop_) break;
            if (hud_release_session_req_) {
                hud_release_session_req_ = false;
                do_release_session = true;
            }
            if (hud_req_pending_) {
                req = std::move(pending_hud_req_);
                hud_req_pending_ = false;
                do_scan = true;
            } else if (loadout_req_pending_) {
                lreq = std::move(pending_loadout_req_);
                loadout_req_pending_ = false;
                do_loadout = true;
            }
        }

        if (do_release_session) {
            worker_cap.ReleaseCaptureSession();
        }

        if (do_loadout) {
            // F8 loadout screen is always a dark Hellpod UI; use GdiSafe directly without
            // disturbing the persistent HUD WGC HDR session or allocating a 4K staging buffer.
            const auto cap = worker_cap.CaptureFullFrame(lreq.fg_wnd, CaptureBackend::GdiSafe);
            LoadoutScanResponse lresp{};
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

        if (req.from_wheel_open && req.has_capture_not_before) {
            const bool ready = wait_until_capture_deadline(req.wheel_session_id, req.capture_not_before);
            const bool still_allowed = ready &&
                                       (!req.only_in_game || InputEngine::IsForegroundHelldivers2());
            if (!still_allowed) {
                HudScanResponse cancel_resp{};
                cancel_resp.wheel_session_id = req.wheel_session_id;
                cancel_resp.from_wheel_open = true;
                cancel_resp.cancelled = true;
                cancel_resp.capture_attempted = false;
                cancel_resp.attempt_num = req.attempt_num;
                {
                    std::lock_guard<std::mutex> lk(hud_mtx_);
                    completed_hud_resps_.push_back(std::move(cancel_resp));
                }
                if (notify_.hwnd && notify_.wm_hud_scan_done) {
                    ::PostMessageW(notify_.hwnd, notify_.wm_hud_scan_done, 0, 0);
                }
                continue;
            }
        }

        if (req.backend == CaptureBackend::GdiSafe) {
            worker_cap.ReleaseCaptureSession();
        }

        const auto cap_start_tp = std::chrono::steady_clock::now();
        const uint64_t cap_start_tick = ::GetTickCount64();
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

        bool run_phase2_cooldown = false;
        HudGridInfo phase2_grid{};
        std::vector<float> phase2_ready_cys;
        std::vector<std::string> phase2_ready_ids;
        std::vector<StratagemColor> phase2_ready_colors;

        if (resp.cap_ok && req.db) {
            resp.rec = worker_rec.Recognize(cap.image, cap.full_width, cap.full_height,
                                            *req.db, req.force_disruptor_mode);

            if (req.read_cooldowns && !resp.rec.hud_sliding_in && !resp.rec.disruptor_detected &&
                resp.rec.grid.valid && req.cooldown_candidates && !req.cooldown_candidates->empty()) {
                run_phase2_cooldown = true;
                phase2_grid = resp.rec.grid;
                phase2_ready_cys = resp.rec.item_row_cys;
                phase2_ready_ids.reserve(resp.rec.items.size());
                phase2_ready_colors.reserve(resp.rec.items.size());
                for (const auto& it : resp.rec.items) {
                    phase2_ready_ids.push_back(it.stratagem_id);
                    phase2_ready_colors.push_back(it.color);
                }
            }

            if (req.save_debug_capture) {
                const uint64_t now_tick = ::GetTickCount64();
                const int n_items = static_cast<int>(resp.rec.items.size());
                const bool should_save = req.from_wheel_open ||
                                         ((now_tick - last_poll_debug_save_tick_) >= 3000 &&
                                          (n_items == 0 || n_items != last_poll_debug_item_count_));
                if (should_save) {
                    if (!req.from_wheel_open) {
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
                            it.min_arrow_score,
                        });
                    }
                    queue_debug = true;
                }
            }
        }

        // Phase 1: Deliver ready stratagems to main thread IMMEDIATELY (0ms added to stratagem callability!).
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
                    [&](const std::string& rid) { return rid == c.stratagem_id; });
                if (!already_ready) {
                    active_cands.push_back(c);
                }
            }
            if (!active_cands.empty()) {
                static const std::unordered_map<std::string, int> kEmptySlots;
                const auto& slots_map = req.known_hud_slots ? *req.known_hud_slots : kEmptySlots;
                HudCooldownScanResponse cd_resp{};
                cd_resp.wheel_session_id = req.wheel_session_id;
                cd_resp.from_wheel_open = req.from_wheel_open;
                cd_resp.capture_start_tick = cap_start_tick;
                cd_resp.result = worker_cd_reader.Analyze(
                    cap.image, phase2_grid,
                    phase2_ready_cys, phase2_ready_ids, phase2_ready_colors,
                    active_cands, slots_map);
                if (cd_resp.result.ok && !cd_resp.result.rows.empty()) {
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
        bool has_icon_job = false;
        bool has_debug_job = false;
        {
            std::unique_lock<std::mutex> lk(debug_mtx_);
            debug_cv_.wait(lk, [&]() {
                return debug_stop_ || !icon_save_queue_.empty() || !debug_save_queue_.empty();
            });
            if (debug_stop_) break;
            if (!icon_save_queue_.empty()) {
                icon_job = std::move(icon_save_queue_.front());
                icon_save_queue_.pop_front();
                has_icon_job = true;
            } else if (!debug_save_queue_.empty()) {
                job = std::move(debug_save_queue_.front());
                debug_save_queue_.pop_front();
                has_debug_job = true;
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
        if (!has_debug_job) continue;

        try {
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
                    {"item_count", job.items.size()},
                    {"items", std::move(items_arr)},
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
            {
                std::lock_guard<std::mutex> lk(debug_mtx_);
                debug_done_events_.push_back(std::move(ev));
            }
            if (notify_.hwnd && notify_.wm_debug_save_done) {
                ::PostMessageW(notify_.hwnd, notify_.wm_debug_save_done, 0, 0);
            }
        } catch (...) {
        }
    }
}

}  // namespace hd2
