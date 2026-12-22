#include "breath_policy.h"
#include "calibration_fixture.h"
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

void Need(bool value, const std::string& why) { if (!value) throw std::runtime_error(why); }
struct Stream {
    sensor_detail::BreathGate gate;
    uint64_t t = 1000;
    unsigned events = 0;
    bool Feed(int rh, bool valid = true, bool eligible = true, uint64_t delta = 3000) {
        t += delta;
        const bool fired = gate.Update(t, rh, valid, eligible);
        if (fired) ++events;
        return fired;
    }
    void Stable(int rh = 520, unsigned count = 10, bool eligible = true) {
        for (unsigned i = 0; i < count; ++i) Need(!Feed(rh, true, eligible), "stable values triggered");
    }
    void Ready(int rh = 520) {
        Stable(rh, 3); Need(gate.State(t).ready, "3 stable samples did not arm");
    }
    void Breath(int rh = 700) {
        Need(!Feed(rh), "first high sample triggered");
        Need(Feed(rh), "second independent high sample did not trigger");
    }
};

void Test(const std::string& name) {
    Stream s;
    if (name == "rolling_baseline") {
        s.Stable(520, 2); Need(!s.gate.State(s.t).ready, "armed before three samples");
        s.Stable(550, 1); Need(s.gate.State(s.t).ready, "did not arm at three samples");
        Need(s.gate.State(s.t).baseline_tenths == 520, "baseline is not a median");
        s.Stable(520, 30); Need(s.events == 0, "baseline false positive");
    } else if (name == "baseline_range_boundary") {
        for (int i = 0; i < 10; ++i) s.Feed(i % 2 ? 550 : 520);
        Need(s.gate.State(s.t).ready, "exact 3pp baseline range rejected");
    } else if (name == "unstable_baseline") {
        for (int i = 0; i < 30; ++i) Need(!s.Feed(i % 2 ? 560 : 520), "unstable baseline triggered");
        Need(!s.gate.State(s.t).ready, "4pp oscillation armed");
        s.Stable(); Need(s.gate.State(s.t).ready, "stable recovery failed to arm");
    } else if (name == "threshold_exact") {
        s.Ready(); s.Breath(600); Need(s.events == 1, "exact 8pp failed");
    } else if (name == "below_threshold") {
        s.Ready(); for (int i = 0; i < 15; ++i) Need(!s.Feed(599), "7.9pp triggered");
    } else if (name == "constant_high_start") {
        s.Stable(780, 40); Need(s.events == 0 && s.gate.State(s.t).ready, "high startup falsely triggered");
        s.Breath(900);
    } else if (name == "high_humidity_recovery") {
        s.Stable(871);
        const auto state = s.gate.State(s.t);
        Need(!state.ready && std::string(state.phase) == "high_humidity" &&
                 std::string(state.error) == "baseline_too_high",
             "unreachable threshold reported as armed");
        s.Stable(900, 12);
        Need(!s.gate.State(s.t).ready, "saturated sensor armed");
        s.Ready(600);
        s.Breath(720);
    } else if (name == "adaptive_rise") {
        for (int baseline = 200; baseline <= 870; ++baseline) {
            Stream trial;
            trial.Ready(baseline);
            const int rise = sensor_detail::BreathRiseTenths(baseline);
            Need(rise >= 30 && rise <= 80 && baseline + rise <= 900, "invalid delta");
            Need(!trial.Feed(baseline + rise - 1), "subthreshold fired");
            Need(!trial.gate.State(trial.t).confirmation_samples, "subthreshold accepted");
            trial.Breath(baseline + rise);
        }
    } else if (name == "humid_room") {
        s.Ready(780); s.Breath(820);
        Stream humid;
        humid.Ready(820); humid.Breath(850);
        humid.Stable(850, 20);
        Need(!humid.gate.State(humid.t).ready, "3pp tail rearmed without recovery");
        humid.Stable(820, 6); humid.Breath(850);
        Stream edge;
        edge.Ready(870); edge.Breath(900);
    } else if (name == "humidity_drift") {
        s.Ready(840);
        for (int rh = 830; rh >= 740; rh -= 10) Need(!s.Feed(rh), "falling humidity fired");
        s.Stable(740, 3);
        Need(!s.Feed(793) && !s.gate.State(s.t).confirmation_samples, "delta rounded down");
        s.Breath(794);
    } else if (name == "slow_rise") {
        s.Ready(); for (int rh = 530; rh <= 900; rh += 10) Need(!s.Feed(rh), "slow 1pp/3s rise triggered");
        Need(s.events == 0, "slow humidity change false positive");
    } else if (name == "single_spike") {
        s.Ready(); Need(!s.Feed(700), "single high triggered");
        Need(!s.Feed(520), "falling edge triggered"); Need(!s.Feed(700), "nonconsecutive highs combined");
    } else if (name == "invalid_breaks_candidate") {
        s.Ready(); s.Feed(700); Need(!s.Feed(700, false), "invalid sample triggered");
        Need(!s.Feed(700), "invalid failed to break confirmation");
        Need(!s.gate.State(s.t).ready, "invalid did not clear preparation");
    } else if (name == "stale_breaks_candidate") {
        s.Ready(); s.Feed(700); Need(!s.Feed(700, true, true, 4501), "stale gap confirmed old sample");
        Need(!s.gate.State(s.t).ready, "stale gap did not reset preparation");
    } else if (name == "duplicate_and_dense_samples") {
        s.Ready(); Need(!s.Feed(700), "first high fired");
        for (int i = 0; i < 20; ++i) Need(!s.gate.Update(s.t, 700, true, true), "duplicate timestamp confirmed");
        Need(!s.Feed(700, true, true, 1000), "too-dense sample confirmed");
        Need(s.Feed(700, true, true, 2000), "next valid cadence did not confirm");
    } else if (name == "maximum_interval_boundary") {
        s.Ready(); Need(!s.Feed(700, true, true, 4500), "first high fired");
        Need(s.Feed(700, true, true, 4500), "exact 4500ms interval rejected");
    } else if (name == "ten_second_onset_confirmation") {
        s.Ready(); s.Feed(560); s.Feed(580); Need(!s.Feed(600), "first threshold fired");
        Need(s.Feed(610), "onset at 9s should permit next-sample confirmation at 12s");
    } else if (name == "late_onset_rejected") {
        s.Ready(); s.Feed(552); s.Feed(570); s.Feed(590);
        Need(!s.Feed(600), "first threshold after 12s fired");
        Need(!s.Feed(610), "late gradual onset confirmed");
    } else if (name == "busy_discards_candidate_and_tail") {
        s.Ready(); s.Feed(700); s.gate.SetEligible(false);
        for (int i = 0; i < 8; ++i) Need(!s.Feed(750, true, false), "busy woke device");
        s.gate.SetEligible(true);
        for (int i = 0; i < 15; ++i) Need(!s.Feed(750), "high tail after busy woke device");
        for (int rh : {730, 700, 680, 650, 620, 590, 550, 520}) Need(!s.Feed(rh), "falling tail triggered");
        s.Stable(); s.Breath(); Need(s.events == 1, "new post-busy breath failed");
    } else if (name == "busy_between_samples") {
        s.Ready(); s.Feed(700); s.gate.SetEligible(false); s.gate.SetEligible(true);
        Need(!s.Feed(700), "unsampled busy interval failed to cancel candidate");
    } else if (name == "cooldown_requires_recovery") {
        s.Ready(); s.Breath();
        for (int i = 0; i < 20; ++i) Need(!s.Feed(700), "high humidity retriggered after cooldown");
        Need(!s.gate.State(s.t).ready, "still-high tail rearmed");
        s.Stable(550, 2); Need(!s.gate.State(s.t).ready, "recovery needs three samples");
        s.Stable(550, 1); s.Stable(550, 10); Need(s.gate.State(s.t).ready, "recovery+stable preparation did not arm");
        s.Breath(700); Need(s.events == 2, "second breath did not trigger exactly once");
    } else if (name == "cooldown_minimum_30s") {
        s.Ready(); s.Breath(); const uint64_t fired_at = s.t;
        while (s.t - fired_at < 27000) s.Stable(520, 1);
        Need(!s.gate.State(s.t).ready, "armed before 30s despite recovered humidity");
        Need(!s.Feed(700), "new peak inside cooldown triggered");
        Need(!s.Feed(700), "cooldown peak confirmed without re-preparation");
    } else if (name == "recovery_streak_invalid") {
        s.Ready(); s.Breath();
        for (int i = 0; i < 10; ++i) s.Feed(700);
        s.Stable(520, 2); s.Feed(520, false); s.Stable(520, 2);
        Need(!s.gate.State(s.t).ready, "invalid bridged recovery count");
        s.Stable(520, 11); Need(s.gate.State(s.t).ready, "valid recovery did not rearm");
    } else if (name == "clock_rollback") {
        s.Ready(); s.Feed(700);
        Need(!s.gate.Update(s.t - 1000, 700, true, true), "clock rollback confirmed candidate");
        Need(!s.gate.State(s.t).ready, "rollback left prepared baseline");
    } else if (name == "reset_preparation") {
        s.Ready(); s.Feed(700); s.gate.ResetPreparation();
        Need(!s.Feed(700), "diagnostics reset left candidate");
        Need(!s.gate.State(s.t).ready, "reset left baseline armed");
    } else if (name == "calibration_replay") {
        sensor_detail::BreathGate replay;
        unsigned triggers = 0, first = 0, second = 0;
        unsigned last_id = 0;
        for (const auto& sample : kCalibration) {
            Need(sample.sample_id > last_id, "fixture contains cached/repeated sensor sample");
            last_id = sample.sample_id;
            if (replay.Update(sample.ms, sample.humidity_tenths, sample.valid, true)) {
                ++triggers;
                const std::string phase(sample.phase);
                if (phase == "breath1_observation") ++first;
                else if (phase == "breath2_observation") ++second;
                else throw std::runtime_error("false wake in baseline/recovery phase " + phase);
                std::cout << "TRIGGER sample=" << sample.sample_id << " ms=" << sample.ms
                          << " humidity_tenths=" << sample.humidity_tenths << " phase=" << phase << '\n';
            }
        }
        Need(triggers == 2 && first == 1 && second == 1, "real replay expected exactly one event per breath; got " + std::to_string(triggers));
    } else throw std::runtime_error("unknown case " + name);
}
int main(int argc, char** argv) {
    if (argc != 2) return 2;
    try { Test(argv[1]); std::cout << "PASS " << argv[1] << '\n'; return 0; }
    catch (const std::exception& error) { std::cerr << "FAIL " << argv[1] << ": " << error.what() << '\n'; return 1; }
}
