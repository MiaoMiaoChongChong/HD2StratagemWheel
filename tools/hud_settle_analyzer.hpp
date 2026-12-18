#pragma once

#include "hud_recognizer.hpp"
#include "types.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <map>
#include <numeric>
#include <sstream>
#include <string>
#include <vector>

namespace hd2::bench {

enum class ProbeMode : uint8_t {
    BurstTimeline = 0,
    SingleShot = 1,
};

enum class MatchGrade : uint8_t {
    Miss = 0,     // 0 items recognized
    Exact = 1,    // Exact same count, stratagem_id, code, and order as Ground Truth
    Partial = 2,  // 0 < items < GT, and every recognized item is an ordered subsequence of GT
    Wrong = 3,    // Any wrong ID/code, reordered, or extra spurious row
};

inline const char* MatchGradeToString(MatchGrade g) noexcept {
    switch (g) {
        case MatchGrade::Miss:    return "Miss";
        case MatchGrade::Exact:   return "Exact";
        case MatchGrade::Partial: return "Partial";
        case MatchGrade::Wrong:   return "Wrong";
    }
    return "Miss";
}

struct ItemSignature {
    std::string stratagem_id;
    std::string name_zh;
    std::string code;
    StratagemColor color = StratagemColor::Unknown;
    bool db_verified = false;
    bool fuzzy_repaired = false;
    bool unknown_new = false;
    float min_arrow_score = 0.0f;

    bool CoreEquals(const ItemSignature& other) const noexcept {
        return stratagem_id == other.stratagem_id && code == other.code;
    }
};

inline std::vector<ItemSignature> ExtractSignatures(const std::vector<WheelItem>& items) {
    std::vector<ItemSignature> out;
    out.reserve(items.size());
    for (const auto& it : items) {
        ItemSignature sig{};
        sig.stratagem_id = it.stratagem_id;
        sig.name_zh = !it.name_zh.empty() ? it.name_zh : it.display_name;
        sig.code = CodeToString(it.code);
        sig.color = it.color;
        sig.db_verified = it.db_verified;
        sig.fuzzy_repaired = it.fuzzy_repaired;
        sig.unknown_new = it.unknown_new;
        sig.min_arrow_score = it.min_arrow_score;
        out.push_back(std::move(sig));
    }
    return out;
}

inline MatchGrade ClassifyAgainstGroundTruth(const std::vector<ItemSignature>& obs,
                                             const std::vector<ItemSignature>& gt) noexcept {
    if (obs.empty()) return MatchGrade::Miss;
    if (gt.empty()) return MatchGrade::Wrong;

    if (obs.size() == gt.size()) {
        bool all_same = true;
        for (size_t i = 0; i < obs.size(); ++i) {
            if (!obs[i].CoreEquals(gt[i])) {
                all_same = false;
                break;
            }
        }
        return all_same ? MatchGrade::Exact : MatchGrade::Wrong;
    }

    if (obs.size() > gt.size()) {
        return MatchGrade::Wrong;
    }

    // Check whether obs is an ordered subsequence of gt (missing rows only, zero wrong IDs/codes).
    size_t gi = 0;
    for (const auto& o : obs) {
        while (gi < gt.size() && !o.CoreEquals(gt[gi])) {
            ++gi;
        }
        if (gi >= gt.size()) {
            return MatchGrade::Wrong;
        }
        ++gi;
    }
    return MatchGrade::Partial;
}

inline float ComputeMedian(std::vector<float> vals) {
    if (vals.empty()) return 0.0f;
    std::sort(vals.begin(), vals.end());
    const size_t n = vals.size();
    if ((n & 1u) != 0u) return vals[n / 2u];
    return 0.5f * (vals[n / 2u - 1u] + vals[n / 2u]);
}

inline double ComputePercentile(std::vector<double> vals, double pct) {
    if (vals.empty()) return 0.0;
    std::sort(vals.begin(), vals.end());
    if (vals.size() == 1) return vals.front();
    const double clamped = std::clamp(pct, 0.0, 100.0);
    const double pos = (clamped / 100.0) * static_cast<double>(vals.size() - 1);
    const size_t lo = static_cast<size_t>(std::floor(pos));
    const size_t hi = std::min(vals.size() - 1, lo + 1);
    const double frac = pos - static_cast<double>(lo);
    return vals[lo] * (1.0 - frac) + vals[hi] * frac;
}

// Estimates the full-resolution X coordinate of column-0 arrows from HudRecognitionResult::debug_blobs.
// Groups blobs into horizontal rows, takes each row's leftmost x0, and returns the median of the leftmost consensus cluster.
inline bool EstimateCol0X(const std::vector<HudDebugBlob>& blobs, int full_height, float& out_col0_x) {
    out_col0_x = 0.0f;
    if (blobs.empty()) return false;

    const float row_tol = std::max(12.0f, static_cast<float>(std::max(720, full_height)) * 0.015f);
    const float col_tol = std::max(14.0f, static_cast<float>(std::max(720, full_height)) * 0.014f);

    struct BlobRef {
        float x0 = 0.0f;
        float cy = 0.0f;
    };
    std::vector<BlobRef> sorted;
    sorted.reserve(blobs.size());
    for (const auto& b : blobs) {
        sorted.push_back({static_cast<float>(b.x0), 0.5f * static_cast<float>(b.y0 + b.y1)});
    }
    std::sort(sorted.begin(), sorted.end(), [](const BlobRef& a, const BlobRef& b) {
        return a.cy < b.cy;
    });

    struct RowGroup {
        float mean_cy = 0.0f;
        int count = 0;
        float min_x0 = 0.0f;
    };
    std::vector<RowGroup> rows;
    for (const auto& br : sorted) {
        if (!rows.empty() && std::fabs(br.cy - rows.back().mean_cy) <= row_tol) {
            auto& rg = rows.back();
            rg.mean_cy = (rg.mean_cy * static_cast<float>(rg.count) + br.cy) / static_cast<float>(rg.count + 1);
            rg.min_x0 = std::min(rg.min_x0, br.x0);
            ++rg.count;
        } else {
            rows.push_back({br.cy, 1, br.x0});
        }
    }

    std::vector<float> left_xs;
    for (const auto& rg : rows) {
        if (rg.count >= 2) left_xs.push_back(rg.min_x0);
    }
    if (left_xs.empty()) {
        for (const auto& rg : rows) left_xs.push_back(rg.min_x0);
    }
    if (left_xs.empty()) return false;

    std::sort(left_xs.begin(), left_xs.end());
    std::vector<std::vector<float>> clusters;
    for (float x : left_xs) {
        if (!clusters.empty() && std::fabs(x - ComputeMedian(clusters.back())) <= col_tol) {
            clusters.back().push_back(x);
        } else {
            clusters.push_back({x});
        }
    }
    size_t max_sz = 0;
    for (const auto& cl : clusters) max_sz = std::max(max_sz, cl.size());
    const size_t min_consensus = (max_sz <= 1) ? 1 : std::max<size_t>(2, (max_sz + 1) / 2);
    for (const auto& cl : clusters) {
        if (cl.size() >= min_consensus) {
            out_col0_x = ComputeMedian(cl);
            return true;
        }
    }
    out_col0_x = ComputeMedian(clusters.front());
    return true;
}

inline float ComputeIconMad(const BgraImage& a, const BgraImage& b) {
    if (a.Empty() || b.Empty() || a.width != b.width || a.height != b.height) return -1.0f;
    const size_t px_count = static_cast<size_t>(a.width) * static_cast<size_t>(a.height);
    if (px_count == 0 || a.bgra.size() < px_count * 4u || b.bgra.size() < px_count * 4u) return -1.0f;
    double sum = 0.0;
    for (size_t i = 0; i < px_count; ++i) {
        const size_t o = i * 4u;
        sum += std::abs(static_cast<int>(a.bgra[o + 0]) - static_cast<int>(b.bgra[o + 0]));
        sum += std::abs(static_cast<int>(a.bgra[o + 1]) - static_cast<int>(b.bgra[o + 1]));
        sum += std::abs(static_cast<int>(a.bgra[o + 2]) - static_cast<int>(b.bgra[o + 2]));
    }
    return static_cast<float>(sum / static_cast<double>(px_count * 3u));
}

inline float ComputeColorMatchRatio(const std::vector<ItemSignature>& obs,
                                    const std::vector<ItemSignature>& gt) {
    if (obs.empty() || gt.empty()) return 0.0f;
    int compared = 0;
    int matched = 0;
    size_t gi = 0;
    for (const auto& o : obs) {
        size_t found = gt.size();
        for (size_t k = gi; k < gt.size(); ++k) {
            if (o.CoreEquals(gt[k])) {
                found = k;
                break;
            }
        }
        if (found < gt.size()) {
            gi = found + 1;
            if (gt[found].color != StratagemColor::Unknown) {
                ++compared;
                if (o.color == gt[found].color) ++matched;
            }
        }
    }
    if (compared == 0) return 1.0f;
    return static_cast<float>(matched) / static_cast<float>(compared);
}

inline float SettleDxTolerancePx(int full_height) noexcept {
    return std::max(3.0f, static_cast<float>(std::max(720, full_height)) * 0.0022f);
}

struct FrameEvalSummary {
    int frame_index = 0;
    bool is_gt_probe_frame = false;  // Used in Single-Shot mode to distinguish tail GT frames from the test frame
    double t_call_ms = 0.0;
    double t_done_ms = 0.0;
    double cap_ms = 0.0;
    bool cap_ok = false;
    bool used_hdr = false;
    std::string cap_error;

