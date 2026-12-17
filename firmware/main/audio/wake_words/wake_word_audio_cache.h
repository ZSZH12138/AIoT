#ifndef WAKE_WORD_AUDIO_CACHE_H
#define WAKE_WORD_AUDIO_CACHE_H

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <vector>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

class WakeWordAudioCache {
public:
    WakeWordAudioCache() = default;
    ~WakeWordAudioCache();

    WakeWordAudioCache(const WakeWordAudioCache&) = delete;
    WakeWordAudioCache& operator=(const WakeWordAudioCache&) = delete;

    bool Initialize(size_t sample_count);
    void Store(const int16_t* data, size_t samples);
    void Encode();
    bool PopOpus(std::vector<uint8_t>& opus);

private:
    void EncodeCachedAudio();
    size_t Read(size_t offset, int16_t* output, size_t samples) const;
    TaskHandle_t worker_ = nullptr;
    std::condition_variable completed_;
    std::deque<std::vector<uint8_t>> packets_;
    bool encoding_ = false;
    bool discard_ = false;
    int16_t* buffer_ = nullptr;
    size_t capacity_ = 0;
    size_t size_ = 0;
    size_t write_position_ = 0;
    mutable std::mutex mutex_;
};

#endif
