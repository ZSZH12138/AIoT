#include "motor_service.h"
#include "application.h"

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <mutex>

#include <driver/gpio.h>
#include <driver/ledc.h>
#include <esp_log.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

namespace {
constexpr gpio_num_t kMotorPin = GPIO_NUM_10;
constexpr int kMinimumMs = 100;
constexpr int kMaximumMs = 5000;
constexpr int64_t kCooldownUs = 2000000;
constexpr ledc_mode_t kPwmMode = LEDC_LOW_SPEED_MODE;
constexpr ledc_timer_t kPwmTimer = LEDC_TIMER_1;
constexpr ledc_channel_t kPwmChannel = LEDC_CHANNEL_1;
constexpr int kPwmHz = 1000;
constexpr int kRampMs = 300;
constexpr int kMaxDutyPercent = 40;
constexpr int kDutySteps = 1024;
constexpr int kMaxDuty = kDutySteps * kMaxDutyPercent / 100;
std::atomic<bool> shutting_down{false};
std::atomic<bool> pwm_claimed{false};

bool MotorAllowed() {
    // Read the live state at execution, including for queued and local requests.
    switch (Application::GetInstance().GetDeviceState()) {
        case kDeviceStateIdle:
        case kDeviceStateConnecting:
        case kDeviceStateListening:
        case kDeviceStateSpeaking:
        case kDeviceStateNotifying:
            return true;
        default:
            return false;
    }
}

esp_err_t OutputOff() {
    // GPIO writes do not override an LEDC-routed pin.
    return pwm_claimed.load() ? ledc_stop(kPwmMode, kPwmChannel, 0) : gpio_set_level(kMotorPin, 0);
}

struct MotorEvent {
    int64_t started_at = -1;
    int64_t deadline = 0;
    int64_t stopped_at = -1;
    int duration_ms = 0;
};

void LogEvent(const MotorEvent& event) {
    if (event.started_at >= 0)
        ESP_LOGI("Motor",
                 "PWM start at_ms=%" PRId64 " duration_ms=%d deadline_ms=%" PRId64
                 " ramp_ms=300 max_duty_percent=40",
                 event.started_at / 1000, event.duration_ms, event.deadline / 1000);
    if (event.stopped_at >= 0)
        ESP_LOGI("Motor", "stop at_ms=%" PRId64, event.stopped_at / 1000);
}

void ShutdownMotor() {
    shutting_down.store(true);
    OutputOff();  // No mutex: restart must not wait for the application task.
}

struct Snapshot {
    bool ready;
    bool running;
    int remaining_ms;
    int cooldown_ms;
    int duty_percent;
    const char* error;
};

std::string Json(const Snapshot& state) {
    char text[512];
    std::snprintf(text, sizeof(text),
                  "{\"ok\":%s,\"error\":\"%s\",\"ready\":%s,\"running\":%s,"
                  "\"remaining_ms\":%d,\"cooldown_remaining_ms\":%d,"
                  "\"min_duration_ms\":%d,\"max_duration_ms\":%d,\"gpio\":10,"
                  "\"pwm_hz\":%d,\"ramp_ms\":%d,\"max_duty_percent\":%d,"
                  "\"current_duty_percent\":%d,"
                  "\"feedback\":\"duty_command_only_no_current_or_speed_sensor\"}",
                  state.error[0] ? "false" : "true", state.error, state.ready ? "true" : "false",
                  state.running ? "true" : "false", state.remaining_ms, state.cooldown_ms,
                  kMinimumMs, kMaximumMs, kPwmHz, kRampMs, kMaxDutyPercent, state.duty_percent);
    return text;
}

class MotorService {
public:
    void Initialize() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (attempted_)
            return;
        attempted_ = true;
        gpio_config_t config{};
        config.pin_bit_mask = 1ULL << kMotorPin;
        config.mode = GPIO_MODE_OUTPUT;
        config.pull_down_en = GPIO_PULLDOWN_ENABLE;
        if (gpio_set_level(kMotorPin, 0) != ESP_OK || gpio_config(&config) != ESP_OK ||
            gpio_set_level(kMotorPin, 0) != ESP_OK) {
            FailLocked("gpio_initialization_failed");
            return;
        }
        ledc_timer_config_t pwm_timer{};
        pwm_timer.speed_mode = kPwmMode;
        pwm_timer.duty_resolution = LEDC_TIMER_10_BIT;
        pwm_timer.timer_num = kPwmTimer;
        pwm_timer.freq_hz = kPwmHz;
        // S3 LEDC_LL_GLOBAL_CLOCKS tries APB first, as used by backlight AUTO.
        // All low-speed timers share that clock; timer/channel 0 belong to backlight.
        pwm_timer.clk_cfg = LEDC_USE_APB_CLK;
        if (ledc_timer_config(&pwm_timer) != ESP_OK) {
            FailLocked("pwm_timer_initialization_failed");
            return;
        }
        ledc_channel_config_t channel{};
        channel.gpio_num = kMotorPin;
        channel.speed_mode = kPwmMode;
        channel.channel = kPwmChannel;
        channel.timer_sel = kPwmTimer;
        channel.duty = 0;
        // A failed channel configuration may still have changed the output routing.
        pwm_claimed.store(true);
        if (ledc_channel_config(&channel) != ESP_OK || OutputOff() != ESP_OK) {
            FailLocked("pwm_channel_initialization_failed");
            return;
        }
        if (esp_register_shutdown_handler(ShutdownMotor) != ESP_OK) {
            FailLocked("shutdown_handler_failed");
            return;
        }
        // The shared ESP timer task can block behind display and network callbacks.
        if (xTaskCreate(DeadlineTask, "motor_deadline", 3072, this, 5, &worker_) != pdPASS) {
            esp_unregister_shutdown_handler(ShutdownMotor);
            FailLocked("deadline_task_failed");
            return;
        }
        ready_ = true;
        error_ = "";
    }