    // Cold recognizer evaluation
    double rec_ms_cold = 0.0;
    int item_count_cold = 0;
    int blobs_cold = 0;
    int p90_lum = 0;
    bool disruptor_cold = false;
    bool has_col0_x_cold = false;
    float col0_x_cold = 0.0f;
    float min_arrow_score_cold = 0.0f;
    std::vector<ItemSignature> items_cold;

    // Warm recognizer evaluation (seeded with GT last_grid_)
    double rec_ms_warm = 0.0;
    int item_count_warm = 0;
    std::vector<ItemSignature> items_warm;

    // Comparison against trial Ground Truth
    MatchGrade grade_cold = MatchGrade::Miss;
    MatchGrade grade_warm = MatchGrade::Miss;
    bool settled_cold = false;
    bool dx_valid = false;
    float dx_from_gt_px = 0.0f;
    float icon_color_match_ratio = 0.0f;
    float icon_mad_from_gt = -1.0f;
    std::string saved_png_rel;
};

struct TrialRecord {
    int trial_id = 0;
    std::string timestamp;
    ProbeMode mode = ProbeMode::BurstTimeline;
    std::string requested_backend = "hdr";
    std::string actual_backend = "wgc_hdr";  // "wgc_hdr" or "gdi"
    int target_delay_ms = 0;                 // Single-Shot target delay (0 in Burst mode)
    double held_ms = 0.0;
    double gap_since_prev_trial_ms = -1.0;
    int full_width = 0;
    int full_height = 0;
    float hud_scale = 1.0f;

    bool valid_gt = false;
    std::string invalid_reason;
    bool gt_stable_consensus = false;
    int gt_agreeing_tail_frames = 0;
    bool has_gt_col0_x = false;
    float gt_col0_x = 0.0f;
    std::vector<ItemSignature> gt_items;

    // Key timeline milestones (Cold recognizer, in ms relative to open_key DOWN; < 0 if never reached)
    double first_any_call_ms = -1.0;
    double first_any_done_ms = -1.0;
    double first_exact_call_ms = -1.0;
    double first_exact_done_ms = -1.0;
    double first_exact_total_ms = -1.0;    // t_done + rec_ms_cold
    double first_settled_call_ms = -1.0;
    double first_settled_done_ms = -1.0;
    double first_settled_total_ms = -1.0;
    bool had_partial_frame = false;
    bool had_wrong_frame = false;

