#pragma once

#include "sensor_policy.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace sensor_detail {

constexpr size_t kBreathBaselineSamples = 3;
constexpr int kBreathStableRangeTenths = 30;
constexpr int kBreathMinRiseTenths = 30;
constexpr int kBreathMaxRiseTenths = 80;
constexpr uint64_t kBreathRiseWindowMs = 10000;
constexpr uint64_t kBreathCooldownMs = 30000;
constexpr uint64_t kBreathMinGapMs = 2000;
constexpr uint64_t kBreathMaxGapMs = 4500;
constexpr unsigned kBreathConfirmSamples = 2;
constexpr unsigned kBreathRecoverySamples = 3;
constexpr int kBreathRecoveryMarginTenths = 30;

// Use one third of the remaining valid range, rounded up to 0.1 %RH.
// Keep a noise floor even when a near-saturated sensor cannot reach it.
constexpr int BreathRiseTenths(int baseline) {
    return std::clamp((kDhtMaxHumidityTenths - baseline + 2) / 3, kBreathMinRiseTenths,
                      kBreathMaxRiseTenths);
}

constexpr int BreathRecoveryTenths(int baseline) {
    return std::min(kBreathRecoveryMarginTenths, BreathRiseTenths(baseline) / 2);
}

struct BreathState {
    bool ready = false;
    bool eligible = false;
    const char* phase = "preparing";
    const char* error = "warming_up";
    int baseline_tenths = -1;
    int humidity_tenths = -1;
    int rise_tenths = 0;
    unsigned stable_samples = 0;
    unsigned confirmation_samples = 0;
    unsigned recovery_samples = 0;
    uint64_t cooldown_remaining_ms = 0;
};

// Feed only completed sensor attempts, with their monotonic sample timestamps.
// The first threshold crossing must be within 10 s of the last stable baseline.
// Confirmation is the NEXT valid sample (at most 4.5 s later), even if that is
// beyond the initial 10 s window. Polling a cached value cannot confirm a breath.
class BreathGate {
public:
    bool Update(uint64_t sample_ms, int humidity_tenths, bool valid, bool eligible) {
        SetEligible(eligible);
        if (!eligible_)
            return false;
        if (has_sample_ && sample_ms == last_sample_ms_)
            return false;
        if (has_sample_ && sample_ms < last_sample_ms_) {
            ResetPreparation();
            error_ = "non_monotonic_sample";
            return false;
        }
        if (!valid || humidity_tenths < 200 || humidity_tenths > kDhtMaxHumidityTenths) {
            ResetPreparation();
            has_sample_ = true;
            last_sample_ms_ = sample_ms;
            error_ = "invalid_sample";
            return false;
        }
        if (has_sample_ && sample_ms - last_sample_ms_ < kBreathMinGapMs)
            return false;
        if (has_sample_ && sample_ms - last_sample_ms_ > kBreathMaxGapMs)
            ResetPreparation();
        has_sample_ = true;
        last_sample_ms_ = sample_ms;
        humidity_tenths_ = humidity_tenths;
        error_ = "";

        if (recovering_) {
            if (humidity_tenths <= trigger_baseline_ + BreathRecoveryTenths(trigger_baseline_))
                recovery_samples_ = std::min(recovery_samples_ + 1, kBreathRecoverySamples);
            else
                recovery_samples_ = 0;
            if (sample_ms < cooldown_until_ || recovery_samples_ < kBreathRecoverySamples)
                return false;
            recovering_ = false;
            ResetPreparation();  // Rebuild a stable baseline after the humidity has recovered.
            error_ = "";
        }

        if (baseline_tenths_ >= 0) {
            // The first crossing never enters the baseline window. Both samples
            // must clear the same increment over the same pre-breath humidity.
            if (humidity_tenths - baseline_tenths_ >= BreathRiseTenths(baseline_tenths_)) {
                if (confirmation_samples_ == 1) {
                    trigger_baseline_ = baseline_tenths_;
                    cooldown_until_ = sample_ms + kBreathCooldownMs;
                    recovering_ = true;
                    ResetPreparation();
                    error_ = "";
                    return true;
                }
                if (sample_ms - baseline_ms_ <= kBreathRiseWindowMs) {
                    confirmation_samples_ = 1;
                    return false;
                }
                ResetPreparation();  // A slow environmental rise is not a new breath.
                error_ = "";
            } else {
                confirmation_samples_ = 0;
            }
        }
        samples_[next_sample_] = humidity_tenths;
        next_sample_ = (next_sample_ + 1) % samples_.size();
        sample_count_ = std::min(sample_count_ + 1, samples_.size());
        if (sample_count_ == samples_.size()) {
            auto sorted = samples_;
            std::sort(sorted.begin(), sorted.end());
            if (sorted.back() - sorted.front() <= kBreathStableRangeTenths) {
                baseline_tenths_ = sorted[sorted.size() / 2];
                baseline_ms_ = sample_ms;
            }
        }
        return false;
    }