    std::string Run(int duration_ms) {
        Snapshot result;
        MotorEvent event;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const int64_t now = esp_timer_get_time();
            UpdateLocked(now, &event);
            const char* rejected = nullptr;
            if (!ready_)
                rejected = error_;
            else if (!MotorAllowed())
                rejected = "device_state_blocked";
            else if (duration_ms < kMinimumMs || duration_ms > kMaximumMs)
                rejected = "duration_out_of_range";
            else if (running_)
                rejected = "already_running";
            else if (now < cooldown_until_)
                rejected = "cooldown";
            else {
                started_at_ = now;
                deadline_ = now + static_cast<int64_t>(duration_ms) * 1000;
                running_ = true;
                if (ApplyDutyLocked(0, &event)) {
                    event.started_at = esp_timer_get_time();
                    event.deadline = deadline_;
                    event.duration_ms = duration_ms;
                } else if (ready_) {
                    rejected = "start_cancelled";
                }
                // Even if the initial write failed, keep retrying a failed stop.
                if (running_)
                    xTaskNotifyGive(worker_);
            }
            result = SnapshotLocked(now, rejected);
        }
        LogEvent(event);
        return Json(result);
    }

    std::string Stop() {
        Snapshot result;
        MotorEvent event;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const int64_t now = esp_timer_get_time();
            StopLocked(now, &event);
            result = SnapshotLocked(now);
        }
        LogEvent(event);
        return Json(result);
    }

    std::string State() {
        Snapshot result;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            result = SnapshotLocked(esp_timer_get_time());
        }
        return Json(result);
    }

    bool SuppressesVibration() {
        std::lock_guard<std::mutex> lock(mutex_);
        return running_ || esp_timer_get_time() < cooldown_until_;
    }