    std::vector<FrameEvalSummary> frames;
};

inline std::string BuildSignatureKey(const std::vector<ItemSignature>& items) {
    std::string key;
    for (size_t i = 0; i < items.size(); ++i) {
        if (i > 0) key.push_back('|');
        key += items[i].stratagem_id;
        key.push_back(':');
        key += items[i].code;
    }
    return key;
}

// Determines Ground Truth from tail frames, grades all frames, and computes trial milestones.
// Optional `frame_icons` (parallel to trial.frames, each containing per-item cropped icons) enables icon_mad calculation.
inline void FinalizeTrialAnalysis(TrialRecord& trial,
                                  const std::vector<std::vector<BgraImage>>* frame_icons = nullptr,
                                  double tail_min_call_ms = 230.0) {
    trial.valid_gt = false;
    trial.invalid_reason.clear();
    trial.gt_items.clear();
    trial.gt_stable_consensus = false;
    trial.gt_agreeing_tail_frames = 0;
    trial.has_gt_col0_x = false;
    trial.gt_col0_x = 0.0f;
    trial.first_any_call_ms = -1.0;
    trial.first_any_done_ms = -1.0;
    trial.first_exact_call_ms = -1.0;
    trial.first_exact_done_ms = -1.0;
    trial.first_exact_total_ms = -1.0;
    trial.first_settled_call_ms = -1.0;
    trial.first_settled_done_ms = -1.0;
    trial.first_settled_total_ms = -1.0;
    trial.had_partial_frame = false;
    trial.had_wrong_frame = false;

    if (trial.frames.empty()) {
        trial.invalid_reason = "no_frames";
        return;
    }

    // Collect candidate tail frames for Ground Truth consensus.
    std::vector<size_t> tail_indices;
    if (trial.mode == ProbeMode::SingleShot) {
        for (size_t i = 0; i < trial.frames.size(); ++i) {
            if (trial.frames[i].is_gt_probe_frame && !trial.frames[i].items_cold.empty()) {
                tail_indices.push_back(i);
            }
        }
    } else {
        for (size_t i = 0; i < trial.frames.size(); ++i) {
            if (trial.frames[i].t_call_ms >= tail_min_call_ms && !trial.frames[i].items_cold.empty()) {
                tail_indices.push_back(i);
            }
        }
    }

    if (tail_indices.empty()) {
        trial.invalid_reason = "no_hud_visible_in_tail";
        return;
    }

    // Vote on exact signature across tail frames; tie-break by larger item count, then latest frame.
    struct VoteBucket {
        std::vector<size_t> indices;
        size_t item_count = 0;
        size_t latest_idx = 0;
    };
    std::map<std::string, VoteBucket> votes;
    for (size_t idx : tail_indices) {
        const auto& f = trial.frames[idx];
        const std::string key = BuildSignatureKey(f.items_cold);
        auto& vb = votes[key];
        vb.indices.push_back(idx);
        vb.item_count = f.items_cold.size();
        vb.latest_idx = std::max(vb.latest_idx, idx);
    }

    const VoteBucket* best_vote = nullptr;
    for (const auto& [k, vb] : votes) {
        if (!best_vote ||
            vb.indices.size() > best_vote->indices.size() ||
            (vb.indices.size() == best_vote->indices.size() && vb.item_count > best_vote->item_count) ||
            (vb.indices.size() == best_vote->indices.size() && vb.item_count == best_vote->item_count &&
             vb.latest_idx > best_vote->latest_idx)) {
            best_vote = &vb;
        }
    }

    if (!best_vote || best_vote->indices.empty()) {
        trial.invalid_reason = "gt_vote_failed";
        return;
    }

    const size_t gt_rep_idx = best_vote->indices.back();
    trial.valid_gt = true;
    trial.gt_agreeing_tail_frames = static_cast<int>(best_vote->indices.size());
    trial.gt_stable_consensus = (best_vote->indices.size() >= 2) || (tail_indices.size() == 1);
    trial.gt_items = trial.frames[gt_rep_idx].items_cold;

    std::vector<float> gt_xs;
    for (size_t idx : best_vote->indices) {
        if (trial.frames[idx].has_col0_x_cold) {
            gt_xs.push_back(trial.frames[idx].col0_x_cold);
        }
    }
    if (!gt_xs.empty()) {
        trial.has_gt_col0_x = true;
        trial.gt_col0_x = ComputeMedian(gt_xs);
    }

    const float dx_tol = SettleDxTolerancePx(trial.full_height);

    // Grade every frame against GT.
    for (size_t i = 0; i < trial.frames.size(); ++i) {
        auto& f = trial.frames[i];
        f.grade_cold = ClassifyAgainstGroundTruth(f.items_cold, trial.gt_items);
        f.grade_warm = ClassifyAgainstGroundTruth(f.items_warm, trial.gt_items);
        f.icon_color_match_ratio = ComputeColorMatchRatio(f.items_cold, trial.gt_items);
        if (trial.has_gt_col0_x && f.has_col0_x_cold) {
            f.dx_valid = true;
            f.dx_from_gt_px = f.col0_x_cold - trial.gt_col0_x;
        } else {
            f.dx_valid = false;
            f.dx_from_gt_px = 0.0f;
        }
        f.settled_cold = (f.grade_cold == MatchGrade::Exact) &&
                         (!f.dx_valid || std::fabs(f.dx_from_gt_px) <= dx_tol) &&
                         (f.icon_color_match_ratio >= 0.99f);

        if (frame_icons && i < frame_icons->size() && gt_rep_idx < frame_icons->size() &&
            f.grade_cold == MatchGrade::Exact &&
            (*frame_icons)[i].size() == (*frame_icons)[gt_rep_idx].size() &&
            !(*frame_icons)[i].empty()) {
            double mad_sum = 0.0;
            int mad_cnt = 0;
            for (size_t k = 0; k < (*frame_icons)[i].size(); ++k) {
                const float mad = ComputeIconMad((*frame_icons)[i][k], (*frame_icons)[gt_rep_idx][k]);
                if (mad >= 0.0f) {
                    mad_sum += mad;
                    ++mad_cnt;
                }
            }
            if (mad_cnt > 0) {
                f.icon_mad_from_gt = static_cast<float>(mad_sum / static_cast<double>(mad_cnt));
            }
        }

        if (!f.is_gt_probe_frame) {
            if (f.grade_cold == MatchGrade::Partial) trial.had_partial_frame = true;
            if (f.grade_cold == MatchGrade::Wrong) trial.had_wrong_frame = true;
        }
    }

    // Compute Burst milestones: find earliest sustained Exact / Settled (does not regress immediately to Miss/Wrong).
    if (trial.mode == ProbeMode::BurstTimeline) {
        for (size_t i = 0; i < trial.frames.size(); ++i) {
            const auto& f = trial.frames[i];
            if (trial.first_any_call_ms < 0.0 && !f.items_cold.empty()) {
                trial.first_any_call_ms = f.t_call_ms;
                trial.first_any_done_ms = f.t_done_ms;
            }
            if (trial.first_exact_call_ms < 0.0 && f.grade_cold == MatchGrade::Exact) {
                bool stable_next = true;
                if (i + 1 < trial.frames.size() && trial.frames[i + 1].grade_cold != MatchGrade::Exact) {
                    stable_next = false;
                }
                if (stable_next) {
                    trial.first_exact_call_ms = f.t_call_ms;
                    trial.first_exact_done_ms = f.t_done_ms;
                    trial.first_exact_total_ms = f.t_done_ms + f.rec_ms_cold;
                }
            }
            if (trial.first_settled_call_ms < 0.0 && f.settled_cold) {
                bool stable_next = true;
                if (i + 1 < trial.frames.size() && !trial.frames[i + 1].settled_cold) {
                    stable_next = false;
                }
                if (stable_next) {
                    trial.first_settled_call_ms = f.t_call_ms;
                    trial.first_settled_done_ms = f.t_done_ms;
                    trial.first_settled_total_ms = f.t_done_ms + f.rec_ms_cold;
                }
            }
        }
    }
}

struct DelayBucketStats {
    int target_delay_ms = 0;
    int trials = 0;
    double avg_actual_call_ms = 0.0;
    int exact_cold = 0;
    int settled_cold = 0;
    int partial_cold = 0;
    int wrong_cold = 0;
    int miss_cold = 0;
    int exact_warm = 0;
    double avg_abs_dx_px = 0.0;
    int dx_samples = 0;
    double avg_cap_ms = 0.0;
    double avg_rec_ms = 0.0;
    double avg_total_ms = 0.0;
    double p90_total_ms = 0.0;

    double ExactColdPct() const noexcept { return trials > 0 ? 100.0 * exact_cold / trials : 0.0; }
    double ExactWarmPct() const noexcept { return trials > 0 ? 100.0 * exact_warm / trials : 0.0; }
    double SettledPct() const noexcept { return trials > 0 ? 100.0 * settled_cold / trials : 0.0; }
    double PartialPct() const noexcept { return trials > 0 ? 100.0 * partial_cold / trials : 0.0; }
    double WrongPct() const noexcept { return trials > 0 ? 100.0 * wrong_cold / trials : 0.0; }
    double MissPct() const noexcept { return trials > 0 ? 100.0 * miss_cold / trials : 0.0; }
};

struct FixedRetrySimStats {
    int settle_delay_ms = 0;
    int retry_gap_ms = 260;
    int trials = 0;
    int attempt1_exact = 0;
    int final_exact = 0;
    int final_partial = 0;
    int final_wrong = 0;
    int final_miss = 0;
    int retry_count = 0;
    double avg_total_ms = 0.0;
    double p90_total_ms = 0.0;

