// Link production motor_service.cc with a simulated RTOS, drivers and application state.
#include "application.h"
#include "freertos/task.h"
#include "motor_service.h"
#include "backlight.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_timer.h"
#include "esp_system.h"
#include <climits>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

struct FakeTimer {
    esp_timer_create_args_t args;
    bool active = false;
    bool deleted = false;
    int64_t next = 0;
    uint64_t period = 0;
};
namespace fake {
int64_t now = 1000000;
bool routed = false, enabled = false;
uint32_t staged = 0, actual = 0;
uint32_t backlight_staged = 0, backlight_actual = 0;
bool backlight_enabled = false;
ledc_clk_cfg_t shared_clock = LEDC_AUTO_CLK;
bool timer_acquired[4] = {};
bool force_legacy_xtal = false;
int gpio_latch = 0;
int callbacks = 0, high_gpio_calls = 0, stop_calls = 0, timer_creates = 0;
int fail_low = 0, fail_set = 0, fail_update = 0, fail_stop = 0;
bool fail_config = false, fail_timer_config = false, fail_channel_config = false;
bool fail_register = false, fail_worker = false;
int worker_creates = 0;
struct Suspend {};
struct Worker {
    void (*entry)(void*) = nullptr;
    void* context = nullptr;
    int64_t next = INT64_MAX;
    void Tick() {
        ++callbacks;
        // The task's only state across waits is stored in MotorService.
        try { entry(context); }
        catch (const Suspend&) { return; }
        throw std::runtime_error("motor task returned");
    }
} worker;
bool update_failure_applies = false;
int shutdown_hook = 0; // 1: before set, 2: before update, 3: after update
bool block_after_staging = false, expire_after_staging = false;
shutdown_handler_t shutdown = nullptr;
std::vector<std::unique_ptr<FakeTimer>> timers;
struct PwmWrite { int64_t time; uint32_t duty; };
std::vector<PwmWrite> applied;

void Need(bool ok, const std::string& why) { if (!ok) throw std::runtime_error(why); }
bool Bool(const std::string& json, const char* key) {
    const auto prefix = std::string("\"") + key + "\":";
    const auto pos = json.find(prefix);
    Need(pos != std::string::npos, "missing " + prefix + " in " + json);
    return json.compare(pos + prefix.size(), 4, "true") == 0;
}
int Int(const std::string& json, const char* key) {
    const auto prefix = std::string("\"") + key + "\":";
    const auto pos = json.find(prefix);
    Need(pos != std::string::npos, "missing " + prefix + " in " + json);
    return std::stoi(json.substr(pos + prefix.size()));
}
void Has(const std::string& json, const std::string& value) {
    Need(json.find(value) != std::string::npos, "missing " + value + " in " + json);
}
bool Energized() { return routed ? enabled && actual > 0 : gpio_latch != 0; }
void Off(const std::string& why) { Need(!Energized(), why); }
void Advance(int64_t delta) {
    Need(delta >= 0, "clock must be monotonic");
    const auto target = now + delta;
    for (;;) {
        FakeTimer* next = nullptr;
        for (auto& t : timers)
            if (t->active && !t->deleted && t->next <= target && (!next || t->next < next->next))
                next = t.get();
        if (worker.next <= target && (!next || worker.next <= next->next)) {
            now = worker.next;
            worker.Tick();
            continue;
        }
        if (!next) break;
        now = next->next;
        if (next->period) next->next += next->period;
        else next->active = false;
        ++callbacks;
        next->args.callback(next->args.arg);
    }
    now = target;
}
void LateCallback(int64_t delta) {
    // Simulate scheduler delay without replaying missed callbacks at old timestamps.
    now += delta;
    if (worker.next <= now) worker.Tick();
    for (auto& t : timers) if (t->active && !t->deleted && t->next <= now) {
        t->next = now + static_cast<int64_t>(t->period);
        ++callbacks;
        t->args.callback(t->args.arg);
    }
}
void Init() {
    InitializeMotorService();
    const auto json = GetMotorStateJson();
    Need(Bool(json, "ready") && !Bool(json, "running"), "init failed: " + json);
    Off("init energized PWM");
    Need(shutdown != nullptr, "missing shutdown hook");
}
void Run(int ms) {
    const auto json = RunMotor(ms);
    Need(Bool(json, "ok") && Bool(json, "running"), "run rejected: " + json);
}
void RejectAfterFault() {
    const auto count = applied.size();
    Need(!Bool(RunMotor(1000), "ok"), "fault did not latch run refusal");
    for (size_t i = count; i < applied.size(); ++i)
        Need(applied[i].duty == 0, "faulted service commanded nonzero PWM");
}
void InvokeShutdown() { Need(shutdown != nullptr, "missing shutdown callback"); shutdown(); }
void Test(const std::string& name) {
    if (name == "legacy_xtal_conflict_control") {
        force_legacy_xtal = true;
        Init();
        bool rejected = false;
        try { PwmBacklight backlight(GPIO_NUM_14); }
        catch (const std::runtime_error& error) {
            rejected = std::string(error.what()).find("ESP_ERROR_CHECK line=93") != std::string::npos;
        }
        Need(rejected, "legacy XTAL must reject actual backlight AUTO timer at line 93");
        Off("clock conflict control drove motor"); return;
    }
    if (name == "backlight_first_coexist") {
        PwmBacklight backlight(GPIO_NUM_14);
        Init();
        Need(shared_clock == LEDC_USE_APB_CLK, "expected shared APB clock");
        backlight.SetBrightnessImpl(75);
        const auto expected = backlight_actual;
        Run(1000); Advance(400000); StopMotor();
        Need(backlight_enabled && backlight_actual == expected, "motor altered backlight output");
        Off("motor stop failed with existing backlight"); return;
    }
    if (name == "before_init") {
        Need(!Bool(RunMotor(1000), "ok"), "run before init accepted"); Off("run before init drove"); return;
    }
    if (name.rfind("init_", 0) == 0) {
        if (name == "init_gpio_fail") fail_config = true;
        else if (name == "init_low_fail") fail_low = 1;
        else if (name == "init_ledc_timer_fail") fail_timer_config = true;
        else if (name == "init_ledc_channel_fail") fail_channel_config = true;
        else if (name == "init_worker_fail") fail_worker = true;
        else if (name == "init_register_fail") fail_register = true;
        else if (name == "init_stop_fail") fail_stop = 100;
        else throw std::runtime_error("unknown init case");
        InitializeMotorService();
        RejectAfterFault(); Off("failed init drove output");
        Need(!shutdown && !worker.entry, "failed initialization left task or handler installed");
        Need(high_gpio_calls == 0, "failed init requested GPIO high");
        for (const auto& write : applied) Need(write.duty == 0, "failed init applied nonzero PWM");
        return;
    }
    Init();
    if (name == "motor_first_coexist" || name == "motor_shutdown_preserves_backlight") {
        PwmBacklight backlight(GPIO_NUM_14);
        Need(shared_clock == LEDC_USE_APB_CLK, "AUTO backlight and motor must agree on APB");
        backlight.SetBrightnessImpl(75);
        const auto expected = backlight_actual;
        Run(1000); Advance(400000);
        if (name == "motor_shutdown_preserves_backlight") InvokeShutdown(); else StopMotor();
        Off("motor with backlight failed to stop");
        Need(backlight_enabled && backlight_actual == expected && expected > 0, "motor stop changed backlight");
    } else if (name == "initial_zero_and_idempotent") {
        InitializeMotorService();
        Need(timer_creates == 0 && worker_creates == 1, "duplicate task or shared timer");
        Run(1000); Off("Run must start at zero duty"); Need(actual == 0, "initial duty nonzero");
        Advance(19999); Off("duty advanced before first 20ms callback");
        Advance(1); Need(Energized() && actual <= 409, "first ramp step absent/outside cap");
    } else if (name == "blocked_states") {
        for (auto state : {kDeviceStateUnknown, kDeviceStateStarting, kDeviceStateWifiConfiguring,
                           kDeviceStateAudioTesting, kDeviceStateUpgrading, kDeviceStateActivating,
                           kDeviceStateFatalError}) {
            Application::GetInstance().state = state;
            Has(RunMotor(1000), "device_state_blocked");
            Need(!Bool(GetMotorStateJson(), "running"), "blocked state accepted start");
            Off("blocked state energized output");
        }
        Application::GetInstance().state = kDeviceStateListening;
        Run(1000); Advance(100000); Need(Energized(), "voice start failed");
    } else if (name == "state_change_during_run") {
        Run(1000); Advance(100000); Need(Energized(), "setup not running");
        Application::GetInstance().state = kDeviceStateWifiConfiguring;
        Advance(20000); Off("worker ignored blocked state");
        Advance(2000000); Has(RunMotor(1000), "device_state_blocked");
        Application::GetInstance().state = kDeviceStateIdle;
        Run(1000); Advance(100000); Need(Energized(), "idle restart failed");
    } else if (name == "readonly_queries") {
        Run(1000); Advance(30000);
        const auto writes = applied.size();
        Need(MotorSuppressesVibration() && Bool(GetMotorStateJson(), "running"), "lost active state");
        Need(writes == applied.size(), "read-only query wrote duty");
    } else if (name == "blocked_during_start") {
        block_after_staging = true;
        const auto json = RunMotor(1000);
        Need(!Bool(json, "ok") && !Bool(json, "running"), "cancelled start accepted");
        Off("cancelled start drove output");
    } else if (name == "expired_during_ramp_write") {
        Run(100); Advance(20000);
        const auto before = applied.size();
        expire_after_staging = true;
        Advance(120000);
        Off("expired staged duty not stopped");
        Need(before == applied.size(), "worker applied an expired staged duty");
    } else if (name == "idle_worker") {
        Run(100); Advance(100000);
        const int count = callbacks;
        Advance(3000000); Need(count == callbacks, "idle worker still polling");
        Run(100); Advance(100000); Off("worker failed on restart");
    } else if (name == "startup_stop_retry") {
        fail_update = 1; fail_stop = 1;
        Need(!Bool(RunMotor(1000), "ok"), "failed start accepted");
        Advance(20000); Need(!Bool(GetMotorStateJson(), "running"), "initial stop not retried");
        RejectAfterFault();
    } else if (name == "monotonic_ramp_hold_auto_stop") {
        Run(1000);
        uint32_t prior = 0;
        for (int ms = 20; ms <= 300; ms += 20) {
            Advance(20000); Need(actual >= prior && actual <= 409, "ramp nonmonotonic or above 40%"); prior = actual;
        }
        Need(actual == 409, "300ms ramp did not reach 409/1024");
        Advance(699999); Need(Energized() && actual == 409, "hold ended early");
        Advance(1); Off("timer alone failed to stop at 1000ms");
        Need(!Bool(GetMotorStateJson(), "running"), "auto-stop running state remains true");
    } else if (name == "short_100ms") {
        Run(100); Advance(99999); Need(Energized() && actual < 409, "short run jumped to target");
        const auto before = applied.size(); Advance(1); Off("100ms run did not stop in ramp");
        for (size_t i = before; i < applied.size(); ++i) Need(applied[i].duty == 0, "deadline callback raised duty first");
    } else if (name == "late_timer_deadline") {
        Run(100); const auto before = applied.size(); LateCallback(500000);
        Off("late callback started expired run");
        for (size_t i = before; i < applied.size(); ++i) Need(applied[i].duty == 0, "late callback applied positive duty");
    } else if (name == "late_timer_during_hold") {
        Run(1000); Advance(100000); const auto before = applied.size(); LateCallback(1500000);
        Off("late stop after running failed");
        for (size_t i = before; i < applied.size(); ++i) Need(applied[i].duty == 0, "expired callback ramped before stop");
    } else if (name == "stop_ramp" || name == "stop_hold") {
        Run(5000); Advance(name == "stop_ramp" ? 100000 : 500000); Need(Energized(), "setup not energized");
        const int before = stop_calls; Need(Bool(StopMotor(), "ok"), "stop failed");
        Off("manual stop did not stop actual PWM"); Need(stop_calls > before, "stop used only GPIO latch");
        Advance(1000000); Off("timer resumed cancelled PWM");
    } else if (name == "restart") {
        Run(1000); Advance(400000); StopMotor(); Advance(2000000);
        Run(1000); Off("restart did not reset duty to zero");
        Advance(20000); Need(Energized() && actual < 409, "restart failed to re-enable PWM/ramp");
        StopMotor(); Off("restarted run failed to stop actual PWM");
    } else if (name == "repeat_run") {
        Run(1000); Advance(500000); const auto json = RunMotor(5000);
        Has(json, "already_running"); Need(Int(json, "remaining_ms") == 500, "repeat extended time");
        Advance(500000); Off("repeat run extended deadline");
    } else if (name == "bounds_cooldown_vibration") {
        for (int ms : {INT_MIN, -1, 0, 99, 5001, INT_MAX}) Need(!Bool(RunMotor(ms), "ok"), "invalid duration accepted");
        Off("invalid duration drove PWM"); Need(!MotorSuppressesVibration(), "initial suppression");
        Run(100); Need(MotorSuppressesVibration(), "ramp zero must suppress vibration");
        Advance(100000); Off("short bound failed"); Need(MotorSuppressesVibration(), "cooldown suppression absent");
        Advance(1999999); Has(RunMotor(100), "cooldown"); Need(MotorSuppressesVibration(), "cooldown released early");
        Advance(1); Need(!MotorSuppressesVibration(), "cooldown stuck");
        Run(5000); Advance(5000000); Off("max bound failed");
    } else if (name == "shutdown_ramp" || name == "shutdown_hold" || name == "shutdown_restart") {
        Run(5000);
        if (name == "shutdown_restart") { Advance(100000); StopMotor(); Advance(2000000); Run(5000); }
        Advance(name == "shutdown_hold" ? 500000 : 100000); Need(Energized(), "shutdown setup not energized");
        const int before = stop_calls; InvokeShutdown(); Off("shutdown did not stop actual PWM");
        Need(stop_calls > before, "shutdown only changed GPIO"); RejectAfterFault(); Advance(100000); Off("PWM resumed after shutdown");
    } else if (name == "shutdown_before_set" || name == "shutdown_before_update" || name == "shutdown_after_update") {
        Run(1000); shutdown_hook = name == "shutdown_before_set" ? 1 : name == "shutdown_before_update" ? 2 : 3;
        Advance(20000); Off("concurrent shutdown left PWM energized"); RejectAfterFault();
    } else if (name == "run_set_fail" || name == "run_update_fail") {
        if (name == "run_set_fail") fail_set = 1; else fail_update = 1;
        Need(!Bool(RunMotor(1000), "ok"), "startup duty failure accepted"); Off("startup failure energized"); RejectAfterFault();
    } else if (name == "ramp_set_fail" || name == "ramp_update_fail" || name == "ramp_update_side_effect") {
        Run(1000); Advance(60000); Need(Energized(), "setup absent");
        if (name == "ramp_set_fail") fail_set = 1; else fail_update = 1;
        update_failure_applies = name == "ramp_update_side_effect";
        Advance(20000); Off("ramp update failure did not fail closed"); RejectAfterFault();
    } else if (name == "stop_transient_fail") {
        Run(100); Advance(80000); fail_stop = 1; Advance(20000);
        Need(Energized(), "fake failed stop unexpectedly silenced PWM");
        Advance(20000); Off("timer did not retry actual PWM stop"); RejectAfterFault();
    } else if (name == "stop_persistent_fail") {
        Run(1000); Advance(100000); fail_stop = 100;
        auto json = StopMotor(); Need(!Bool(json, "ok") && Bool(json, "running"), "failed stop falsely reported off");
        Need(MotorSuppressesVibration(), "uncertain PWM output lost suppression"); RejectAfterFault();
        fail_stop = 0; Advance(20000); Off("stop retry did not recover after hardware error cleared"); RejectAfterFault();
    } else if (name == "failure_stop_retry") {
        Run(1000); Advance(100000); fail_update = 1; fail_stop = 1; Advance(20000);
        Need(Energized(), "fake combined failure unexpectedly off"); Advance(20000);
        Off("failed ramp+stop did not retry closure"); RejectAfterFault();
    } else if (name == "metadata") {
        const auto json = GetMotorStateJson();
        Need(Int(json, "pwm_hz") == 1000 && Int(json, "ramp_ms") == 300 &&
             Int(json, "max_duty_percent") == 40 && Int(json, "current_duty_percent") == 0,
             "incorrect PWM metadata");
        Has(json, "duty_command_only_no_current_or_speed_sensor");
    } else throw std::runtime_error("unknown test " + name);
    Need(high_gpio_calls == 0, "PWM service fell back to full-on GPIO high");
}
} // namespace fake