    // The service also calls this between DHT attempts, so a short busy period
    // cannot leave an old candidate armed when the application returns to idle.
    void SetEligible(bool eligible) {
        if (eligible_ != eligible) {
            eligible_ = eligible;
            ResetPreparation();
        }
    }

    // Preserve post-trigger lockout across errors, busy periods and diagnostics.
    void ResetPreparation() {
        sample_count_ = next_sample_ = 0;
        baseline_tenths_ = -1;
        confirmation_samples_ = recovery_samples_ = 0;
        error_ = "warming_up";
    }

    BreathState State(uint64_t now_ms) const {
        BreathState state;
        state.eligible = eligible_;
        state.baseline_tenths = recovering_ ? trigger_baseline_ : baseline_tenths_;
        state.humidity_tenths = humidity_tenths_;
        state.rise_tenths = state.baseline_tenths < 0 || humidity_tenths_ < 0
                                ? 0
                                : humidity_tenths_ - state.baseline_tenths;
        state.stable_samples = static_cast<unsigned>(sample_count_);
        state.confirmation_samples = confirmation_samples_;
        state.recovery_samples = recovery_samples_;
        state.cooldown_remaining_ms =
            recovering_ && now_ms < cooldown_until_ ? cooldown_until_ - now_ms : 0;
        state.error = error_;
        if (!eligible_) {
            state.phase = "ineligible";
            state.error = "ineligible";
        } else if (has_sample_ &&
                   (now_ms < last_sample_ms_ || now_ms - last_sample_ms_ > kBreathMaxGapMs)) {
            state.phase = "stale";
            state.error = "sample_gap";
        } else if (error_[0] && std::strcmp(error_, "warming_up") != 0) {
            state.phase = "sensor_error";
        } else if (recovering_) {
            state.phase = state.cooldown_remaining_ms ? "cooldown" : "waiting_recovery";
        } else if (baseline_tenths_ < 0) {
            state.phase = "preparing";
        } else if (baseline_tenths_ + BreathRiseTenths(baseline_tenths_) > kDhtMaxHumidityTenths) {
            // Continue rolling the baseline so a drier room can arm the gate again.
            state.phase = "high_humidity";
            state.error = "baseline_too_high";
        } else {
            state.ready = true;
            state.phase = confirmation_samples_ ? "candidate" : "armed";
        }
        return state;
    }

private:
    std::array<int, kBreathBaselineSamples> samples_{};
    size_t sample_count_ = 0;
    size_t next_sample_ = 0;
    uint64_t last_sample_ms_ = 0;
    uint64_t baseline_ms_ = 0;
    uint64_t cooldown_until_ = 0;
    int baseline_tenths_ = -1;
    int trigger_baseline_ = -1;
    int humidity_tenths_ = -1;
    unsigned confirmation_samples_ = 0;
    unsigned recovery_samples_ = 0;
    bool eligible_ = false;
    bool has_sample_ = false;
    bool recovering_ = false;
    const char* error_ = "warming_up";
};

}  // namespace sensor_detail