    double Attempt1ExactPct() const noexcept { return trials > 0 ? 100.0 * attempt1_exact / trials : 0.0; }
    double FinalExactPct() const noexcept { return trials > 0 ? 100.0 * final_exact / trials : 0.0; }
    double BadPct() const noexcept { return trials > 0 ? 100.0 * (final_partial + final_wrong) / trials : 0.0; }
};

struct EarlyStopSimStats {
    std::string name;
    int start_delay_ms = 0;
    bool require_two_matching = false;
    int trials = 0;
    int exact = 0;
    int partial = 0;
    int wrong = 0;
    int miss = 0;
    double avg_frames_used = 0.0;
    double avg_total_ms = 0.0;
    double p90_total_ms = 0.0;

    double ExactPct() const noexcept { return trials > 0 ? 100.0 * exact / trials : 0.0; }
    double BadPct() const noexcept { return trials > 0 ? 100.0 * (partial + wrong) / trials : 0.0; }
};

struct PercentileSummary {
    int n = 0;
    double min_v = 0.0;
    double p50 = 0.0;
    double p75 = 0.0;
    double p90 = 0.0;
    double p95 = 0.0;
    double max_v = 0.0;
    double mean = 0.0;
};

inline PercentileSummary SummarizeDistribution(const std::vector<double>& vals) {
    PercentileSummary s{};
    s.n = static_cast<int>(vals.size());
    if (vals.empty()) return s;
    auto sorted = vals;
    std::sort(sorted.begin(), sorted.end());
    s.min_v = sorted.front();
    s.max_v = sorted.back();
    s.p50 = ComputePercentile(sorted, 50.0);
    s.p75 = ComputePercentile(sorted, 75.0);
    s.p90 = ComputePercentile(sorted, 90.0);
    s.p95 = ComputePercentile(sorted, 95.0);
    const double sum = std::accumulate(sorted.begin(), sorted.end(), 0.0);
    s.mean = sum / static_cast<double>(sorted.size());
    return s;
}

struct BackendAggregateReport {
    std::string backend_name;
    int burst_trials = 0;
    int single_shot_trials = 0;
    int burst_trials_with_partial = 0;
    int burst_trials_with_wrong = 0;

    PercentileSummary first_exact_call;
    PercentileSummary first_exact_total;
    PercentileSummary first_settled_call;
    PercentileSummary first_settled_total;
    PercentileSummary cap_ms_dist;
    PercentileSummary rec_ms_dist;

