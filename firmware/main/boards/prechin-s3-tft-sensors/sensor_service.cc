#include "sensor_service.h"
#include "breath_policy.h"
#include "conversation_light.h"
#include "sensor_policy.h"

#include "application.h"
#include "cjson_utils.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <mutex>
#include <utility>

#include <driver/gpio.h>
#include <driver/rmt_rx.h>
#include <esp_attr.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

namespace {
constexpr gpio_num_t kVibrationPin = GPIO_NUM_9;
constexpr gpio_num_t kDhtPin = GPIO_NUM_20;
constexpr const char* kTag = "Sensors";

uint64_t NowMs() { return static_cast<uint64_t>(esp_timer_get_time() / 1000); }

class SensorService {
public:
    void Start(std::function<void()> on_wake, std::function<bool()> eligible,
               std::function<void()> on_breath_wake) {
        if (started_.exchange(true)) {
            return;
        }
        on_wake_ = std::move(on_wake);
        on_breath_wake_ = std::move(on_breath_wake);
        eligible_ = std::move(eligible);
        if (xTaskCreate(VibrationEntry, "sensor_vibration", 4096, this, 1, nullptr) != pdPASS) {
            ESP_LOGE(kTag, "vibration task unavailable");
        }
        if (xTaskCreate(DhtEntry, "sensor_dht", 4096, this, 1, nullptr) != pdPASS) {
            RecordFailure("task_unavailable");
            ESP_LOGE(kTag, "DHT task unavailable");
        }
    }

    void SetDiagnostics(bool enabled) {
        diagnostics_ = enabled;
        ++policy_revision_;
        {
            std::lock_guard<std::mutex> lock(breath_mutex_);
            breath_gate_.ResetPreparation();
        }
        ESP_LOGI(kTag, "diagnostics=%d", enabled);
    }

    bool Diagnostics() const { return diagnostics_.load(); }

