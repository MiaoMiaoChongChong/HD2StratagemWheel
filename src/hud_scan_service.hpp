#pragma once

#include "capture.hpp"
#include "hud_cooldown_reader.hpp"
#include "hud_recognizer.hpp"
#include "loadout_auto_equip.hpp"
#include "loadout_recognizer.hpp"
#include "stratagem_db.hpp"
#include "types.hpp"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace hd2 {

struct LoadoutScanRequest {
    uint64_t generation = 0;
    HWND fg_wnd = nullptr;
    CaptureBackend backend = CaptureBackend::GdiSafe;
    RectI anchor_rect{};
    UiLanguage language = UiLanguage::ZhCn;
    std::shared_ptr<const StratagemDatabase> db;
    std::shared_ptr<const LoadoutRecognizer> loadout_rec;
};

struct LoadoutScanResponse {
    uint64_t generation = 0;
    bool cap_ok = false;
    std::string cap_error;
    LoadoutScanResult res;
};

struct IconSaveJob {
    std::string stratagem_id;
    std::filesystem::path path;
    BgraImage image;
    uint64_t cache_gen = 0;
};

struct HudScanRequest {
    uint64_t generation = 0;
    uint64_t wheel_session_id = 0;
    uint64_t wheel_opened_tick = 0;
    bool has_wheel_opened_tp = false;
    std::chrono::steady_clock::time_point wheel_opened_tp{};
    std::chrono::steady_clock::time_point capture_not_before{};
    HWND fg_wnd = nullptr;
    CaptureBackend backend = CaptureBackend::GdiSafe;
    bool from_wheel_open = false;
    bool is_disruptor_call_capture = false;  // Timed post-wipe capture for a deferred Disruptor call after CloseWheel
    uint64_t disruptor_call_id = 0;
    bool verify_disruptor_stable = false;    // Perform 38ms double-frame anti-wipe confirmation when Disruptor detected
    bool only_in_game = true;
    int attempt_num = 0;
    bool save_debug_capture = false;
    bool force_disruptor_mode = false;
    float roi_w = 0.26f;
    float roi_h = 0.66f;
    int hud_settle_delay_ms = 130;
    std::shared_ptr<const StratagemDatabase> db;
    std::shared_ptr<const std::vector<HudIconCandidate>> icon_candidates;
    // Phase-2 async cooldown calibration inputs (runs AFTER Phase-1 ready items are delivered; 0ms call delay).
    bool read_cooldowns = false;
    std::shared_ptr<const std::vector<HudCooldownCandidate>> cooldown_candidates;
    std::shared_ptr<const std::unordered_map<std::string, int>> known_hud_slots;
};

struct HudCooldownScanResponse {
    uint64_t generation = 0;
    uint64_t wheel_session_id = 0;
    bool from_wheel_open = false;
    uint64_t capture_start_tick = 0;
    HudCooldownScanResult result;
};

struct HudScanResponse {
    uint64_t generation = 0;
    uint64_t wheel_session_id = 0;
    bool from_wheel_open = false;
    bool is_disruptor_call_capture = false;
    uint64_t disruptor_call_id = 0;
    bool cancelled = false;
    bool capture_attempted = false;
    uint64_t capture_start_tick = 0;
    std::chrono::steady_clock::time_point capture_start_tp{};
    double settle_waited_ms = 0.0;
    int attempt_num = 0;
    bool used_hdr = false;
    bool cap_ok = false;
    double cap_elapsed_ms = 0.0;
    double cap_setup_ms = 0.0;
    double warmup_ms = 0.0;
    std::string cap_error;
    bool disruptor_double_frame_verified = false;
    bool disruptor_wipe_observed = false;
    uint64_t observed_wipe_start_tick = 0;
    HudRecognitionResult rec;

    bool HasCallableItems() const noexcept {
        return !cancelled && cap_ok && rec.ok && !rec.items.empty() && !rec.wipe_in_progress_detected;
    }

