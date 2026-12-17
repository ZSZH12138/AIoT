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
        Stable(rh); Need(gate.State(t).ready, "10 stable samples did not arm");
    }
    void Breath(int rh = 700) {
        Need(!Feed(rh), "first high sample triggered");
        Need(Feed(rh), "second independent high sample did not trigger");
    }
};

void Test(const std::string& name) {
    Stream s;
    if (name == "ten_sample_baseline") {
        s.Stable(520, 9); Need(!s.gate.State(s.t).ready, "armed before ten samples");
        s.Stable(520, 1); Need(s.gate.State(s.t).ready, "did not arm at ten samples");
        s.Stable(520, 30); Need(s.events == 0, "baseline false positive");
    } else if (name == "baseline_range_boundary") {
        for (int i = 0; i < 10; ++i) s.Feed(i % 2 ? 550 : 520);
        Need(s.gate.State(s.t).ready, "exact 3pp baseline range rejected");
    } else if (name == "unstable_baseline") {
        for (int i = 0; i < 30; ++i) Need(!s.Feed(i % 2 ? 560 : 520), "unstable baseline triggered");
        Need(!s.gate.State(s.t).ready, "4pp oscillation armed");
        s.Stable(); Need(s.gate.State(s.t).ready, "stable recovery failed to arm");
    } else if (name == "threshold_exact") {
        s.Ready(); s.Breath(640); Need(s.events == 1, "exact 12pp failed");
    } else if (name == "below_threshold") {
        s.Ready(); for (int i = 0; i < 15; ++i) Need(!s.Feed(639), "11.9pp triggered");
    } else if (name == "constant_high_start") {
        s.Stable(780, 40); Need(s.events == 0 && s.gate.State(s.t).ready, "high startup falsely triggered");
        s.Breath(900);
    } else if (name == "high_humidity_recovery") {
        s.Stable(781);
        const auto state = s.gate.State(s.t);
        Need(!state.ready && std::string(state.phase) == "high_humidity" &&
                 std::string(state.error) == "baseline_too_high",
             "unreachable threshold reported as armed");
        s.Stable(900, 12);
        Need(!s.gate.State(s.t).ready, "saturated sensor armed");
        s.Ready(600);
        s.Breath(720);
    } else if (name == "slow_rise") {
        s.Ready(); for (int rh = 530; rh <= 830; rh += 10) Need(!s.Feed(rh), "slow 1pp/3s rise triggered");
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
        s.Ready(); s.Feed(560); s.Feed(600); Need(!s.Feed(640), "first threshold fired");
        Need(s.Feed(650), "onset at 9s should permit next-sample confirmation at 12s");
    } else if (name == "late_onset_rejected") {
        s.Ready(); s.Feed(560); s.Feed(600); s.Feed(630);
        Need(!s.Feed(640), "first threshold after 12s fired");
        Need(!s.Feed(650), "late gradual onset confirmed");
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