    std::string Json(bool diagnostics) {
        const bool vip = conversation_light::IsVip();
        if (!vip && !diagnostics) {
            return R"({"ok":false,"error":"vip_required","message":"仅贵宾可查看温湿度，请在待机时刷卡进入绿灯贵宾模式。"})";
        }
        CJsonUniquePtr root(cJSON_CreateObject());
        if (!root) {
            return R"({"ok":false,"error":"allocation_failed"})";
        }
        {
            std::lock_guard<std::mutex> lock(reading_mutex_);
            const uint64_t now = NowMs();
            const bool fresh =
                sensor_detail::ReadingFresh(has_reading_, latest_ok_, reading_ms_, now);
            cJSON_AddBoolToObject(root.get(), "ok", fresh);
            cJSON_AddStringToObject(root.get(), "sensor", "DHT11");
            cJSON_AddNumberToObject(root.get(), "gpio", static_cast<int>(kDhtPin));
            cJSON_AddNumberToObject(root.get(), "age_ms", has_reading_ ? now - reading_ms_ : -1.0);
            cJSON_AddNumberToObject(root.get(), "max_age_ms", sensor_detail::kFreshnessMs);
            if (fresh && vip) {
                cJSON_AddNumberToObject(root.get(), "temperature_c", temperature_tenths_ / 10.0);
                cJSON_AddNumberToObject(root.get(), "humidity_percent", humidity_tenths_ / 10.0);
            } else if (!fresh) {
                cJSON_AddStringToObject(root.get(), "error", latest_ok_ ? "stale" : error_);
                cJSON_AddStringToObject(root.get(), "message",
                                        "温湿度数据暂不可用，请稍后重试；不要推测数值。");
            }
            cJSON_AddNumberToObject(root.get(), "successful_samples", samples_ok_);
            cJSON_AddNumberToObject(root.get(), "failed_samples", samples_failed_);
            if (diagnostics) {
                cJSON_AddBoolToObject(root.get(), "vip", vip);
                cJSON_AddNumberToObject(root.get(), "dht_start_low_us", last_start_low_us_);
                cJSON_AddNumberToObject(root.get(), "dht_pulses", last_pulses_);
            }
        }
        if (diagnostics) {
            auto* vibration = cJSON_AddObjectToObject(root.get(), "vibration");
            cJSON_AddNumberToObject(vibration, "gpio", static_cast<int>(kVibrationPin));
            cJSON_AddBoolToObject(vibration, "ready", vibration_ready_.load());
            cJSON_AddBoolToObject(vibration, "interrupt_enabled", interrupt_enabled_.load());
            cJSON_AddNumberToObject(vibration, "rising_edges", total_rises_.load());
            cJSON_AddNumberToObject(vibration, "qualified_events", qualified_events_.load());
            cJSON_AddNumberToObject(vibration, "wake_callbacks", wake_callbacks_.load());
            cJSON_AddBoolToObject(vibration, "eligible", last_eligible_.load());
            cJSON_AddBoolToObject(vibration, "diagnostics", Diagnostics());
            cJSON_AddNumberToObject(vibration, "window_ms",
                                    sensor_detail::kBucketMs * sensor_detail::kBucketCount);
            cJSON_AddNumberToObject(vibration, "required_rises", sensor_detail::kRequiredRises);
            cJSON_AddNumberToObject(vibration, "cooldown_ms", sensor_detail::kCooldownMs);
            sensor_detail::BreathState state;
            {
                std::lock_guard<std::mutex> lock(breath_mutex_);
                state = breath_gate_.State(NowMs());
            }
            auto* breath = cJSON_AddObjectToObject(root.get(), "breath");
            cJSON_AddBoolToObject(breath, "ready", state.ready);
            cJSON_AddBoolToObject(breath, "eligible", state.eligible);
            cJSON_AddBoolToObject(breath, "diagnostics", Diagnostics());
            cJSON_AddStringToObject(breath, "phase", state.phase);
            cJSON_AddStringToObject(breath, "error", state.error);
            if (vip && state.baseline_tenths >= 0) {
                cJSON_AddNumberToObject(breath, "baseline_percent", state.baseline_tenths / 10.0);
                cJSON_AddNumberToObject(breath, "rise_percentage_points", state.rise_tenths / 10.0);
                cJSON_AddNumberToObject(
                    breath, "required_rise_percentage_points",
                    sensor_detail::BreathRiseTenths(state.baseline_tenths) / 10.0);
                cJSON_AddNumberToObject(
                    breath, "recovery_margin_percentage_points",
                    sensor_detail::BreathRecoveryTenths(state.baseline_tenths) / 10.0);
            } else {
                cJSON_AddNullToObject(breath, "baseline_percent");
                cJSON_AddNullToObject(breath, "rise_percentage_points");
                cJSON_AddNullToObject(breath, "required_rise_percentage_points");
                cJSON_AddNullToObject(breath, "recovery_margin_percentage_points");
            }
            cJSON_AddNumberToObject(breath, "stable_samples", state.stable_samples);
            cJSON_AddNumberToObject(breath, "confirmation_samples", state.confirmation_samples);
            cJSON_AddNumberToObject(breath, "recovery_samples", state.recovery_samples);
            cJSON_AddNumberToObject(breath, "qualified_events", breath_qualified_.load());
            cJSON_AddNumberToObject(breath, "wake_callbacks", breath_callbacks_.load());
            cJSON_AddNumberToObject(breath, "required_baseline_samples",
                                    sensor_detail::kBreathBaselineSamples);
            cJSON_AddNumberToObject(breath, "required_confirmation_samples",
                                    sensor_detail::kBreathConfirmSamples);
            cJSON_AddNumberToObject(breath, "rise_window_ms", sensor_detail::kBreathRiseWindowMs);
            cJSON_AddNumberToObject(breath, "max_sample_gap_ms", sensor_detail::kBreathMaxGapMs);
            cJSON_AddNumberToObject(breath, "cooldown_ms", sensor_detail::kBreathCooldownMs);
            cJSON_AddNumberToObject(breath, "cooldown_remaining_ms", state.cooldown_remaining_ms);
        }
        CJsonStringUniquePtr text(cJSON_PrintUnformatted(root.get()));
        return text ? std::string(text.get()) : R"({"ok":false,"error":"allocation_failed"})";
    }

private:
    std::atomic<bool> started_{false};
    std::atomic<bool> diagnostics_{false};
    std::atomic<bool> vibration_ready_{false};
    std::atomic<bool> interrupt_enabled_{false};
    std::atomic<bool> last_eligible_{false};
    std::atomic<bool> callback_pending_{false};
    std::atomic<unsigned> policy_revision_{0};
    std::atomic<unsigned> eligibility_revision_{0};
    std::atomic<uint32_t> total_rises_{0};
    std::atomic<uint32_t> qualified_events_{0};
    std::atomic<uint32_t> wake_callbacks_{0};
    std::atomic<uint32_t> breath_qualified_{0};
    std::atomic<uint32_t> breath_callbacks_{0};
    std::function<void()> on_wake_;
    std::function<void()> on_breath_wake_;
    std::function<bool()> eligible_;
    portMUX_TYPE edge_lock_ = portMUX_INITIALIZER_UNLOCKED;
    uint32_t pending_rises_ = 0;
    std::mutex reading_mutex_;
    bool has_reading_ = false;
    bool latest_ok_ = false;
    uint16_t temperature_tenths_ = 0;
    uint16_t humidity_tenths_ = 0;
    uint64_t reading_ms_ = 0;
    uint32_t samples_ok_ = 0;
    uint32_t samples_failed_ = 0;
    int64_t last_start_low_us_ = 0;
    size_t last_pulses_ = 0;
    const char* error_ = "warming_up";
    std::mutex breath_mutex_;
    sensor_detail::BreathGate breath_gate_;
    TaskHandle_t dht_task_ = nullptr;
    rmt_channel_handle_t rx_channel_ = nullptr;
    rmt_symbol_word_t symbols_[64]{};
    std::atomic<size_t> symbol_count_{0};

