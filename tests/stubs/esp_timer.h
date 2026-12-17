#pragma once
#include <cstdint>
#include "esp_err.h"
struct FakeTimer;
using esp_timer_handle_t = FakeTimer*;
using esp_timer_cb_t = void (*)(void*);
enum esp_timer_dispatch_t { ESP_TIMER_TASK, ESP_TIMER_ISR };
struct esp_timer_create_args_t {
    esp_timer_cb_t callback = nullptr;
    void* arg = nullptr;
    esp_timer_dispatch_t dispatch_method = ESP_TIMER_TASK;
    const char* name = nullptr;
    bool skip_unhandled_events = false;
};
int64_t esp_timer_get_time();
esp_err_t esp_timer_create(const esp_timer_create_args_t* args, esp_timer_handle_t* timer);
esp_err_t esp_timer_start_once(esp_timer_handle_t timer, uint64_t timeout_us);
esp_err_t esp_timer_start_periodic(esp_timer_handle_t timer, uint64_t period_us);
esp_err_t esp_timer_stop(esp_timer_handle_t timer);
esp_err_t esp_timer_delete(esp_timer_handle_t timer);
bool esp_timer_is_active(esp_timer_handle_t timer);
