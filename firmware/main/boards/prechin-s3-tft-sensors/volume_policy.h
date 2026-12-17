#pragma once

#include <algorithm>
#include <cstdint>

namespace prechin::volume {

constexpr int kLegacyMax = 65;

constexpr int Logical(int level) { return std::clamp(level, 0, 100); }

// Keep the old NVS key in its original units for older firmware.
constexpr int Legacy(int level) { return (Logical(level) * kLegacyMax + 50) / 100; }

constexpr int Restore(int legacy, int saved) {
    // An older firmware may have changed the legacy value since the last boot.
    if (saved >= 0 && saved <= 100 && Legacy(saved) == legacy)
        return saved;
    return (std::clamp(legacy, 0, kLegacyMax) * 100 + kLegacyMax / 2) / kLegacyMax;
}

// Same squared response as NoAudioCodec, without rounding to 66 physical steps.
constexpr int32_t GainQ16(int level) {
    const int64_t scaled = Logical(level) * kLegacyMax;
    return static_cast<int32_t>(scaled * scaled * 65536 / 100000000);
}

static_assert(GainQ16(100) == 27688 && GainQ16(0) == 0);

}  // namespace prechin::volume