    static void VibrationEntry(void* context) {
        static_cast<SensorService*>(context)->VibrationLoop();
    }
    static void DhtEntry(void* context) { static_cast<SensorService*>(context)->DhtLoop(); }

    static void IRAM_ATTR EdgeIsr(void* context) {
        auto* service = static_cast<SensorService*>(context);
        portENTER_CRITICAL_ISR(&service->edge_lock_);
        if (service->pending_rises_ < 1000000) {
            ++service->pending_rises_;
        }
        portEXIT_CRITICAL_ISR(&service->edge_lock_);
    }

    static bool IRAM_ATTR ReceiveDone(rmt_channel_handle_t, const rmt_rx_done_event_data_t* event,
                                      void* context) {
        auto* service = static_cast<SensorService*>(context);
        service->symbol_count_.store(event->num_symbols, std::memory_order_release);
        BaseType_t awakened = pdFALSE;
        vTaskNotifyGiveFromISR(service->dht_task_, &awakened);
        return awakened == pdTRUE;
    }

    bool ObserveEligibility() {
        const bool eligible = eligible_ && eligible_();
        if (last_eligible_.exchange(eligible) && !eligible)
            ++eligibility_revision_;
        std::lock_guard<std::mutex> lock(breath_mutex_);
        breath_gate_.SetEligible(eligible);
        return eligible;
    }

