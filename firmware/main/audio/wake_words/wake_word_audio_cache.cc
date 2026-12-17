#include "wake_word_audio_cache.h"

#include <algorithm>
#include <chrono>
#include <cstring>

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <freertos/idf_additions.h>

#include "audio_service.h"

#define TAG "WakeWordCache"

WakeWordAudioCache::~WakeWordAudioCache() {
    if (worker_ != nullptr) {
        // Only tear down a parked worker, after the codec and frame buffers
        // have been released. This is not part of the per-wake path.
        std::unique_lock<std::mutex> lock(mutex_);
        discard_ = true;
        completed_.wait(lock, [this]() { return !encoding_; });
        vTaskDeleteWithCaps(worker_);
    }
    if (buffer_ != nullptr) {
        heap_caps_free(buffer_);
    }
}

bool WakeWordAudioCache::Initialize(size_t sample_count) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (buffer_ != nullptr) {
        return capacity_ == sample_count;
    }
    if (sample_count == 0) {
        return false;
    }

    buffer_ = static_cast<int16_t*>(
        heap_caps_malloc(sample_count * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (buffer_ == nullptr) {
        ESP_LOGE(TAG, "Failed to allocate %u bytes in PSRAM",
                 static_cast<unsigned>(sample_count * sizeof(int16_t)));
        return false;
    }

    capacity_ = sample_count;
    ESP_LOGI(TAG, "Allocated %u bytes in PSRAM",
             static_cast<unsigned>(capacity_ * sizeof(int16_t)));
    return true;
}

void WakeWordAudioCache::Store(const int16_t* data, size_t samples) {
    if (data == nullptr || samples == 0) {
        return;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (buffer_ == nullptr || encoding_) {
        return;
    }

    if (samples >= capacity_) {
        data += samples - capacity_;
        samples = capacity_;
        std::memcpy(buffer_, data, samples * sizeof(int16_t));
        size_ = capacity_;
        write_position_ = 0;
        return;
    }

    const size_t first = std::min(samples, capacity_ - write_position_);
    std::memcpy(buffer_ + write_position_, data, first * sizeof(int16_t));
    if (samples > first) {
        std::memcpy(buffer_, data + first, (samples - first) * sizeof(int16_t));
    }
    write_position_ = (write_position_ + samples) % capacity_;
    size_ = std::min(capacity_, size_ + samples);
}

size_t WakeWordAudioCache::Read(size_t offset, int16_t* output, size_t samples) const {
    if (output == nullptr || samples == 0) {
        return 0;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (discard_ || buffer_ == nullptr || offset >= size_) {
        return 0;
    }

    samples = std::min(samples, size_ - offset);
    const size_t oldest = (write_position_ + capacity_ - size_) % capacity_;
    const size_t read_position = (oldest + offset) % capacity_;
    const size_t first = std::min(samples, capacity_ - read_position);
    std::memcpy(output, buffer_ + read_position, first * sizeof(int16_t));
    if (samples > first) {
        std::memcpy(output + first, buffer_, (samples - first) * sizeof(int16_t));
    }
    return samples;
}

void WakeWordAudioCache::Encode() {
    std::lock_guard<std::mutex> lock(mutex_);
    packets_.clear();
    if (encoding_) {
        // A previous connection failed or timed out. Do not mix sessions,
        // reuse its stack, or start a second encoder while the first runs.
        discard_ = true;
        completed_.notify_all();
        return;
    }
    if (size_ == 0) {
        return;
    }

    if (!worker_) {
        const auto run = [](void* context) {
            auto* cache = static_cast<WakeWordAudioCache*>(context);
            for (;;) {
                ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
                cache->EncodeCachedAudio();
                std::lock_guard<std::mutex> guard(cache->mutex_);
                cache->size_ = cache->write_position_ = 0;
                cache->encoding_ = false;
                cache->completed_.notify_all();
            }
        };
        if (xTaskCreateWithCaps(run, "encode_wake_word", 4096 * 7, this, 2, &worker_,
                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
            size_ = write_position_ = 0;
            ESP_LOGW(TAG, "Cannot start encoder; skipping wake-word audio");
            return;
        }
    }
    discard_ = false;
    encoding_ = true;
    xTaskNotifyGive(worker_);
}

void WakeWordAudioCache::EncodeCachedAudio() {
    // The ring stays frozen until this worker finishes. Its capacity bounds
    // the number of encoded packets even when the connection never opens.
    esp_opus_enc_config_t config = AS_OPUS_ENC_CONFIG();
    void* handle = nullptr;
    auto status = esp_opus_enc_open(&config, sizeof(config), &handle);
    if (!handle) {
        ESP_LOGW(TAG, "Failed to open wake-word encoder: %d", status);
        return;
    }
    int frame_bytes = 0;
    int output_bytes = 0;
    status = esp_opus_enc_get_frame_size(handle, &frame_bytes, &output_bytes);
    if (status != ESP_AUDIO_ERR_OK || frame_bytes <= 0 || frame_bytes % sizeof(int16_t) != 0 ||
        output_bytes <= 0) {
        ESP_LOGW(TAG, "Invalid wake-word frame sizes");
        esp_opus_enc_close(handle);
        return;
    }

    const size_t frame_samples = frame_bytes / sizeof(int16_t);
    std::vector<int16_t> pcm(frame_samples);
    std::vector<uint8_t> encoded(output_bytes);
    esp_audio_enc_in_frame_t in{};
    esp_audio_enc_out_frame_t out{};
    for (size_t offset = 0; Read(offset, pcm.data(), frame_samples) == frame_samples;
         offset += frame_samples) {
        in.buffer = reinterpret_cast<uint8_t*>(pcm.data());
        in.len = frame_bytes;
        out.buffer = encoded.data();
        out.len = output_bytes;
        out.encoded_bytes = 0;
        status = esp_opus_enc_process(handle, &in, &out);
        if (status != ESP_AUDIO_ERR_OK || out.encoded_bytes > encoded.size()) {
            ESP_LOGW(TAG, "Failed to encode wake-word frame: %d", status);
            break;
        }
        if (out.encoded_bytes > 0) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (discard_) {
                break;
            }
            packets_.emplace_back(encoded.begin(), encoded.begin() + out.encoded_bytes);
        }
    }
    esp_opus_enc_close(handle);
}

bool WakeWordAudioCache::PopOpus(std::vector<uint8_t>& opus) {
    std::unique_lock<std::mutex> lock(mutex_);
    // One budget for the entire optional clip. Encoding normally completes
    // concurrently with connecting to the server.
    if (!completed_.wait_for(lock, std::chrono::milliseconds(500),
                             [this]() { return !encoding_ || discard_; })) {
        discard_ = true;
        packets_.clear();
        ESP_LOGW(TAG, "Skipping wake-word audio after encoder timeout");
        return false;
    }
    if (discard_ || packets_.empty()) {
        return false;
    }
    opus.swap(packets_.front());
    packets_.pop_front();
    return true;
}