    std::vector<DelayBucketStats> conservative_sweep;  // Burst: last frame with t_call <= D
    std::vector<FixedRetrySimStats> fixed_retry_sim;   // Burst: first frame with t_call >= D + 260ms retry on Miss
    std::vector<EarlyStopSimStats> early_stop_sim;     // Burst: WGC/continuous early-stop strategies
    std::vector<DelayBucketStats> single_shot_buckets; // Single-Shot mode: exact target_delay_ms groups
};

inline BackendAggregateReport BuildBackendAggregateReport(
    const std::vector<TrialRecord>& all_trials,
    const std::string& backend_name,
    const std::vector<int>& sweep_delays = {20, 40, 60, 80, 100, 120, 140, 160, 180, 200, 240}) {
    BackendAggregateReport rep{};
    rep.backend_name = backend_name;

    std::vector<const TrialRecord*> burst_list;
    std::vector<const TrialRecord*> single_list;
    std::vector<double> caps, recs;
    std::vector<double> fe_call, fe_tot, fs_call, fs_tot;

    for (const auto& t : all_trials) {
        if (!t.valid_gt || t.actual_backend != backend_name) continue;
        for (const auto& f : t.frames) {
            if (f.cap_ok) {
                caps.push_back(f.cap_ms);
                recs.push_back(f.rec_ms_cold);
            }
        }
        if (t.mode == ProbeMode::BurstTimeline) {
            burst_list.push_back(&t);
            if (t.had_partial_frame) ++rep.burst_trials_with_partial;
            if (t.had_wrong_frame) ++rep.burst_trials_with_wrong;
            if (t.first_exact_call_ms >= 0.0) {
                fe_call.push_back(t.first_exact_call_ms);
                fe_tot.push_back(t.first_exact_total_ms);
            }
            if (t.first_settled_call_ms >= 0.0) {
                fs_call.push_back(t.first_settled_call_ms);
                fs_tot.push_back(t.first_settled_total_ms);
            }
        } else {
            single_list.push_back(&t);
        }
    }

    rep.burst_trials = static_cast<int>(burst_list.size());
    rep.single_shot_trials = static_cast<int>(single_list.size());
    rep.first_exact_call = SummarizeDistribution(fe_call);
    rep.first_exact_total = SummarizeDistribution(fe_tot);
    rep.first_settled_call = SummarizeDistribution(fs_call);
    rep.first_settled_total = SummarizeDistribution(fs_tot);
    rep.cap_ms_dist = SummarizeDistribution(caps);
    rep.rec_ms_dist = SummarizeDistribution(recs);

    // 1. Conservative delay sweep on Burst trials: pick the latest frame with t_call_ms <= D.
    if (!burst_list.empty()) {
        for (int d : sweep_delays) {
            DelayBucketStats bs{};
            bs.target_delay_ms = d;
            std::vector<double> totals;
            double sum_call = 0.0, sum_cap = 0.0, sum_rec = 0.0, sum_dx = 0.0;
            for (const auto* t : burst_list) {
                const FrameEvalSummary* picked = nullptr;
                for (const auto& f : t->frames) {
                    if (f.t_call_ms <= static_cast<double>(d) + 0.5) {
                        picked = &f;
                    } else {
                        break;
                    }
                }
                if (!picked) continue;
                ++bs.trials;
                sum_call += picked->t_call_ms;
                sum_cap += picked->cap_ms;
                sum_rec += picked->rec_ms_cold;
                totals.push_back(picked->t_done_ms + picked->rec_ms_cold);
                if (picked->dx_valid) {
                    sum_dx += std::fabs(picked->dx_from_gt_px);
                    ++bs.dx_samples;
                }
                switch (picked->grade_cold) {
                    case MatchGrade::Exact:   ++bs.exact_cold; break;
                    case MatchGrade::Partial: ++bs.partial_cold; break;
                    case MatchGrade::Wrong:   ++bs.wrong_cold; break;
                    case MatchGrade::Miss:    ++bs.miss_cold; break;
                }
                if (picked->settled_cold) ++bs.settled_cold;
                if (picked->grade_warm == MatchGrade::Exact) ++bs.exact_warm;
            }
            if (bs.trials > 0) {
                bs.avg_actual_call_ms = sum_call / bs.trials;
                bs.avg_cap_ms = sum_cap / bs.trials;
                bs.avg_rec_ms = sum_rec / bs.trials;
                bs.avg_total_ms = std::accumulate(totals.begin(), totals.end(), 0.0) / bs.trials;
                bs.p90_total_ms = ComputePercentile(totals, 90.0);
                if (bs.dx_samples > 0) bs.avg_abs_dx_px = sum_dx / bs.dx_samples;
            }
            rep.conservative_sweep.push_back(bs);
        }

        // 2. Realistic strategy simulation: Current fixed delay + 260ms Miss retry (first frame with t_call >= D).
        const std::vector<int> sim_delays = {40, 60, 80, 100, 120, 140, 160, 180};
        for (int d : sim_delays) {
            FixedRetrySimStats st{};
            st.settle_delay_ms = d;
            st.retry_gap_ms = 260;
            std::vector<double> totals;
            for (const auto* t : burst_list) {
                const FrameEvalSummary* f1 = nullptr;
                for (const auto& f : t->frames) {
                    if (f.t_call_ms >= static_cast<double>(d)) {
                        f1 = &f;
                        break;
                    }
                }
                if (!f1) continue;
                ++st.trials;
                if (f1->grade_cold == MatchGrade::Exact) ++st.attempt1_exact;

                if (f1->grade_cold != MatchGrade::Miss) {
                    totals.push_back(f1->t_done_ms + f1->rec_ms_cold);
                    switch (f1->grade_cold) {
                        case MatchGrade::Exact:   ++st.final_exact; break;
                        case MatchGrade::Partial: ++st.final_partial; break;
                        case MatchGrade::Wrong:   ++st.final_wrong; break;
                        case MatchGrade::Miss:    ++st.final_miss; break;
                    }
                } else {
                    ++st.retry_count;
                    const double retry_at = f1->t_call_ms + static_cast<double>(st.retry_gap_ms);
                    const FrameEvalSummary* f2 = nullptr;
                    for (const auto& f : t->frames) {
                        if (f.t_call_ms >= retry_at) {
                            f2 = &f;
                            break;
                        }
                    }
                    if (f2) {
                        totals.push_back(f2->t_done_ms + f2->rec_ms_cold);
                        switch (f2->grade_cold) {
                            case MatchGrade::Exact:   ++st.final_exact; break;
                            case MatchGrade::Partial: ++st.final_partial; break;
                            case MatchGrade::Wrong:   ++st.final_wrong; break;
                            case MatchGrade::Miss:    ++st.final_miss; break;
                        }
                    } else {
                        // Burst ended before retry_at; steady-state GT was verified at tail, so estimate retry completion.
                        const double est_cap = rep.cap_ms_dist.n > 0 ? rep.cap_ms_dist.p50 : 20.0;
                        const double est_rec = rep.rec_ms_dist.n > 0 ? rep.rec_ms_dist.p50 : 4.0;
                        totals.push_back(retry_at + est_cap + est_rec);
                        ++st.final_exact;
                    }
                }
            }
            if (st.trials > 0) {
                st.avg_total_ms = std::accumulate(totals.begin(), totals.end(), 0.0) / st.trials;
                st.p90_total_ms = ComputePercentile(totals, 90.0);
            }
            rep.fixed_retry_sim.push_back(st);
        }

        // 3. Continuous Early-Stop strategy simulation on the same frame stream.
        struct EarlySpec {
            std::string name;
            int start_ms;
            bool confirm_two;
        };
        const std::vector<EarlySpec> specs = {
            {"1帧非空即停 (40ms起)", 40, false},
            {"1帧非空即停 (60ms起)", 60, false},
            {"1帧非空即停 (80ms起)", 80, false},
            {"连2帧一致停 (40ms起)", 40, true},
            {"连2帧一致停 (60ms起)", 60, true},
        };
        for (const auto& sp : specs) {
            EarlyStopSimStats es{};
            es.name = sp.name;
            es.start_delay_ms = sp.start_ms;
            es.require_two_matching = sp.confirm_two;
            std::vector<double> totals;
            int sum_frames = 0;
            for (const auto* t : burst_list) {
                int frames_used = 0;
                const FrameEvalSummary* chosen = nullptr;
                std::string prev_key;
                for (const auto& f : t->frames) {
                    if (f.t_call_ms < static_cast<double>(sp.start_ms)) continue;
                    ++frames_used;
                    if (!f.items_cold.empty()) {
                        if (!sp.confirm_two) {
                            chosen = &f;
                            break;
                        }
                        const std::string cur_key = BuildSignatureKey(f.items_cold);
                        if (!prev_key.empty() && cur_key == prev_key) {
                            chosen = &f;
                            break;
                        }
                        prev_key = cur_key;
                    } else {
                        prev_key.clear();
                    }
                }
                if (frames_used == 0) continue;
                ++es.trials;
                sum_frames += frames_used;
                if (!chosen) {
                    ++es.miss;
                    totals.push_back(t->frames.back().t_done_ms + t->frames.back().rec_ms_cold);
                } else {
                    totals.push_back(chosen->t_done_ms + chosen->rec_ms_cold);
                    switch (chosen->grade_cold) {
                        case MatchGrade::Exact:   ++es.exact; break;
                        case MatchGrade::Partial: ++es.partial; break;
                        case MatchGrade::Wrong:   ++es.wrong; break;
                        case MatchGrade::Miss:    ++es.miss; break;
                    }
                }
            }
            if (es.trials > 0) {
                es.avg_frames_used = static_cast<double>(sum_frames) / es.trials;
                es.avg_total_ms = std::accumulate(totals.begin(), totals.end(), 0.0) / es.trials;
                es.p90_total_ms = ComputePercentile(totals, 90.0);
            }
            rep.early_stop_sim.push_back(es);
        }
    }

    // 4. Single-Shot verification buckets (exact target_delay_ms, zero burst load).
    if (!single_list.empty()) {
        std::map<int, std::vector<const TrialRecord*>> by_delay;
        for (const auto* t : single_list) {
            by_delay[t->target_delay_ms].push_back(t);
        }
        for (const auto& [d, list] : by_delay) {
            DelayBucketStats bs{};
            bs.target_delay_ms = d;
            std::vector<double> totals;
            double sum_call = 0.0, sum_cap = 0.0, sum_rec = 0.0, sum_dx = 0.0;
            for (const auto* t : list) {
                const FrameEvalSummary* test_f = nullptr;
                for (const auto& f : t->frames) {
                    if (!f.is_gt_probe_frame) {
                        test_f = &f;
                        break;
                    }
                }
                if (!test_f) continue;
                ++bs.trials;
                sum_call += test_f->t_call_ms;
                sum_cap += test_f->cap_ms;
                sum_rec += test_f->rec_ms_cold;
                totals.push_back(test_f->t_done_ms + test_f->rec_ms_cold);
                if (test_f->dx_valid) {
                    sum_dx += std::fabs(test_f->dx_from_gt_px);
                    ++bs.dx_samples;
                }
                switch (test_f->grade_cold) {
                    case MatchGrade::Exact:   ++bs.exact_cold; break;
                    case MatchGrade::Partial: ++bs.partial_cold; break;
                    case MatchGrade::Wrong:   ++bs.wrong_cold; break;
                    case MatchGrade::Miss:    ++bs.miss_cold; break;
                }
                if (test_f->settled_cold) ++bs.settled_cold;
                if (test_f->grade_warm == MatchGrade::Exact) ++bs.exact_warm;
            }
            if (bs.trials > 0) {
                bs.avg_actual_call_ms = sum_call / bs.trials;
                bs.avg_cap_ms = sum_cap / bs.trials;
                bs.avg_rec_ms = sum_rec / bs.trials;
                bs.avg_total_ms = std::accumulate(totals.begin(), totals.end(), 0.0) / bs.trials;
                bs.p90_total_ms = ComputePercentile(totals, 90.0);
                if (bs.dx_samples > 0) bs.avg_abs_dx_px = sum_dx / bs.dx_samples;
            }
            rep.single_shot_buckets.push_back(bs);
        }
    }

    return rep;
}

inline std::string FormatReportText(const std::vector<TrialRecord>& all_trials,
                                    const std::string& header_meta) {
    std::ostringstream oss;
    char buf[512];

    oss << "====================================================================================\n";
    oss << "  HD2 战备栏展开延迟实机压测报告 (HD2HudSettleProbe)\n";
    oss << "====================================================================================\n";
    if (!header_meta.empty()) {
        oss << header_meta;
        if (header_meta.back() != '\n') oss << '\n';
    }

    int total_valid = 0;
    int total_invalid = 0;
    std::vector<std::string> backends;
    for (const auto& t : all_trials) {
        if (t.valid_gt) {
            ++total_valid;
            if (std::find(backends.begin(), backends.end(), t.actual_backend) == backends.end()) {
                backends.push_back(t.actual_backend);
            }
        } else {
            ++total_invalid;
        }
    }
    std::snprintf(buf, sizeof(buf), "总计采集试次: %d (有效: %d | 跳过/无战备栏: %d)\n",
                  static_cast<int>(all_trials.size()), total_valid, total_invalid);
    oss << buf;

    if (total_valid == 0) {
        oss << "\n尚无有效测试试次。请进游戏按住 Ctrl (>= 0.45 秒) 打开战备栏后再查看统计。\n";
        return oss.str();
    }

    for (const auto& bk : backends) {
        const auto rep = BuildBackendAggregateReport(all_trials, bk);
        oss << "\n------------------------------------------------------------------------------------\n";
        std::snprintf(buf, sizeof(buf), "后端: [%s]  |  连拍试次: %d  |  单点验证试次: %d\n",
                      bk.c_str(), rep.burst_trials, rep.single_shot_trials);
        oss << buf;
        oss << "------------------------------------------------------------------------------------\n";

        if (rep.cap_ms_dist.n > 0) {
            std::snprintf(buf, sizeof(buf),
                          "抓帧耗时 cap_ms : 均值=%5.1fms | P50=%5.1fms | P90=%5.1fms | 最小=%4.1fms | 最大=%5.1fms (n=%d)\n",
                          rep.cap_ms_dist.mean, rep.cap_ms_dist.p50, rep.cap_ms_dist.p90,
                          rep.cap_ms_dist.min_v, rep.cap_ms_dist.max_v, rep.cap_ms_dist.n);
            oss << buf;
            std::snprintf(buf, sizeof(buf),
                          "识别耗时 rec_ms : 均值=%5.1fms | P50=%5.1fms | P90=%5.1fms | 最小=%4.1fms | 最大=%5.1fms (n=%d)\n",
                          rep.rec_ms_dist.mean, rep.rec_ms_dist.p50, rep.rec_ms_dist.p90,
                          rep.rec_ms_dist.min_v, rep.rec_ms_dist.max_v, rep.rec_ms_dist.n);
            oss << buf;
        }

        if (rep.burst_trials > 0) {
            oss << "\n[一、单次按压里程碑分布 (越早越快，仅统计连拍试次)]\n";
            if (rep.first_exact_call.n > 0) {
                std::snprintf(buf, sizeof(buf),
                              "  首次全对发起时刻 (t_call)   : Min=%5.1f | P50=%5.1f | P75=%5.1f | P90=%5.1f | P95=%5.1f | Max=%5.1f ms\n",
                              rep.first_exact_call.min_v, rep.first_exact_call.p50, rep.first_exact_call.p75,
                              rep.first_exact_call.p90, rep.first_exact_call.p95, rep.first_exact_call.max_v);
                oss << buf;
                std::snprintf(buf, sizeof(buf),
                              "  首次全对出结果   (done+rec) : Min=%5.1f | P50=%5.1f | P75=%5.1f | P90=%5.1f | P95=%5.1f | Max=%5.1f ms\n",
                              rep.first_exact_total.min_v, rep.first_exact_total.p50, rep.first_exact_total.p75,
                              rep.first_exact_total.p90, rep.first_exact_total.p95, rep.first_exact_total.max_v);
                oss << buf;
            }
            if (rep.first_settled_call.n > 0) {
                std::snprintf(buf, sizeof(buf),
                              "  动画完全停稳     (t_call)   : Min=%5.1f | P50=%5.1f | P75=%5.1f | P90=%5.1f | P95=%5.1f | Max=%5.1f ms\n",
                              rep.first_settled_call.min_v, rep.first_settled_call.p50, rep.first_settled_call.p75,
                              rep.first_settled_call.p90, rep.first_settled_call.p95, rep.first_settled_call.max_v);
                oss << buf;
            }
            std::snprintf(buf, sizeof(buf),
                          "  过渡帧观察: 出现过漏行(Partial)的试次=%d/%d | 出现过错码(Wrong)的试次=%d/%d\n",
                          rep.burst_trials_with_partial, rep.burst_trials,
                          rep.burst_trials_with_wrong, rep.burst_trials);
            oss << buf;

            oss << "\n[二、各延迟档位识别率扫描 (保守下界口径: 取不晚于 D ms 发起的最近一帧，绝不虚高)]\n";
            oss << "  目标D  | 实均call | 冷全对% | 热全对% | 停稳%   | 漏行%  | 错码%  | 全空%  | 均|dx|  | 均总耗时\n";
            oss << "  -------+----------+---------+---------+---------+--------+--------+--------+---------+---------\n";
            for (const auto& bs : rep.conservative_sweep) {
                if (bs.trials == 0) continue;
                char dx_str[16];
                if (bs.dx_samples > 0) {
                    std::snprintf(dx_str, sizeof(dx_str), "%5.1fpx", bs.avg_abs_dx_px);
                } else {
                    std::snprintf(dx_str, sizeof(dx_str), "   N/A ");
                }
                std::snprintf(buf, sizeof(buf),
                              "  %4dms | %6.1fms | %6.1f%% | %6.1f%% | %6.1f%% | %5.1f%% | %5.1f%% | %5.1f%% | %s | %6.1fms\n",
                              bs.target_delay_ms, bs.avg_actual_call_ms,
                              bs.ExactColdPct(), bs.ExactWarmPct(), bs.SettledPct(),
                              bs.PartialPct(), bs.WrongPct(), bs.MissPct(),
                              dx_str,
                              bs.avg_total_ms);
                oss << buf;
            }

            oss << "\n[三、策略端到端模拟 (直接在同一批实机帧流上对比现行策略 vs 早停策略)]\n";
            oss << "  A. 现行策略 (等 D ms 后抓帧，若全空则 +260ms 重试):\n";
            oss << "     设定D  | 一次全对% | 最终全对% | 漏/错风险% | 触发重试 | 平均总耗时 | P90总耗时\n";
            oss << "     -------+-----------+-----------+------------+----------+------------+----------\n";
            for (const auto& st : rep.fixed_retry_sim) {
                if (st.trials == 0) continue;
                std::snprintf(buf, sizeof(buf),
                              "     %4dms |   %6.1f%% |   %6.1f%% |    %6.1f%% |   %2d/%-2d  |   %6.1fms |  %6.1fms\n",
                              st.settle_delay_ms, st.Attempt1ExactPct(), st.FinalExactPct(),
                              st.BadPct(), st.retry_count, st.trials, st.avg_total_ms, st.p90_total_ms);
                oss << buf;
            }

            oss << "\n  B. 连续逐帧早停策略 (从早时刻起逐帧尝试，命中即停，无 260ms 惩罚):\n";
            oss << "     策略名称             | 最终全对% | 漏/错风险% | 均抓帧数 | 平均总耗时 | P90总耗时\n";
            oss << "     ---------------------+-----------+------------+----------+------------+----------\n";
            for (const auto& es : rep.early_stop_sim) {
                if (es.trials == 0) continue;
                std::snprintf(buf, sizeof(buf),
                              "     %s |   %6.1f%% |    %6.1f%% |   %5.2f  |   %6.1fms |  %6.1fms\n",
                              es.name.c_str(), es.ExactPct(), es.BadPct(),
                              es.avg_frames_used, es.avg_total_ms, es.p90_total_ms);
                oss << buf;
            }

            // Recommendation line
            int rec95 = -1, rec100 = -1;
            for (const auto& bs : rep.conservative_sweep) {
                if (bs.trials > 0 && rec95 < 0 && bs.ExactColdPct() >= 95.0 && bs.PartialPct() + bs.WrongPct() <= 5.0) {
                    rec95 = bs.target_delay_ms;
                }
                if (bs.trials > 0 && rec100 < 0 && bs.exact_cold == bs.trials) {
                    rec100 = bs.target_delay_ms;
                }
            }
            oss << "\n  >> 自动结论参考 (基于保守下界口径):\n";
            std::snprintf(buf, sizeof(buf),
                          "     - 首次达到 >=95%% 完全正确: %s | 首次达到 100%% 完全正确: %s\n",
                          rec95 >= 0 ? (std::to_string(rec95) + "ms").c_str() : "未达到",
                          rec100 >= 0 ? (std::to_string(rec100) + "ms").c_str() : "未达到");
            oss << buf;
            if (rep.first_exact_call.n > 0) {
                std::snprintf(buf, sizeof(buf),
                              "     - 推荐单点复测焦点区间: %d ~ %d ms (按 F4 切单点模式可无干扰定锤验证)\n",
                              std::max(20, static_cast<int>(std::floor(rep.first_exact_call.p50 / 10.0) * 10)),
                              std::min(240, static_cast<int>(std::ceil((rep.first_exact_call.p95 + 15.0) / 10.0) * 10)));
                oss << buf;
            }
        }

        if (!rep.single_shot_buckets.empty()) {
            oss << "\n[四、单点精确验证结果 (零连拍负载，严格复现主程序单次抓帧)]\n";
            oss << "  目标D  | 样本 | 实均call | 冷全对% | 热全对% | 停稳%   | 漏行%  | 错码%  | 全空%  | 均cap  | 均rec | 均总耗时\n";
            oss << "  -------+------+----------+---------+---------+---------+--------+--------+--------+--------+-------+---------\n";
            for (const auto& bs : rep.single_shot_buckets) {
                std::snprintf(buf, sizeof(buf),
                              "  %4dms | %4d | %6.1fms | %6.1f%% | %6.1f%% | %6.1f%% | %5.1f%% | %5.1f%% | %5.1f%% | %5.1fms| %4.1fms| %6.1fms\n",
                              bs.target_delay_ms, bs.trials, bs.avg_actual_call_ms,
                              bs.ExactColdPct(), bs.ExactWarmPct(), bs.SettledPct(),
                              bs.PartialPct(), bs.WrongPct(), bs.MissPct(),
                              bs.avg_cap_ms, bs.avg_rec_ms, bs.avg_total_ms);
                oss << buf;
            }
        }
    }

    oss << "\n====================================================================================\n";
    oss << "  逐试次明细\n";
    oss << "====================================================================================\n";
    for (const auto& t : all_trials) {
        if (!t.valid_gt) {
            std::snprintf(buf, sizeof(buf), "#%02d [%s] [%s] 跳过 (%s, held=%.0fms, frames=%zu)\n",
                          t.trial_id, t.timestamp.c_str(), t.actual_backend.c_str(),
                          t.invalid_reason.c_str(), t.held_ms, t.frames.size());
            oss << buf;
            continue;
        }
        if (t.mode == ProbeMode::BurstTimeline) {
            std::snprintf(buf, sizeof(buf),
                          "#%02d [%s] [%s] BURST GT=%zu项(col0=%.0fpx) held=%.0fms gap=%.0fms | any@%.0fms exact@%.0fms(tot=%.0fms) settled@%.0fms%s%s\n",
                          t.trial_id, t.timestamp.c_str(), t.actual_backend.c_str(),
                          t.gt_items.size(), t.gt_col0_x, t.held_ms,
                          t.gap_since_prev_trial_ms >= 0.0 ? t.gap_since_prev_trial_ms : -1.0,
                          t.first_any_call_ms, t.first_exact_call_ms, t.first_exact_total_ms,
                          t.first_settled_call_ms,
                          t.had_partial_frame ? " [有漏行过渡帧]" : "",
                          t.had_wrong_frame ? " [有错码过渡帧]" : "");
            oss << buf;
        } else {
            const auto& tf = t.frames.front();
            std::snprintf(buf, sizeof(buf),
                          "#%02d [%s] [%s] SINGLE D=%dms(call=%.1fms) GT=%zu项 -> %s(%d项, dx=%+.1fpx, cap=%.1fms, rec=%.1fms, tot=%.1fms)\n",
                          t.trial_id, t.timestamp.c_str(), t.actual_backend.c_str(),
                          t.target_delay_ms, tf.t_call_ms, t.gt_items.size(),
                          MatchGradeToString(tf.grade_cold), tf.item_count_cold,
                          tf.dx_valid ? tf.dx_from_gt_px : 0.0f,
                          tf.cap_ms, tf.rec_ms_cold, tf.t_done_ms + tf.rec_ms_cold);
            oss << buf;
        }
    }

    return oss.str();
}

inline nlohmann::json BuildReportJson(const std::vector<TrialRecord>& all_trials,
                                      const nlohmann::json& env_meta) {
    nlohmann::json trials_arr = nlohmann::json::array();
    std::vector<std::string> backends;
    for (const auto& t : all_trials) {
        if (t.valid_gt && std::find(backends.begin(), backends.end(), t.actual_backend) == backends.end()) {
            backends.push_back(t.actual_backend);
        }
        nlohmann::json gt_arr = nlohmann::json::array();
        for (const auto& it : t.gt_items) {
            gt_arr.push_back({
                {"id", it.stratagem_id},
                {"name_zh", it.name_zh},
                {"code", it.code},
                {"color", ColorToString(it.color)},
            });
        }
        nlohmann::json frames_arr = nlohmann::json::array();
        for (const auto& f : t.frames) {
            nlohmann::json items_arr = nlohmann::json::array();
            for (const auto& it : f.items_cold) {
                items_arr.push_back({
                    {"id", it.stratagem_id},
                    {"code", it.code},
                    {"color", ColorToString(it.color)},
                    {"min_score", it.min_arrow_score},
                });
            }
            frames_arr.push_back({
                {"idx", f.frame_index},
                {"is_gt_probe", f.is_gt_probe_frame},
                {"t_call_ms", f.t_call_ms},
                {"t_done_ms", f.t_done_ms},
                {"cap_ms", f.cap_ms},
                {"cap_ok", f.cap_ok},
                {"used_hdr", f.used_hdr},
                {"rec_ms_cold", f.rec_ms_cold},
                {"rec_ms_warm", f.rec_ms_warm},
                {"items_cold", f.item_count_cold},
                {"items_warm", f.item_count_warm},
                {"blobs_cold", f.blobs_cold},
                {"p90_lum", f.p90_lum},
                {"grade_cold", MatchGradeToString(f.grade_cold)},
                {"grade_warm", MatchGradeToString(f.grade_warm)},
                {"settled_cold", f.settled_cold},
                {"col0_x", f.has_col0_x_cold ? nlohmann::json(f.col0_x_cold) : nlohmann::json(nullptr)},
                {"dx_from_gt_px", f.dx_valid ? nlohmann::json(f.dx_from_gt_px) : nlohmann::json(nullptr)},
                {"icon_color_match", f.icon_color_match_ratio},
                {"icon_mad", f.icon_mad_from_gt >= 0.0f ? nlohmann::json(f.icon_mad_from_gt) : nlohmann::json(nullptr)},
                {"saved_png", f.saved_png_rel},
                {"recognized", std::move(items_arr)},
            });
        }
        trials_arr.push_back({
            {"trial_id", t.trial_id},
            {"timestamp", t.timestamp},
            {"mode", t.mode == ProbeMode::BurstTimeline ? "burst" : "single_shot"},
            {"requested_backend", t.requested_backend},
            {"actual_backend", t.actual_backend},
            {"target_delay_ms", t.target_delay_ms},
            {"held_ms", t.held_ms},
            {"gap_since_prev_trial_ms", t.gap_since_prev_trial_ms},
            {"full_width", t.full_width},
            {"full_height", t.full_height},
            {"hud_scale", t.hud_scale},
            {"valid_gt", t.valid_gt},
            {"invalid_reason", t.invalid_reason},
            {"gt_stable_consensus", t.gt_stable_consensus},
            {"gt_col0_x", t.has_gt_col0_x ? nlohmann::json(t.gt_col0_x) : nlohmann::json(nullptr)},
            {"first_any_call_ms", t.first_any_call_ms},
            {"first_exact_call_ms", t.first_exact_call_ms},
            {"first_exact_total_ms", t.first_exact_total_ms},
            {"first_settled_call_ms", t.first_settled_call_ms},
            {"had_partial_frame", t.had_partial_frame},
            {"had_wrong_frame", t.had_wrong_frame},
            {"gt_items", std::move(gt_arr)},
            {"frames", std::move(frames_arr)},
        });
    }

    nlohmann::json summaries = nlohmann::json::object();
    for (const auto& bk : backends) {
        const auto rep = BuildBackendAggregateReport(all_trials, bk);
        nlohmann::json sweep_arr = nlohmann::json::array();
        for (const auto& bs : rep.conservative_sweep) {
            if (bs.trials == 0) continue;
            sweep_arr.push_back({
                {"target_delay_ms", bs.target_delay_ms},
                {"trials", bs.trials},
                {"avg_actual_call_ms", bs.avg_actual_call_ms},
                {"exact_cold_pct", bs.ExactColdPct()},
                {"exact_warm_pct", bs.ExactWarmPct()},
                {"settled_pct", bs.SettledPct()},
                {"partial_pct", bs.PartialPct()},
                {"wrong_pct", bs.WrongPct()},
                {"miss_pct", bs.MissPct()},
                {"avg_abs_dx_px", bs.dx_samples > 0 ? nlohmann::json(bs.avg_abs_dx_px) : nlohmann::json(nullptr)},
                {"avg_total_ms", bs.avg_total_ms},
                {"p90_total_ms", bs.p90_total_ms},
            });
        }
        nlohmann::json fixed_arr = nlohmann::json::array();
        for (const auto& st : rep.fixed_retry_sim) {
            if (st.trials == 0) continue;
            fixed_arr.push_back({
                {"settle_delay_ms", st.settle_delay_ms},
                {"trials", st.trials},
                {"attempt1_exact_pct", st.Attempt1ExactPct()},
                {"final_exact_pct", st.FinalExactPct()},
                {"bad_pct", st.BadPct()},
                {"retry_count", st.retry_count},
                {"avg_total_ms", st.avg_total_ms},
                {"p90_total_ms", st.p90_total_ms},
            });
        }
        nlohmann::json early_arr = nlohmann::json::array();
        for (const auto& es : rep.early_stop_sim) {
            if (es.trials == 0) continue;
            early_arr.push_back({
                {"name", es.name},
                {"start_delay_ms", es.start_delay_ms},
                {"require_two_matching", es.require_two_matching},
                {"trials", es.trials},
                {"exact_pct", es.ExactPct()},
                {"bad_pct", es.BadPct()},
                {"avg_frames_used", es.avg_frames_used},
                {"avg_total_ms", es.avg_total_ms},
                {"p90_total_ms", es.p90_total_ms},
            });
        }
        nlohmann::json single_arr = nlohmann::json::array();
        for (const auto& bs : rep.single_shot_buckets) {
            single_arr.push_back({
                {"target_delay_ms", bs.target_delay_ms},
                {"trials", bs.trials},
                {"avg_actual_call_ms", bs.avg_actual_call_ms},
                {"exact_cold_pct", bs.ExactColdPct()},
                {"exact_warm_pct", bs.ExactWarmPct()},
                {"settled_pct", bs.SettledPct()},
                {"partial_pct", bs.PartialPct()},
                {"wrong_pct", bs.WrongPct()},
                {"miss_pct", bs.MissPct()},
                {"avg_cap_ms", bs.avg_cap_ms},
                {"avg_rec_ms", bs.avg_rec_ms},
                {"avg_total_ms", bs.avg_total_ms},
            });
        }
        summaries[bk] = {
            {"burst_trials", rep.burst_trials},
            {"single_shot_trials", rep.single_shot_trials},
            {"cap_ms_p50", rep.cap_ms_dist.p50},
            {"cap_ms_p90", rep.cap_ms_dist.p90},
            {"rec_ms_p50", rep.rec_ms_dist.p50},
            {"rec_ms_p90", rep.rec_ms_dist.p90},
            {"first_exact_call_p50", rep.first_exact_call.p50},
            {"first_exact_call_p90", rep.first_exact_call.p90},
            {"first_exact_call_p95", rep.first_exact_call.p95},
            {"first_exact_call_max", rep.first_exact_call.max_v},
            {"first_exact_total_p50", rep.first_exact_total.p50},
            {"first_exact_total_p90", rep.first_exact_total.p90},
            {"first_settled_call_p50", rep.first_settled_call.p50},
            {"first_settled_call_p90", rep.first_settled_call.p90},
            {"conservative_sweep", std::move(sweep_arr)},
            {"fixed_retry_sim", std::move(fixed_arr)},
            {"early_stop_sim", std::move(early_arr)},
            {"single_shot", std::move(single_arr)},
        };
    }

    return nlohmann::json{
        {"env", env_meta},
        {"summaries", std::move(summaries)},
        {"trials", std::move(trials_arr)},
    };
}

}  // namespace hd2::bench