    // A sliding menu can leave just the tail of the previous code on the second frame.
    // Only an open wheel can confirm a sharp drop with a further scan.
    bool DeferWheelDrop(bool current_open) const noexcept {
        if (!from_wheel_open) return false;
        if (!current_open || attempt_num == 1) return true;
        return attempt_num == 2 && std::none_of(rec.items.begin(), rec.items.end(),
                                                [](const WheelItem& item) { return item.db_verified; });
    }
};

// Only phase 1 can verify a preview. Its result may arrive after release or during
// the next opening. A background poll has a timestamp but no wheel session.
struct HudCacheVerification {
    uint64_t captured_tick = 0;
    uint64_t wheel_session = 0;
    bool missed_once = false;

    void Observe(const HudScanResponse& resp) noexcept {
        if (resp.cancelled) return;
        if (resp.HasCallableItems()) {
            captured_tick = resp.capture_start_tick;
            wheel_session = resp.wheel_session_id;
            missed_once = false;
            return;
        }
        if (missed_once || resp.rec.wipe_in_progress_detected || resp.is_disruptor_call_capture) {
            captured_tick = 0;
            wheel_session = 0;
        }
        missed_once = true;
    }

    bool VerifiedFor(uint64_t session) const noexcept {
        return session != 0 && wheel_session == session;
    }
};

// The previous call's activation banner can be the only visible row while the
// next menu slides in. Keep its preview local to this opening. Two misses still
// invalidate HudCacheVerification for subsequent openings.
struct HudFollowupPreview {
    static constexpr uint64_t kReopenMs = 1500;
    static constexpr uint64_t kSettleMs = 700;

    uint64_t verified_tick = 0;
    bool activating = false;

    static bool IsImmediateReopen(uint64_t previous_session, uint64_t sent_tick,
                                  uint64_t session, uint64_t opened_tick) noexcept {
        return previous_session != 0 && previous_session + 1 == session && sent_tick != 0 &&
               opened_tick >= sent_tick && opened_tick - sent_tick <= kReopenMs;
    }

    void ObserveStatus(const std::vector<HudCooldownObservation>& rows, std::string_view previous_id) {
        // Empty grid slots over bright scenery can look like untimed activations.
        // Ignore them only alongside the previous ID, or for a single obscured icon.
        activating = false;
        bool matched = false;
        for (const auto& row : rows) {
            if (row.kind != HudRowTimerKind::InboundOrActive) return;
            if (row.matched_stratagem_id.empty()) {
                if (row.seconds_remaining >= 0) return;
                continue;
            }
            if (row.matched_stratagem_id != previous_id) return;
            matched = true;
        }
        activating = matched || rows.size() == 1;
    }

    bool RetryWhileOpening(const HudScanResponse& resp, uint64_t held_ms) {
        if (!verified_tick || held_ms >= kSettleMs || !resp.cap_ok || !resp.rec.items.empty() ||
            resp.rec.red_header_detected || resp.rec.disruptor_detected || resp.rec.wipe_in_progress_detected) {
            *this = {};
            return false;
        }
        if (resp.rec.hud_sliding_in) activating = true;
        // A detected slide on attempt 2 already gets a faster retry in the normal scheduler.
        return (resp.attempt_num == 2 && !resp.rec.hud_sliding_in) || (resp.attempt_num == 3 && activating);
    }

    bool CanUseFor(const WheelItem& item, std::string_view previous_id, uint64_t held_ms,
                   bool require_live_check = false) const {
        // Phase 2 can still be in flight when the player releases. Only a pending
        // selection that must pass a new live check may proceed without its hint.
        return verified_tick && (activating || require_live_check) && held_ms < kSettleMs && item.stratagem_id != previous_id &&
               !item.scrambled_live && IsPinnableMissionStratagem(item);
    }
};

// A quick selection is bound to a HUD session and a code, never a sector index.
struct PendingHudSelection {
    enum class Decision { Ignore, Retry, Confirm, Reject };
    uint64_t session = 0;
    uint64_t selected_tick = 0;
    uint64_t deadline = 0;
    HWND window = nullptr;
    WheelItem target;

