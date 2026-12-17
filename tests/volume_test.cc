#include <cassert>
#include <cmath>
#include <cstdio>
#include <limits>
#include "volume_policy.h"

int main() {
    using namespace prechin::volume;
    const int32_t old_max = static_cast<int32_t>(std::pow(65.0 / 100, 2) * 65536);
    assert(Restore(65, -1) == 100);
    assert(Restore(0, -1) == 0);
    assert(Restore(0, 0) == 0);
    assert(Restore(100, 100) == 100);
    assert(Restore(13, 100) == 20);
    assert(Restore(65, 0) == 100);
    assert(Restore(65, 101) == 100);
    assert(GainQ16(std::numeric_limits<int>::min()) == 0);
    assert(GainQ16(std::numeric_limits<int>::max()) == old_max);
    for (int old = 0; old <= 100; ++old)
        assert(Legacy(Restore(old, -1)) == std::min(65, old));
    for (int v = 0; v <= 100; ++v) {
        assert(Restore(Legacy(v), v) == v);
        assert(GainQ16(v) <= old_max);
        if (v)
            assert(GainQ16(v) > GainQ16(v - 1));
        const double expected = std::pow((v / 100.0) * 0.65, 2) * 65536;
        assert(std::abs(expected - GainQ16(v)) < 1.0000001);
    }
    for (int sample = -32768; sample <= 32767; ++sample) {
        assert(sample * GainQ16(100) == static_cast<int64_t>(sample) * old_max);
        assert(sample * GainQ16(0) == 0);
    }
    std::puts("PASS: 101 gain steps; 101 legacy migration + 101 restart values; stale/invalid NVS; "
              "all 65536 PCM16 samples match old 65 at new 100, silent at 0.");
}