const char* esp_err_to_name(esp_err_t e) { return e == ESP_OK ? "ESP_OK" : "ESP_FAIL"; }
void test_esp_error_check(esp_err_t error, int line) {
    fake::Need(error == ESP_OK, "ESP_ERROR_CHECK line=" + std::to_string(line) + " error=" + std::to_string(error));
}
int64_t esp_timer_get_time() { return fake::now; }
esp_err_t gpio_set_level(gpio_num_t pin, uint32_t level) {
    fake::Need(pin == GPIO_NUM_10 && level <= 1, "wrong GPIO/level");
    if (level) ++fake::high_gpio_calls;
    if (!level && fake::fail_low > 0) { --fake::fail_low; return ESP_FAIL; }
    fake::gpio_latch = static_cast<int>(level); return ESP_OK; // Does NOT override LEDC routing!
}
esp_err_t gpio_config(const gpio_config_t* config) {
    fake::Need(config && config->pin_bit_mask == (1ULL << GPIO_NUM_10), "wrong GPIO mask");
    return fake::fail_config ? ESP_FAIL : ESP_OK;
}
esp_err_t gpio_set_direction(gpio_num_t, gpio_mode_t) { return ESP_OK; }
esp_err_t gpio_reset_pin(gpio_num_t) { fake::routed = false; fake::gpio_latch = 0; return ESP_OK; }
int gpio_get_level(gpio_num_t) { return fake::Energized() ? 1 : 0; }
void CheckChannel(ledc_mode_t mode, ledc_channel_t channel) {
    fake::Need(mode == LEDC_LOW_SPEED_MODE && (channel == LEDC_CHANNEL_1 || channel == LEDC_CHANNEL_0), "wrong LEDC channel");
}
esp_err_t ledc_timer_config(const ledc_timer_config_t* config) {
    fake::Need(config && config->speed_mode == LEDC_LOW_SPEED_MODE &&
               ((config->timer_num == LEDC_TIMER_1 && config->freq_hz == 1000) ||
                (config->timer_num == LEDC_TIMER_0 && config->freq_hz == 25000)) &&
               config->duty_resolution == LEDC_TIMER_10_BIT,
               "wrong PWM timer/frequency/resolution");
    if (fake::fail_timer_config) return ESP_FAIL;
    auto chosen = config->clk_cfg;
    if (fake::force_legacy_xtal && config->timer_num == LEDC_TIMER_1) chosen = LEDC_USE_XTAL_CLK;
    // Actual ESP32-S3 LEDC_LL_GLOBAL_CLOCKS order (NOT SOC_LEDC_CLKS):
    // components/esp_hal_ledc/esp32s3/include/hal/ledc_ll.h:41-45.
    const ledc_clk_cfg_t order[] = {LEDC_USE_APB_CLK, LEDC_USE_XTAL_CLK, LEDC_USE_RC_FAST_CLK};
    auto valid = [config](ledc_clk_cfg_t clock) {
        const uint64_t hz = clock == LEDC_USE_APB_CLK ? 80000000ULL :
                            clock == LEDC_USE_XTAL_CLK ? 40000000ULL : 17500000ULL;
        const uint64_t denominator = static_cast<uint64_t>(config->freq_hz) * (1ULL << config->duty_resolution);
        const uint64_t divisor = ((hz << 8) + denominator / 2) / denominator;
        return divisor > 255 && divisor <= 0x3FFFF;
    };
    if (chosen == LEDC_AUTO_CLK) {
        for (auto clock : order) if (valid(clock)) { chosen = clock; break; }
    }
    if (chosen == LEDC_AUTO_CLK || !valid(chosen)) return ESP_FAIL;
    // ledc.c:695-703 prohibits changing the shared global source when another timer owns it.
    if (fake::shared_clock != LEDC_AUTO_CLK && fake::shared_clock != chosen) {
        for (int i = 0; i < 4; ++i)
            if (i != config->timer_num && fake::timer_acquired[i]) return ESP_FAIL;
    }
    fake::shared_clock = chosen;
    fake::timer_acquired[config->timer_num] = true;
    return ESP_OK;
}
esp_err_t ledc_channel_config(const ledc_channel_config_t* config) {
    fake::Need(config != nullptr, "null channel config"); CheckChannel(config->speed_mode, config->channel);
    fake::Need(config->sleep_mode == LEDC_SLEEP_MODE_NO_ALIVE_NO_PD, "unexpected sleep policy");
    if (config->channel == LEDC_CHANNEL_0) {
        fake::Need(config->gpio_num == GPIO_NUM_14 && config->timer_sel == LEDC_TIMER_0 && config->duty == 0,
                   "unexpected actual backlight configuration");
        fake::backlight_staged = fake::backlight_actual = config->duty;
        fake::backlight_enabled = true; return ESP_OK;
    }
    fake::Need(config->gpio_num == GPIO_NUM_10 && config->timer_sel == LEDC_TIMER_1 && config->duty == 0,
               "channel must initialize GPIO10 at zero");
    if (fake::fail_channel_config) return ESP_FAIL;
    fake::routed = fake::enabled = true; fake::actual = fake::staged = config->duty;
    fake::applied.push_back({fake::now, config->duty}); return ESP_OK;
}
esp_err_t ledc_set_duty(ledc_mode_t mode, ledc_channel_t channel, uint32_t duty) {
    CheckChannel(mode, channel);
    if (channel == LEDC_CHANNEL_0) {
        fake::Need(duty <= 1023, "invalid backlight duty"); fake::backlight_staged = duty; return ESP_OK;
    }
    fake::Need(duty <= 409, "duty above 40% cap");
    if (fake::shutdown_hook == 1) { fake::shutdown_hook = 0; fake::InvokeShutdown(); }
    if (fake::fail_set > 0) { --fake::fail_set; return ESP_FAIL; }
    fake::staged = duty;
    if (fake::block_after_staging) Application::GetInstance().state = kDeviceStateUpgrading;
    if (fake::expire_after_staging) fake::now += 100000;
    return ESP_OK;
}
esp_err_t ledc_update_duty(ledc_mode_t mode, ledc_channel_t channel) {
    CheckChannel(mode, channel);
    if (channel == LEDC_CHANNEL_0) {
        fake::backlight_actual = fake::backlight_staged; fake::backlight_enabled = true; return ESP_OK;
    }
    if (fake::shutdown_hook == 2) { fake::shutdown_hook = 0; fake::InvokeShutdown(); }
    const bool fail = fake::fail_update > 0;
    if (fail) --fake::fail_update;
    if (!fail || fake::update_failure_applies) {
        fake::enabled = true; fake::actual = fake::staged;
        fake::applied.push_back({fake::now, fake::actual});
    }
    if (fake::shutdown_hook == 3) { fake::shutdown_hook = 0; fake::InvokeShutdown(); }
    return fail ? ESP_FAIL : ESP_OK;
}
esp_err_t ledc_stop(ledc_mode_t mode, ledc_channel_t channel, uint32_t idle) {
    CheckChannel(mode, channel); fake::Need(idle == 0, "stop must idle low");
    if (channel == LEDC_CHANNEL_0) { fake::backlight_enabled = false; return ESP_OK; }
    ++fake::stop_calls;
    if (fake::fail_stop > 0) { --fake::fail_stop; return ESP_FAIL; }
    fake::enabled = false; return ESP_OK; // Duty registers persist, update_duty can re-enable!
}
uint32_t ledc_get_duty(ledc_mode_t mode, ledc_channel_t channel) {
    CheckChannel(mode, channel); return channel == LEDC_CHANNEL_0 ? fake::backlight_actual : fake::actual;
}
esp_err_t esp_timer_create(const esp_timer_create_args_t* args, esp_timer_handle_t* timer) {
    ++fake::timer_creates;
    fake::Need(args && args->callback && timer, "invalid timer");
    auto t = std::make_unique<FakeTimer>(); t->args = *args; *timer = t.get();
    fake::timers.push_back(std::move(t)); return ESP_OK;
}
esp_err_t esp_timer_start_periodic(esp_timer_handle_t t, uint64_t us) {
    fake::Need(t && !t->active && us > 0, "bad periodic timer");
    t->active = true; t->period = us; t->next = fake::now + us; return ESP_OK;
}
esp_err_t esp_timer_start_once(esp_timer_handle_t t, uint64_t us) {
    auto result = esp_timer_start_periodic(t, us); if (result == ESP_OK) t->period = 0; return result;
}
esp_err_t esp_timer_stop(esp_timer_handle_t t) {
    if (!t || !t->active) return ESP_ERR_INVALID_STATE; t->active = false; return ESP_OK;
}
esp_err_t esp_timer_delete(esp_timer_handle_t t) {
    if (!t || t->active) return ESP_ERR_INVALID_STATE; t->deleted = true; return ESP_OK;
}
bool esp_timer_is_active(esp_timer_handle_t t) { return t && t->active; }
int xTaskCreate(void (*entry)(void*), const char*, unsigned, void* context, unsigned,
                TaskHandle_t* task) {
    ++fake::worker_creates;
    if (fake::fail_worker) return 0;
    fake::worker.entry = entry;
    fake::worker.context = context;
    *task = &fake::worker;
    fake::worker.next = fake::now;
    return pdPASS;
}
int xTaskNotifyGive(TaskHandle_t task) {
    fake::Need(task == &fake::worker, "wrong notification target");
    fake::worker.next = fake::now;
    return pdPASS;
}
uint32_t ulTaskNotifyTake(int clear, TickType_t wait) {
    fake::Need(clear == pdTRUE && wait > 0, "invalid worker wait");
    fake::worker.next = wait == portMAX_DELAY ? INT64_MAX : fake::now + int64_t(wait) * 10000;
    throw fake::Suspend{};
}
esp_err_t esp_register_shutdown_handler(shutdown_handler_t handler) {
    if (fake::fail_register) return ESP_FAIL; fake::shutdown = handler; return ESP_OK;
}
esp_err_t esp_unregister_shutdown_handler(shutdown_handler_t handler) {
    if (handler != fake::shutdown) return ESP_ERR_INVALID_STATE; fake::shutdown = nullptr; return ESP_OK;
}
int main(int argc, char** argv) {
    if (argc != 2) return 2;
    try {
        fake::Test(argv[1]);
        std::cout << "PASS " << argv[1] << " PWM_updates=" << fake::applied.size()
                  << " stop_calls=" << fake::stop_calls << " timer_callbacks=" << fake::callbacks << '\n';
        return 0;
    } catch (const std::exception& e) { std::cerr << "FAIL " << argv[1] << ": " << e.what() << '\n'; return 1; }
}
