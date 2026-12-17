#include "sensor_policy.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace sensor_detail;

std::vector<Pulse> Frame(const std::array<uint8_t, 5>& bytes) {
    std::vector<Pulse> result{{3, false}, {25, true}, {80, false}, {80, true}};
    for (uint8_t byte : bytes) {
        for (int bit = 7; bit >= 0; --bit) {
            result.push_back({50, false});
            result.push_back({static_cast<uint16_t>((byte & (1 << bit)) ? 70 : 26), true});
        }
    }
    result.push_back({50, false});
    return result;
}

int main() {
    unsigned cases = 0;
    {
        static_assert(DhtStartTicks(100) == 3);
        static_assert(DhtStartTicks(1000) == 21);
        static_assert(DhtStartTicks(128) == 4);
        assert(WakeFresh(1000, 1749));
        assert(!WakeFresh(1000, 1750));
        assert(!WakeFresh(1000, 999));
        cases += 2;
    }
    {
        VibrationGate gate;
        assert(!gate.WantsEdges(0, false) && gate.WantsEdges(0, true));
        gate.Update(0, 0, true);
        assert(!gate.WantsEdges(2999, false));
        assert(gate.WantsEdges(3000, false));
        assert(!gate.Update(3020, 4, true));
        assert(gate.Update(3040, 4, true));
        assert(!gate.WantsEdges(3040, false) && gate.WantsEdges(3040, true));
        assert(!gate.WantsEdges(18039, false) && gate.WantsEdges(18040, false));
        gate.Update(18040, 0, false);
        assert(!gate.WantsEdges(18040, false) && gate.WantsEdges(18040, true));
        gate.Update(18060, 0, true);
        assert(!gate.WantsEdges(21059, false) && gate.WantsEdges(21060, false));
        ++cases;
    }
    {
        VibrationGate gate;
        assert(!gate.Update(0, 0, true));
        assert(!gate.Update(1000, 50, true));
        assert(!gate.Update(2980, 50, true));
        assert(!gate.Update(3000, 0, true));
        assert(!gate.Update(3020, 0, true));
        ++cases;  // Startup motion is discarded, not delayed into a later wake.
        assert(!gate.Update(3040, 7, true));
        assert(gate.Update(3060, 1, true));
        ++cases;
        assert(!gate.Update(3080, 50, true));
        assert(!gate.Update(18040, 50, true));
        assert(!gate.Update(18060, 4, true));
        assert(gate.Update(18080, 4, true));
        ++cases;  // Cooldown is exact and accumulated noise is cleared.
    }
    {
        VibrationGate gate;
        gate.Update(0, 0, true);
        assert(!gate.Update(3000, 1000, true));
        assert(!gate.Update(3020, 0, true));
        assert(!gate.Update(3400, 0, true));
        ++cases;  // A single electrical spike bucket cannot wake.
        assert(!gate.Update(3420, 4, true));
        assert(!gate.Update(3820, 4, true));
        assert(!gate.Update(3840, 3, true));
        assert(gate.Update(3860, 1, true));
        ++cases;  // Oldest bucket expires after 400ms.
    }
    {
        VibrationGate gate;
        gate.Update(0, 0, true);
        assert(!gate.Update(3000, 4, true));
        assert(!gate.Update(3020, 400, false));
        assert(!gate.Update(3040, 400, true));
        assert(!gate.Update(6020, 400, true));
        assert(!gate.Update(6040, 4, true));
        assert(gate.Update(6060, 4, true));
        ++cases;  // Speech/music suppresses motion and re-arms only after quiet settling.
        gate.ResetWindow();
        assert(!gate.Update(6100, 100, true));
        assert(!gate.Update(9120, 100, true));
        ++cases;  // Diagnostic mode changes cannot bypass the previous cooldown.
    }
    {
        VibrationGate gate;
        gate.Update(0, 0, true);
        assert(!gate.Update(3000, UINT32_MAX, true));
        assert(gate.Update(3020, 1, true));
        ++cases;  // Pathological ISR count saturates, rather than wrapping.
    }
    {
        auto frame = Frame({51, 0, 24, 8, 83});
        auto reading = DecodeDht11Pulses(frame.data(), frame.size());
        assert(reading.ok && reading.temperature_tenths == 248 && reading.humidity_tenths == 510);
        ++cases;
        auto padded = frame;
        padded.push_back({0, false});
        padded.push_back({0, false});
        assert(DecodeDht11Pulses(padded.data(), padded.size()).ok);
        ++cases;  // End-of-receive padding cannot invalidate a complete frame.
        auto missing = frame;
        missing.erase(missing.begin() + 12, missing.begin() + 14);
        assert(!DecodeDht11Pulses(missing.data(), missing.size()).ok);
        ++cases;  // A missing symbol cannot be silently treated as a complete response.
        assert(!DecodeDht11Pulses(frame.data(), 81).ok);
        ++cases;
        assert(std::strcmp(DecodeDht11Pulses(nullptr, 0).error, "no_response") == 0);
        assert(std::strcmp(DecodeDht11Pulses(frame.data(), 81).error, "incomplete_response") == 0);
        auto bad_header = frame;
        bad_header[2].duration_us = 48;
        assert(std::strcmp(DecodeDht11Pulses(bad_header.data(), bad_header.size()).error,
                           "response_header") == 0);
        cases += 3;
        frame[7].duration_us = 49;
        assert(!DecodeDht11Pulses(frame.data(), frame.size()).ok);
        ++cases;
        frame = Frame({51, 0, 24, 8, 82});
        assert(!DecodeDht11Pulses(frame.data(), frame.size()).ok);
        ++cases;
        frame = Frame({0, 0, 0, 2, 2});
        assert(!DecodeDht11Pulses(frame.data(), frame.size()).ok);
        ++cases;  // Observed bogus startup frame must never become a real reading.
        assert(!DecodeDht11Bytes({51, 10, 24, 0, 85}).ok);
        assert(!DecodeDht11Bytes({95, 0, 24, 0, 119}).ok);
        assert(!DecodeDht11Bytes({51, 0, 51, 0, 102}).ok);
        ++cases;
        assert(DecodeDht11Bytes({20, 0, 0, 0, 20}).ok);
        assert(DecodeDht11Bytes({90, 0, 50, 0, 140}).ok);
        ++cases;
    }
    assert(ReadingFresh(true, true, 5000, 15000));
    assert(!ReadingFresh(true, true, 5000, 15001));
    assert(!ReadingFresh(true, false, 5000, 5001));
    assert(!ReadingFresh(false, true, 5000, 5001));
    assert(!ReadingFresh(true, true, 5000, 4999));
    cases += 5;
    std::printf("sensor policy: %u scenarios passed\n", cases);
}
