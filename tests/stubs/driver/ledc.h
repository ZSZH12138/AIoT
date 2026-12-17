#pragma once
#include <cstdint>
#include "esp_err.h"
enum ledc_mode_t { LEDC_LOW_SPEED_MODE };
enum ledc_timer_t { LEDC_TIMER_0, LEDC_TIMER_1, LEDC_TIMER_2, LEDC_TIMER_3 };
enum ledc_channel_t { LEDC_CHANNEL_0, LEDC_CHANNEL_1, LEDC_CHANNEL_2, LEDC_CHANNEL_3,
                      LEDC_CHANNEL_4, LEDC_CHANNEL_5, LEDC_CHANNEL_6, LEDC_CHANNEL_7 };
enum ledc_timer_bit_t { LEDC_TIMER_10_BIT = 10 };
enum ledc_clk_cfg_t { LEDC_AUTO_CLK, LEDC_USE_XTAL_CLK, LEDC_USE_APB_CLK, LEDC_USE_RC_FAST_CLK };
enum ledc_intr_type_t { LEDC_INTR_DISABLE };
enum ledc_sleep_mode_t { LEDC_SLEEP_MODE_NO_ALIVE_NO_PD = 0 };
struct ledc_timer_config_t {
    ledc_mode_t speed_mode = LEDC_LOW_SPEED_MODE;
    ledc_timer_bit_t duty_resolution = LEDC_TIMER_10_BIT;
    ledc_timer_t timer_num = LEDC_TIMER_0;
    uint32_t freq_hz = 0;
    ledc_clk_cfg_t clk_cfg = LEDC_AUTO_CLK;
    bool deconfigure = false;
};
struct ledc_channel_config_t {
    int gpio_num = -1;
    ledc_mode_t speed_mode = LEDC_LOW_SPEED_MODE;
    ledc_channel_t channel = LEDC_CHANNEL_0;
    ledc_intr_type_t intr_type = LEDC_INTR_DISABLE;
    ledc_timer_t timer_sel = LEDC_TIMER_0;
    uint32_t duty = 0;
    int hpoint = 0;
    ledc_sleep_mode_t sleep_mode = LEDC_SLEEP_MODE_NO_ALIVE_NO_PD;
    struct { unsigned output_invert : 1; } flags = {};
    bool deconfigure = false;
};
esp_err_t ledc_timer_config(const ledc_timer_config_t*);
esp_err_t ledc_channel_config(const ledc_channel_config_t*);
esp_err_t ledc_set_duty(ledc_mode_t, ledc_channel_t, uint32_t);
esp_err_t ledc_update_duty(ledc_mode_t, ledc_channel_t);
esp_err_t ledc_stop(ledc_mode_t, ledc_channel_t, uint32_t);
uint32_t ledc_get_duty(ledc_mode_t, ledc_channel_t);
