#include "conversation_light.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <led_strip.h>
#include <nvs.h>
#include <atomic>
#include <cstdio>
#include <mutex>
#include "config.h"

namespace conversation_light {
namespace {
enum class Color { Off, Red, Green, Blue };
constexpr const char* names[] = {"off", "red", "green", "blue"};
constexpr uint32_t kBrightness = 32;
led_strip_handle_t pixel = nullptr;
esp_err_t last_error = ESP_OK;
constexpr const char* kTag = "ConversationLight";
constexpr const char* kNamespace = "conversation";
constexpr const char* kGreenKey = "rgb_green";
constexpr int64_t kTestStepUs = 2500000;
std::mutex mutex;
std::atomic<bool> vip{false};
Color target = Color::Off;
Color applied = Color::Off;
int64_t test_start = -1;
bool retry_off = false;

Color NormalColor() { return IsVip() ? Color::Green : Color::Blue; }

void SavePreference() {
    nvs_handle_t handle;
    esp_err_t err = nvs_open(kNamespace, NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        err = nvs_set_u8(handle, kGreenKey, IsVip() ? 1 : 0);
        if (err == ESP_OK)
            err = nvs_commit(handle);
        nvs_close(handle);
    }
    if (err != ESP_OK)
        ESP_LOGW(kTag, "Using session mode only, save failed: %d", int(err));
}

// Only record a color after the local RMT transmission has completed.
// The WS2812B data line is one-way, so this cannot confirm visible light.
bool Apply(Color color) {
    if (!pixel)
        return false;
    last_error = led_strip_set_pixel(pixel, 0, color == Color::Red ? kBrightness : 0,
                                     color == Color::Green ? kBrightness : 0,
                                     color == Color::Blue ? kBrightness : 0);
    if (last_error == ESP_OK)
        last_error = led_strip_refresh(pixel);
    if (last_error != ESP_OK)
        return false;
    applied = color;
    return true;
}

void FailOff() {
    test_start = -1;
    ESP_LOGW(kTag, "WS2812B update failed: %d", int(last_error));
    retry_off = pixel && !Apply(Color::Off);
}
}  // namespace

bool IsVip() { return vip.load(); }

void LeaveVip() {
    std::lock_guard<std::mutex> lock(mutex);
    if (vip.exchange(false))
        SavePreference();
}

void Initialize() {
    led_strip_config_t cfg{};
    cfg.strip_gpio_num = RGB_WS_GPIO;
    cfg.max_leds = 1;
    cfg.led_model = LED_MODEL_WS2812;
    cfg.color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB;
    led_strip_rmt_config_t rmt{};
    rmt.resolution_hz = 10000000;
    last_error = led_strip_new_rmt_device(&cfg, &rmt, &pixel);
    if (last_error != ESP_OK) {
        pixel = nullptr;
        ESP_LOGW(kTag, "WS2812B unavailable: %d", int(last_error));
    } else if (!Apply(Color::Off)) {
        FailOff();
    }
    nvs_handle_t handle;
    if (nvs_open(kNamespace, NVS_READONLY, &handle) == ESP_OK) {
        uint8_t value = 0;
        vip = nvs_get_u8(handle, kGreenKey, &value) == ESP_OK && value == 1;
        nvs_close(handle);
    }
}

void OnState(DeviceState old, DeviceState next, Wake wake) {
    std::lock_guard<std::mutex> lock(mutex);
    // Only the first successful listening transition accepts a sensor event.
    const bool begin =
        next == kDeviceStateListening && (old == kDeviceStateIdle || old == kDeviceStateConnecting);
    if (begin && wake == Wake::Arrival) {
        vip = true;
        SavePreference();
    }
    Color color = Color::Off;
    if (next == kDeviceStateListening) {
        color = begin && wake == Wake::Startled ? Color::Red : NormalColor();
    } else if (next == kDeviceStateSpeaking && old == kDeviceStateListening) {
        color = target;  // Retain red through the first reply, including input completion.
    }
    if (test_start >= 0) {
        test_start = -1;
        puts("RGB_TEST aborted");
        if (!Apply(Color::Off)) {
            target = color;
            FailOff();
            return;
        }
    }
    target = color;
    if (target != applied && !Apply(target))
        FailOff();
    ESP_LOGI(kTag, "target=%s default=%s", names[int(target)], names[int(NormalColor())]);
}

void StartTest() {
    std::lock_guard<std::mutex> lock(mutex);
    if (!pixel) {
        puts("RGB_TEST unavailable");
        return;
    }
    if (test_start >= 0 || target != Color::Off || retry_off) {
        puts("RGB_TEST busy");
        return;
    }
    test_start = esp_timer_get_time();
}

bool UpdateTest() {
    std::lock_guard<std::mutex> lock(mutex);
    if (retry_off) {
        retry_off = !Apply(Color::Off);
        return false;
    }
    if (test_start < 0)
        return false;
    const auto elapsed = esp_timer_get_time() - test_start;
    const bool done = elapsed >= 3 * kTestStepUs;
    const auto next = done || elapsed % kTestStepUs >= 2000000
                          ? Color::Off
                          : static_cast<Color>(1 + elapsed / kTestStepUs);
    if (next != applied) {
        if (!Apply(next)) {
            FailOff();
            puts("RGB_TEST aborted");
            return false;
        }
        if (next != Color::Off)
            printf("RGB_TEST %s\n", names[int(next)]);
    }
    if (done) {
        test_start = -1;
        puts("RGB_TEST done");
    }
    return !done;
}

void PrintMode() {
    std::lock_guard<std::mutex> lock(mutex);
    printf("RGB_MODE target=%s default=%s drive=ws2812 test=%d\n", names[int(target)],
           names[int(NormalColor())], int(test_start >= 0));
}

void PrintStatus() {
    std::lock_guard<std::mutex> lock(mutex);
    printf("RGB_STATUS gpio=%d ready=%d sent=%s error=%d\n", int(RGB_WS_GPIO),
           int(pixel != nullptr), pixel ? names[int(applied)] : "none", int(last_error));
}
}  // namespace conversation_light