    void QueueWake(bool breath, unsigned revision, unsigned eligibility_revision,
                   uint64_t event_ms) {
        const auto& callback = breath ? on_breath_wake_ : on_wake_;
        if (Diagnostics() || !callback || callback_pending_.exchange(true))
            return;
        Application::GetInstance().Schedule(
            [this, breath, revision, eligibility_revision, event_ms]() {
                if (policy_revision_.load() == revision &&
                    eligibility_revision_.load() == eligibility_revision && !Diagnostics() &&
                    eligible_ && eligible_() && sensor_detail::WakeFresh(event_ms, NowMs())) {
                    if (breath) {
                        ++breath_callbacks_;
                        ESP_LOGI("BreathWake", "wake callback");
                        on_breath_wake_();
                    } else {
                        ++wake_callbacks_;
                        ESP_LOGI(kTag, "vibration wake callback");
                        on_wake_();
                    }
                }
                callback_pending_ = false;
            });
    }

    void ObserveBreath(uint64_t sample_ms, int humidity_tenths, bool valid) {
        const unsigned revision = policy_revision_.load();
        const bool eligible = ObserveEligibility();
        const unsigned eligibility_revision = eligibility_revision_.load();
        sensor_detail::BreathState before;
        sensor_detail::BreathState state;
        bool qualified;
        {
            std::lock_guard<std::mutex> lock(breath_mutex_);
            before = breath_gate_.State(sample_ms);
            qualified = breath_gate_.Update(sample_ms, humidity_tenths, valid, eligible);
            state = breath_gate_.State(sample_ms);
        }
        if (valid && conversation_light::IsVip() &&
            (qualified || state.confirmation_samples != before.confirmation_samples ||
             state.baseline_tenths != before.baseline_tenths)) {
            ESP_LOGI("BreathWake",
                     "%s phase=%s baseline=%.1f humidity=%.1f rise=%.1f diagnostics=%d",
                     qualified                    ? "qualified"
                     : state.confirmation_samples ? "candidate"
                                                  : "baseline",
                     state.phase, state.baseline_tenths / 10.0, humidity_tenths / 10.0,
                     state.rise_tenths / 10.0, Diagnostics());
        }
        if (qualified) {
            ++breath_qualified_;
            QueueWake(true, revision, eligibility_revision, sample_ms);
        }
    }

    void VibrationLoop() {
        gpio_config_t config{};
        config.pin_bit_mask = 1ULL << kVibrationPin;
        config.mode = GPIO_MODE_INPUT;
        config.pull_up_en = GPIO_PULLUP_ENABLE;
        config.intr_type = GPIO_INTR_DISABLE;
        esp_err_t error = gpio_config(&config);
        if (error == ESP_OK) {
            error = gpio_install_isr_service(0);
            if (error == ESP_ERR_INVALID_STATE) {
                error = ESP_OK;  // Another board peripheral already installed the shared service.
            }
        }
        if (error == ESP_OK) {
            error = gpio_isr_handler_add(kVibrationPin, EdgeIsr, this);
        }
        // Installing a shared ISR enables the pin. Arm it only after settling.
        if (error == ESP_OK)
            error = gpio_intr_disable(kVibrationPin);
        if (error == ESP_OK)
            error = gpio_set_intr_type(kVibrationPin, GPIO_INTR_POSEDGE);
        if (error != ESP_OK) {
            ESP_LOGE(kTag, "vibration init failed: %s", esp_err_to_name(error));
            vTaskDelete(nullptr);
            return;
        }
        vibration_ready_ = true;
        ESP_LOGI(kTag, "vibration ready gpio=9 threshold=8 window_ms=400 cooldown_ms=15000");
        sensor_detail::VibrationGate gate;
        unsigned revision = policy_revision_.load();
        TickType_t previous = xTaskGetTickCount();
        for (;;) {
            vTaskDelayUntil(&previous, pdMS_TO_TICKS(sensor_detail::kBucketMs));
            uint32_t rises;
            portENTER_CRITICAL(&edge_lock_);
            rises = pending_rises_;
            pending_rises_ = 0;
            portEXIT_CRITICAL(&edge_lock_);
            total_rises_.fetch_add(rises);
            const unsigned current_revision = policy_revision_.load();
            if (current_revision != revision) {
                gate.ResetWindow();
                revision = current_revision;
            }
            const bool eligible = ObserveEligibility();
            const uint64_t now = NowMs();
            const bool qualified = gate.Update(now, rises, eligible);
            const bool arm = gate.WantsEdges(now, Diagnostics());
            if (arm != interrupt_enabled_.load()) {
                if (arm) {
                    // Discard any ISR already in flight when the pin was masked.
                    portENTER_CRITICAL(&edge_lock_);
                    pending_rises_ = 0;
                    portEXIT_CRITICAL(&edge_lock_);
                }
                error = arm ? gpio_intr_enable(kVibrationPin) : gpio_intr_disable(kVibrationPin);
                if (error != ESP_OK) {
                    vibration_ready_ = false;
                    ESP_LOGE(kTag, "vibration interrupt switch failed: %s", esp_err_to_name(error));
                    vTaskDelete(nullptr);
                    return;
                }
                interrupt_enabled_ = arm;
            }
            if (!qualified)
                continue;
            ++qualified_events_;
            ESP_LOGI(kTag, "vibration qualified diagnostics=%d total_rises=%lu", Diagnostics(),
                     static_cast<unsigned long>(total_rises_.load()));
            QueueWake(false, revision, eligibility_revision_.load(), now);
        }
    }