    static uint64_t Deadline(uint64_t opened, uint64_t selected, int settle_ms) noexcept {
        // Leave room for a last check on a late release or a longer configured settle.
        return std::max(opened + std::max<uint64_t>(450, settle_ms + 150), selected + 150);
    }

    Decision Check(const HudScanResponse& scan, uint64_t now) const {
        if (!session || !scan.from_wheel_open || scan.wheel_session_id != session) return Decision::Ignore;
        const auto& hud = scan.rec;
        if (now >= deadline || scan.cancelled || !scan.cap_ok || hud.red_header_detected ||
            hud.disruptor_detected || hud.wipe_in_progress_detected || scan.disruptor_wipe_observed) {
            return Decision::Reject;
        }
        if (!scan.HasCallableItems() || hud.hud_sliding_in) return Decision::Retry;
        for (const auto& item : hud.items) {
            if (item.stratagem_id != target.stratagem_id) continue;
            if (item.scrambled_live || item.unknown_new || IsWheelItemBlockedByCooldown(item) ||
                item.code.empty() || item.code != target.code) return Decision::Reject;
            if (!item.db_verified || item.fuzzy_repaired) return Decision::Retry;
            return Decision::Confirm;
        }
        // A sliding frame sometimes contains just a stray, unidentified tail.
        const bool partial = hud.pre_recognized_mid_slide || std::none_of(hud.items.begin(), hud.items.end(),
            [](const WheelItem& item) { return item.db_verified; });
        return partial ? Decision::Retry : Decision::Reject;
    }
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
    bool scrambled_live = false;
    float min_arrow_score = 0.0f;
};

struct DebugCooldownRowSummary {
    std::string kind;
    int seconds_remaining = -1;
    std::string matched_id;
    float icon_match_score = 0.0f;
    float assign_score = 0.0f;
    bool from_preload = false;
};

struct DebugCaptureJob {
    bool from_wheel_open = false;
    bool used_hdr = false;
    CaptureBackend configured_backend = CaptureBackend::GdiSafe;
    int full_width = 0;
    int full_height = 0;
    double capture_ms = 0.0;
    double recognize_ms = 0.0;
    int hud_settle_delay_ms = 130;
    uint64_t wheel_held_ms = 0;
    int scan_pixels = 0;
    int mask_pixels = 0;
    float mean_lum = 0.0f;
    int p50_lum = 0;
    int p90_lum = 0;
    int p99_lum = 0;
    int detected_arrow_blobs = 0;
    int candidate_rows = 0;
    bool auto_disruptor_detected = false;
    bool disruptor_detected = false;
    bool red_header_detected = false;
    bool wipe_in_progress_detected = false;
    bool disruptor_double_frame_verified = false;
    bool disruptor_wipe_observed = false;
    int crisp_unknown_rows = 0;
    int color_conflict_rows = 0;
    int icon_code_conflict_rows = 0;
    int crisp_clean_exact_rows = 0;
    BgraImage image;
    std::vector<DebugItemSummary> items;
    std::vector<HudDebugBlob> debug_blobs;
    std::vector<DebugCooldownRowSummary> cooldown_rows;
};

struct DebugSaveDoneEvent {
    std::string backend_tag;
    size_t item_count = 0;
    int detected_blobs = 0;
    double mask_ratio = 0.0;
    int p90_lum = 0;
    std::string stem;
    int total_debug_files = 0;
    bool auto_equip = false;
};

struct HudScanServiceNotify {
    HWND hwnd = nullptr;
    UINT wm_hud_scan_done = 0;
    UINT wm_hud_cooldown_done = 0;
    UINT wm_loadout_scan_done = 0;
    UINT wm_debug_save_done = 0;
    UINT wm_icon_saved = 0;
};

// Owns the two dedicated background worker threads:
// 1. HUD/Loadout capture & recognition thread (high-res settle wait, zero UI/hook blocking)
// 2. Low-priority PNG icon saver & debug capture archiver thread
class HudScanService {
public:
    HudScanService() = default;
    ~HudScanService();

    HudScanService(const HudScanService&) = delete;
    HudScanService& operator=(const HudScanService&) = delete;

