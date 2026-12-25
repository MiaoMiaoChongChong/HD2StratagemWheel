#pragma once

#include "capture.hpp"
#include "hud_cooldown_reader.hpp"
#include "hud_recognizer.hpp"
#include "loadout_recognizer.hpp"
#include "stratagem_db.hpp"
#include "types.hpp"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace hd2 {

struct LoadoutScanRequest {
    HWND fg_wnd = nullptr;
    CaptureBackend backend = CaptureBackend::GdiSafe;
    RectI anchor_rect{};
    UiLanguage language = UiLanguage::ZhCn;
    std::shared_ptr<const StratagemDatabase> db;
    std::shared_ptr<const LoadoutRecognizer> loadout_rec;
};

struct LoadoutScanResponse {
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
    uint64_t wheel_session_id = 0;
    uint64_t wheel_opened_tick = 0;
    bool has_wheel_opened_tp = false;
    std::chrono::steady_clock::time_point wheel_opened_tp{};
    bool has_capture_not_before = false;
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
    uint64_t wheel_session_id = 0;
    bool from_wheel_open = false;
    uint64_t capture_start_tick = 0;
    HudCooldownScanResult result;
};

struct HudScanResponse {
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
    std::string cap_error;
    bool disruptor_double_frame_verified = false;
    bool disruptor_wipe_observed = false;
    uint64_t observed_wipe_start_tick = 0;
    HudRecognitionResult rec;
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
    void RequestReleaseCaptureSession();
    void RequestResetGridHint();

    std::deque<HudScanResponse> DrainHudResponses();
    std::deque<HudCooldownScanResponse> DrainCooldownResponses();
    std::deque<LoadoutScanResponse> DrainLoadoutResponses();

    void EnqueueIconSave(std::string stratagem_id, std::filesystem::path path, BgraImage image);
    std::vector<std::string> DrainSavedIconIds();
    int ClearIconCacheSafe(LoadoutRecognizer& rec, const std::filesystem::path& icon_cache_dir, int& out_remaining);

    void EnqueueDebugCapture(DebugCaptureJob job);
    std::deque<DebugSaveDoneEvent> DrainDebugSaveEvents();

    int CountDebugCaptureFiles() const;
    int ClearDebugCaptures(int& out_remaining);
    static int CountIconCacheFiles(const std::filesystem::path& icon_cache_dir);

private:
    void HudWorkerLoop();
    void DebugWorkerLoop();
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
    std::deque<DebugSaveDoneEvent> debug_done_events_;
    std::thread debug_thread_;
};

}  // namespace hd2
