#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace sensor_detail {

constexpr uint64_t kBucketMs = 20;
constexpr size_t kBucketCount = 20;
constexpr uint32_t kRequiredRises = 8;
constexpr uint64_t kSettleMs = 3000;
constexpr uint64_t kCooldownMs = 15000;
constexpr uint64_t kFreshnessMs = 10000;
constexpr int kDhtMaxHumidityTenths = 900;

// The first partial tick can be arbitrarily short. Allow 20 full milliseconds.
constexpr uint32_t DhtStartTicks(uint32_t tick_hz) { return (20 * tick_hz + 999) / 1000 + 1; }

// Match RFID's queue lifetime. Discard late events even if the device is idle again.
constexpr bool WakeFresh(uint64_t event_ms, uint64_t now_ms) {
    return now_ms >= event_ms && now_ms - event_ms < 750;
}

class VibrationGate {
public:
    bool WantsEdges(uint64_t now_ms, bool diagnostics) const {
        return diagnostics || (eligible_ && now_ms - eligible_since_ >= kSettleMs &&
                               (!triggered_ || now_ms - last_trigger_ >= kCooldownMs));
    }

    bool Update(uint64_t now_ms, uint32_t rises, bool eligible) {
        if (!eligible) {
            ResetWindow();
            return false;
        }
        if (!eligible_) {
            eligible_ = true;
            eligible_since_ = now_ms;
            ClearBuckets();
        }
        if (!WantsEdges(now_ms, false)) {
            return false;
        }
        const uint64_t slot = now_ms / kBucketMs;
        auto& bucket = buckets_[slot % kBucketCount];
        if (!bucket.used || bucket.slot != slot) {
            bucket = Bucket{slot, 0, true};
        }
        // Bound pathological noise without allowing counter wraparound.
        bucket.rises = rises >= 1000 || bucket.rises >= 1000 - rises ? 1000 : bucket.rises + rises;
        uint32_t total = 0;
        unsigned occupied = 0;
        for (const auto& entry : buckets_) {
            if (entry.used && entry.slot <= slot && slot - entry.slot < kBucketCount &&
                entry.rises > 0) {
                total += entry.rises;
                ++occupied;
            }
        }
        if (total < kRequiredRises || occupied < 2) {
            return false;
        }
        last_trigger_ = now_ms;
        triggered_ = true;
        ClearBuckets();
        return true;
    }

    void ResetWindow() {
        eligible_ = false;
        ClearBuckets();
    }

private:
    struct Bucket {
        uint64_t slot = 0;
        uint32_t rises = 0;
        bool used = false;
    };
    std::array<Bucket, kBucketCount> buckets_{};
    uint64_t eligible_since_ = 0;
    uint64_t last_trigger_ = 0;
    bool eligible_ = false;
    bool triggered_ = false;

    void ClearBuckets() { buckets_.fill(Bucket{}); }
};

struct Pulse {
    uint16_t duration_us;
    bool high;
};

struct DhtReading {
    bool ok = false;
    uint16_t temperature_tenths = 0;
    uint16_t humidity_tenths = 0;
    const char* error = "no_response";
};

inline DhtReading DecodeDht11Bytes(const std::array<uint8_t, 5>& bytes) {
    if (static_cast<uint8_t>(bytes[0] + bytes[1] + bytes[2] + bytes[3]) != bytes[4]) {
        return {false, 0, 0, "checksum"};
    }
    const auto temperature = static_cast<uint16_t>(bytes[2] * 10 + bytes[3]);
    const auto humidity = static_cast<uint16_t>(bytes[0] * 10 + bytes[1]);
    if (bytes[1] > 9 || bytes[3] > 9 || temperature > 500 || humidity < 200 ||
        humidity > kDhtMaxHumidityTenths) {
        return {false, 0, 0, "out_of_dht11_range"};
    }
    return {true, temperature, humidity, ""};
}

inline bool Between(uint16_t value, uint16_t low, uint16_t high) {
    return value >= low && value <= high;
}

// RMT can begin halfway through the host request; locate the sensor's 80us/80us reply.
inline DhtReading DecodeDht11Pulses(const Pulse* pulses, size_t count) {
    for (size_t start = 0; start + 82 <= count; ++start) {
        if (pulses[start].high || !pulses[start + 1].high ||
            !Between(pulses[start].duration_us, 60, 110) ||
            !Between(pulses[start + 1].duration_us, 60, 110)) {
            continue;
        }
        std::array<uint8_t, 5> bytes{};
        for (size_t bit = 0; bit < 40; ++bit) {
            const Pulse& low = pulses[start + 2 + bit * 2];
            const Pulse& high = pulses[start + 3 + bit * 2];
            if (low.high || !high.high || !Between(low.duration_us, 30, 85) ||
                !(Between(high.duration_us, 15, 45) || Between(high.duration_us, 55, 100))) {
                return {false, 0, 0, "pulse_timing"};
            }
            bytes[bit / 8] =
                static_cast<uint8_t>((bytes[bit / 8] << 1) | (high.duration_us >= 55 ? 1 : 0));
        }
        return DecodeDht11Bytes(bytes);
    }
    return {false, 0, 0,
            count < 3    ? "no_response"
            : count < 82 ? "incomplete_response"
                         : "response_header"};
}

inline bool ReadingFresh(bool has_value, bool latest_attempt_ok, uint64_t sample_ms,
                         uint64_t now_ms) {
    return has_value && latest_attempt_ok && now_ms >= sample_ms &&
           now_ms - sample_ms <= kFreshnessMs;
}

}  // namespace sensor_detail