    void ConfigureDebugDir(std::filesystem::path debug_capture_dir);
    void Start(const HudScanServiceNotify& notify);
    void Stop();

    void SetActiveWheelSession(uint64_t session_id);
    void SetActiveDisruptorCall(uint64_t call_id);
    void SubmitHudScan(HudScanRequest req);
    void SubmitLoadoutScan(LoadoutScanRequest req);
    void RequestCaptureWarmup(HWND game, float roi_w, float roi_h);
    void RequestReleaseCaptureSession();
    void RequestResetGridHint();

    std::deque<HudScanResponse> DrainHudResponses();
    std::deque<HudCooldownScanResponse> DrainCooldownResponses();
    std::deque<LoadoutScanResponse> DrainLoadoutResponses();

    void EnqueueIconSave(std::string stratagem_id, std::filesystem::path path, BgraImage image);
    std::vector<std::string> DrainSavedIconIds();
    int ClearIconCacheSafe(LoadoutRecognizer& rec, const std::filesystem::path& icon_cache_dir, int& out_remaining);

    void EnqueueAutoEquipCapture(AutoEquipDebugTask save);
    void EnqueueDebugCapture(DebugCaptureJob job);
    std::deque<DebugSaveDoneEvent> DrainDebugSaveEvents();

    int CountDebugCaptureFiles() const;
    int ClearDebugCaptures(int& out_remaining);
    static int CountIconCacheFiles(const std::filesystem::path& icon_cache_dir);

private:
    void CancelHudScanLocked(const HudScanRequest& req);
    void HudWorkerLoop();
    void DebugWorkerLoop();
    void PublishDebugSave(DebugSaveDoneEvent ev, uint64_t generation);
    int CountDebugCaptureFilesUnlocked() const;
    void PruneOldDebugCapturesUnlocked(size_t max_keep) const;

    HudScanServiceNotify notify_{};
    std::filesystem::path debug_capture_dir_;

    // Worker 1: HUD / Loadout capture & recognition
    std::mutex hud_mtx_;
    std::condition_variable hud_cv_;
    bool hud_stop_ = false;
    std::atomic<bool> hud_stop_atomic_{false};
    std::atomic<uint64_t> active_wheel_session_id_{0};
    std::atomic<uint64_t> active_disruptor_call_id_{0};
    HANDLE hud_wait_wake_event_ = nullptr;
    bool hud_req_pending_ = false;
    bool loadout_req_pending_ = false;
    struct WarmupRequest {
        HWND game = nullptr;
        float roi_w = 0;
        float roi_h = 0;
    } pending_warmup_;
    bool hud_release_session_req_ = false;
    bool hud_reset_grid_hint_req_ = false;
    HudScanRequest pending_hud_req_{};
    LoadoutScanRequest pending_loadout_req_{};
    std::deque<HudScanResponse> completed_hud_resps_;
    std::deque<HudCooldownScanResponse> completed_cooldown_resps_;
    std::deque<LoadoutScanResponse> completed_loadout_resps_;
    uint64_t last_poll_debug_save_tick_ = 0;
    int last_poll_debug_item_count_ = -1;
    std::thread hud_thread_;

    // Worker 2: Icon PNG save & debug capture archival
    std::mutex debug_mtx_;
    std::condition_variable debug_cv_;
    mutable std::mutex debug_fs_mtx_;
    std::mutex icon_fs_mtx_;
    std::atomic<uint64_t> icon_cache_gen_{0};
    bool debug_stop_ = false;
    std::deque<IconSaveJob> icon_save_queue_;
    std::vector<std::string> saved_icon_ids_;
    std::deque<DebugCaptureJob> debug_save_queue_;
    std::deque<AutoEquipDebugTask> auto_equip_saves_;
    // Clearing takes both locks. Queue and filesystem work can each read under their own lock.
    uint64_t debug_generation_ = 0;
    std::deque<DebugSaveDoneEvent> debug_done_events_;
    std::thread debug_thread_;
};

}  // namespace hd2