    esp_err_t InitDht() {
        dht_task_ = xTaskGetCurrentTaskHandle();
        gpio_config_t pin{};
        pin.pin_bit_mask = 1ULL << kDhtPin;
        pin.mode = GPIO_MODE_INPUT_OUTPUT_OD;
        pin.pull_up_en = GPIO_PULLUP_ENABLE;
        esp_err_t error = gpio_set_level(kDhtPin, 1);
        if (error != ESP_OK || (error = gpio_config(&pin)) != ESP_OK) {
            return error;
        }
        rmt_rx_channel_config_t config{};
        config.gpio_num = kDhtPin;
        config.clk_src = RMT_CLK_SRC_DEFAULT;
        config.resolution_hz = 1000000;
        config.mem_block_symbols = 64;
        error = rmt_new_rx_channel(&config, &rx_channel_);
        if (error != ESP_OK) {
            return error;
        }
        rmt_rx_event_callbacks_t callbacks{};
        callbacks.on_recv_done = ReceiveDone;
        error = rmt_rx_register_event_callbacks(rx_channel_, &callbacks, this);
        if (error == ESP_OK) {
            error = rmt_enable(rx_channel_);
        }
        if (error != ESP_OK) {
            rmt_del_channel(rx_channel_);
            rx_channel_ = nullptr;
        }
        return error;
    }

    sensor_detail::DhtReading ReadDht(int64_t& start_low_us, size_t& count) {
        ulTaskNotifyTake(pdTRUE, 0);
        symbol_count_ = 0;
        if (gpio_get_level(kDhtPin) == 0)
            return {false, 0, 0, "bus_stuck_low"};
        if (gpio_set_level(kDhtPin, 0) != ESP_OK)
            return {false, 0, 0, "start_failed"};
        const int64_t start_us = esp_timer_get_time();
        vTaskDelay(sensor_detail::DhtStartTicks(configTICK_RATE_HZ));
        rmt_receive_config_t receive{};
        receive.signal_range_min_ns = 1000;
        receive.signal_range_max_ns = 400000;
        const esp_err_t error = rmt_receive(rx_channel_, symbols_, sizeof(symbols_), &receive);
        // Always release the open drain, even when RMT failed to start.
        const esp_err_t released = gpio_set_level(kDhtPin, 1);
        start_low_us = esp_timer_get_time() - start_us;
        if (released != ESP_OK)
            return {false, 0, 0, "release_failed"};
        if (error != ESP_OK) {
            return {false, 0, 0, "rmt_receive_failed"};
        }
        if (!ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(30))) {
            if (rmt_disable(rx_channel_) != ESP_OK || rmt_enable(rx_channel_) != ESP_OK)
                return {false, 0, 0, "rmt_reset_failed"};
            return {false, 0, 0, "timeout"};
        }
        sensor_detail::Pulse pulses[128]{};
        const size_t received = symbol_count_.load(std::memory_order_acquire);
        for (size_t i = 0; i < std::min(received, size_t{64}); ++i) {
            const auto& symbol = symbols_[i];
            if (symbol.duration0) {
                pulses[count++] = {static_cast<uint16_t>(symbol.duration0), symbol.level0 != 0};
            }
            if (symbol.duration1) {
                pulses[count++] = {static_cast<uint16_t>(symbol.duration1), symbol.level1 != 0};
            }
        }
        return sensor_detail::DecodeDht11Pulses(pulses, count);
    }