private:
    std::mutex mutex_;
    TaskHandle_t worker_ = nullptr;
    bool attempted_ = false;
    bool ready_ = false;
    bool running_ = false;
    int current_duty_ = 0;
    int64_t started_at_ = 0;
    int64_t deadline_ = 0;
    int64_t cooldown_until_ = 0;
    const char* error_ = "not_initialized";

    static void DeadlineTask(void* context) {
        auto* self = static_cast<MotorService*>(context);
        constexpr TickType_t interval = std::max<TickType_t>(1, pdMS_TO_TICKS(20));
        for (;;) {
            MotorEvent event;
            TickType_t wait = portMAX_DELAY;
            {
                std::lock_guard<std::mutex> lock(self->mutex_);
                if (self->running_) {
                    self->UpdateLocked(esp_timer_get_time(), &event);
                    if (self->running_)
                        wait = interval;
                }
            }
            LogEvent(event);
            // A start notification stays pending if it races the transition to idle.
            ulTaskNotifyTake(pdTRUE, wait);
        }
    }

    void FailLocked(const char* error, MotorEvent* event = nullptr) {
        ready_ = false;
        error_ = error;
        StopLocked(esp_timer_get_time(), event);
    }

    void StopLocked(int64_t now, MotorEvent* event = nullptr) {
        if (OutputOff() != ESP_OK) {
            ready_ = false;
            error_ = "output_stop_failed";
            return;  // Keep running=true if closure failed; the worker retries and new runs are
                     // refused.
        }
        if (running_) {
            cooldown_until_ = now + kCooldownUs;
            if (event)
                event->stopped_at = esp_timer_get_time();
        }
        running_ = false;
        current_duty_ = 0;
        deadline_ = 0;
    }

    bool CanUpdateLocked(MotorEvent* event) {
        if (shutting_down.load()) {
            FailLocked("shutting_down", event);
            return false;
        }
        const auto now = esp_timer_get_time();
        if (now >= deadline_ || !MotorAllowed()) {
            StopLocked(now, event);
            return false;
        }
        return true;
    }

    bool ApplyDutyLocked(int duty, MotorEvent* event) {
        if (!CanUpdateLocked(event))
            return false;
        if (ledc_set_duty(kPwmMode, kPwmChannel, duty) != ESP_OK) {
            FailLocked("pwm_set_duty_failed", event);
            return false;
        }
        // Recheck after staging. The task may have been preempted before the write.
        if (!CanUpdateLocked(event))
            return false;
        if (ledc_update_duty(kPwmMode, kPwmChannel) != ESP_OK) {
            FailLocked("pwm_update_failed", event);
            return false;
        }
        current_duty_ = duty;
        return CanUpdateLocked(event);
    }

    void UpdateLocked(int64_t now, MotorEvent* event) {
        if (shutting_down.load()) {
            ready_ = false;
            error_ = "shutting_down";
        }
        if (!ready_ || (running_ && (now >= deadline_ || !MotorAllowed()))) {
            StopLocked(now, event);
        } else if (running_) {
            const int64_t elapsed = std::clamp<int64_t>(now - started_at_, 0, kRampMs * 1000);
            const int duty = static_cast<int>(kMaxDuty * elapsed / (kRampMs * 1000));
            if (duty != current_duty_)
                ApplyDutyLocked(duty, event);
        }
    }

    Snapshot SnapshotLocked(int64_t now, const char* rejected = nullptr) const {
        return {
            ready_,
            running_,
            running_ ? static_cast<int>((std::max<int64_t>(0, deadline_ - now) + 999) / 1000) : 0,
            static_cast<int>((std::max<int64_t>(0, cooldown_until_ - now) + 999) / 1000),
            (current_duty_ * 100 + kDutySteps / 2) / kDutySteps,
            rejected ? rejected : error_};
    }
};

MotorService& Service() {
    static MotorService service;
    return service;
}
}  // namespace

void InitializeMotorService() { Service().Initialize(); }
std::string RunMotor(int duration_ms) { return Service().Run(duration_ms); }
std::string StopMotor() { return Service().Stop(); }
std::string GetMotorStateJson() { return Service().State(); }
bool MotorSuppressesVibration() { return Service().SuppressesVibration(); }