    void RecordFailure(const char* error, int64_t start_low_us = 0, size_t pulses = 0) {
        {
            std::lock_guard<std::mutex> lock(reading_mutex_);
            latest_ok_ = false;
            error_ = error;
            last_start_low_us_ = start_low_us;
            last_pulses_ = pulses;
            ++samples_failed_;
        }
        ObserveBreath(NowMs(), 0, false);
    }

    void DhtLoop() {
        const esp_err_t error = InitDht();
        if (error != ESP_OK) {
            RecordFailure("dht_initialization_failed");
            ESP_LOGE(kTag, "DHT init failed: %s", esp_err_to_name(error));
            vTaskDelete(nullptr);
            return;
        }
        ESP_LOGI(kTag, "DHT11 ready gpio=20 interval_ms=3000 RMT=1");
        vTaskDelay(pdMS_TO_TICKS(2000));
        bool first = true;
        for (;;) {
            int64_t start_low_us = 0;
            size_t pulses = 0;
            const auto reading = ReadDht(start_low_us, pulses);
            if (first) {
                first = false;
                ESP_LOGI(kTag, "DHT first frame discarded");
            } else if (reading.ok) {
                const uint64_t sample_ms = NowMs();
                {
                    std::lock_guard<std::mutex> lock(reading_mutex_);
                    temperature_tenths_ = reading.temperature_tenths;
                    humidity_tenths_ = reading.humidity_tenths;
                    reading_ms_ = sample_ms;
                    last_start_low_us_ = start_low_us;
                    last_pulses_ = pulses;
                    has_reading_ = latest_ok_ = true;
                    error_ = "";
                    ++samples_ok_;
                }
                ObserveBreath(sample_ms, reading.humidity_tenths, true);
                if (conversation_light::IsVip()) {
                    ESP_LOGI(kTag, "DHT ok temperature=%u.%u humidity=%u.%u",
                             reading.temperature_tenths / 10, reading.temperature_tenths % 10,
                             reading.humidity_tenths / 10, reading.humidity_tenths % 10);
                }
            } else {
                RecordFailure(reading.error, start_low_us, pulses);
                ESP_LOGW(kTag, "DHT failed error=%s start_low_us=%lld pulses=%u", reading.error,
                         static_cast<long long>(start_low_us), static_cast<unsigned>(pulses));
            }
            vTaskDelay(pdMS_TO_TICKS(3000));
        }
    }
};

SensorService& Service() {
    static SensorService service;
    return service;
}
}  // namespace

void StartSensorService(std::function<void()> on_wake, std::function<bool()> eligible,
                        std::function<void()> on_breath_wake) {
    Service().Start(std::move(on_wake), std::move(eligible), std::move(on_breath_wake));
}
std::string GetSensorStateJson() { return Service().Json(true); }
std::string GetEnvironmentReadingJson() { return Service().Json(false); }
void SetSensorDiagnostics(bool enabled) { Service().SetDiagnostics(enabled); }
bool SensorDiagnostics() { return Service().Diagnostics(); }
