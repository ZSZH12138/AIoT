#include "application.h"
#include "assets/lang_config.h"
#include "button.h"
#include "codecs/no_audio_codec.h"
#include "config.h"
#include "conversation_light.h"
#include "mcp_server.h"
#include "motor_service.h"
#include "music_stream.h"
#include "prechin_display.h"
#include "quiet_audio.h"
#include "rfid_service.h"
#include "screen_mcp_endpoint.h"
#include "sensor_service.h"
#include "settings.h"
#include "vibration_reaction.h"
#include "volume_policy.h"
#include "wifi_board.h"

#include <driver/spi_common.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_panel_vendor.h>
#include <esp_log.h>
#include <esp_system.h>
#include <algorithm>
#include <atomic>

class PrechinAudioCodec : public NoAudioCodecSimplex {
    std::recursive_mutex output_mutex_;
    std::mutex volume_mutex_;
    std::atomic<int32_t> gain_q16_{0};

    void ApplyVolume(int level) {
        output_volume_ = level;
        gain_q16_.store(prechin::volume::GainQ16(level));
        ESP_LOGI("PrechinAudio", "volume=%d legacy=%d gain_q16=%d", level,
                 prechin::volume::Legacy(level), int(gain_q16_.load()));
    }

    static void SaveVolume(Settings& settings, int level) {
        settings.SetInt("output_volume", prechin::volume::Legacy(level));
        settings.SetInt("volume_65_v1", level);
    }

    int Write(const int16_t* data, int samples) override {
        std::lock_guard<std::mutex> lock(data_if_mutex_);
        const int32_t gain = gain_q16_.load();
        // Even full-scale PCM16 fits in int32_t at the calibrated maximum.
        std::vector<int32_t> buffer(samples);
        for (int i = 0; i < samples; ++i)
            buffer[i] = int32_t(data[i]) * gain;
        size_t written = 0;
        const size_t bytes = samples * sizeof(int32_t);
        const uint32_t timeout_ms = 100 + (1000ULL * samples) / AUDIO_OUTPUT_SAMPLE_RATE;
        const auto err = i2s_channel_write(tx_handle_, buffer.data(), bytes, &written, timeout_ms);
        if (err != ESP_OK || written != bytes) {
            ESP_LOGW("PrechinAudio", "TX %s, wrote %u/%u bytes", esp_err_to_name(err),
                     unsigned(written), unsigned(bytes));
        }
        return int(written / sizeof(int32_t));
    }

public:
    using NoAudioCodecSimplex::NoAudioCodecSimplex;
    void Start() override {
        std::lock_guard<std::mutex> lock(volume_mutex_);
        Settings settings("audio", true);
        const int legacy = settings.GetInt("output_volume", prechin::volume::kLegacyMax);
        const int saved = settings.GetInt("volume_65_v1", -1);
        const int level = prechin::volume::Restore(legacy, saved);
        ApplyVolume(level);
        if (saved != level || prechin::volume::Legacy(level) != legacy)
            SaveVolume(settings, level);
    }
    void SetOutputVolume(int volume) override {
        std::lock_guard<std::mutex> lock(volume_mutex_);
        const int level = prechin::volume::Logical(volume);
        ApplyVolume(level);
        Settings settings("audio", true);
        SaveVolume(settings, level);
    }
    bool InputData(std::vector<int16_t>& data) override {
        const bool ok = NoAudioCodecSimplex::InputData(data);
        if (ok)
            ApplyVibrationInput(data);
        return ok;
    }
    void EnableOutput(bool enabled) override {
        std::lock_guard<std::recursive_mutex> lock(output_mutex_);
        if (!enabled && MusicStreamActive())
            return;
        NoAudioCodecSimplex::EnableOutput(enabled);
    }
    void OutputMusic(std::vector<int16_t>& data) {
        std::lock_guard<std::recursive_mutex> lock(output_mutex_);
        if (!conversation_light::IsVip() || !MusicStreamActive() ||
            Application::GetInstance().GetDeviceState() != kDeviceStateIdle)
            return;
        OutputData(data);
    }
    void OutputData(std::vector<int16_t>& data) override {
        std::lock_guard<std::recursive_mutex> lock(output_mutex_);
        if (data.empty())
            return;
        if (!output_enabled())
            NoAudioCodecSimplex::EnableOutput(true);
        if (ScreenAudioQuiet()) {
            std::fill(data.begin(), data.end(), int16_t{0});
        }
        NoAudioCodecSimplex::OutputData(data);
    }
};

class PrechinS3TftSensorsBoard : public WifiBoard {
private:
    PrechinDisplay* display_ = nullptr;
    Button boot_button_;
    Button volume_down_button_;

    void InitializeDisplay() {
        // Deselect the untested touch controller before enabling the shared SPI bus.
        gpio_set_level(DISPLAY_TOUCH_CS_PIN, 1);
        gpio_set_direction(DISPLAY_TOUCH_CS_PIN, GPIO_MODE_OUTPUT);
        gpio_set_direction(DISPLAY_TOUCH_IRQ_PIN, GPIO_MODE_INPUT);

        spi_bus_config_t bus = {};
        bus.mosi_io_num = DISPLAY_MOSI_PIN;
        bus.miso_io_num = DISPLAY_MISO_PIN;
        bus.sclk_io_num = DISPLAY_CLK_PIN;
        bus.quadwp_io_num = GPIO_NUM_NC;
        bus.quadhd_io_num = GPIO_NUM_NC;
        bus.max_transfer_sz = DISPLAY_WIDTH * 20 * sizeof(uint16_t);
        ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO));

        esp_lcd_panel_io_spi_config_t io_config = {};
        io_config.cs_gpio_num = DISPLAY_CS_PIN;
        io_config.dc_gpio_num = DISPLAY_DC_PIN;
        io_config.spi_mode = 0;
        io_config.pclk_hz = 10 * 1000 * 1000;
        io_config.trans_queue_depth = 10;
        io_config.lcd_cmd_bits = 8;
        io_config.lcd_param_bits = 8;
        esp_lcd_panel_io_handle_t io = nullptr;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI2_HOST, &io_config, &io));

        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = DISPLAY_RST_PIN;
        panel_config.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
        panel_config.bits_per_pixel = 16;
        esp_lcd_panel_handle_t panel = nullptr;
        ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(io, &panel_config, &panel));
        ESP_ERROR_CHECK(esp_lcd_panel_reset(panel));
        ESP_ERROR_CHECK(esp_lcd_panel_init(panel));
        // This panel needs normal polarity: inversion turns RGB into CMY and swaps black/white.
        ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel, false));
        ESP_ERROR_CHECK(esp_lcd_panel_swap_xy(panel, false));
        ESP_ERROR_CHECK(esp_lcd_panel_mirror(panel, false, false));
        display_ = new PrechinDisplay(io, panel);
    }

    void InitializeButtons() {
        boot_button_.OnClick([this]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            app.ToggleChatState();
        });
        volume_down_button_.OnClick([this]() {
            auto* codec = GetAudioCodec();
            codec->SetOutputVolume(std::max(0, codec->output_volume() - 10));
            display_->ShowNotification(Lang::Strings::VOLUME +
                                       std::to_string(codec->output_volume()));
        });
        volume_down_button_.OnLongPress([this]() { GetAudioCodec()->SetOutputVolume(0); });
    }

public:
    PrechinS3TftSensorsBoard()
        : boot_button_(BOOT_BUTTON_GPIO), volume_down_button_(VOLUME_DOWN_BUTTON_GPIO) {
        conversation_light::Initialize();
        ESP_LOGI("PrechinBoot", "reset_reason=%d", int(esp_reset_reason()));
        InitializeMotorService();
        InitializeDisplay();
        ESP_LOGI("PrechinBoot", "Display initialized");
        (void)ScreenAudioQuiet();  // Load before audio workers start.
        InitializeButtons();
        display_->RegisterScreenTools();
        GetBacklight()->RestoreBrightness();
        ESP_LOGI("PrechinBoot", "Starting screen endpoint");
        StartScreenMcpEndpoint();
        ESP_LOGI("PrechinBoot", "Starting music worker");
        StartMusicStream([this](std::vector<int16_t>& pcm) {
            static_cast<PrechinAudioCodec*>(GetAudioCodec())->OutputMusic(pcm);
        });
        InitializeVibrationReaction(display_);
        auto& mcp = McpServer::GetInstance();
        mcp.AddTool("self.motor.run",
                    "以低速PWM软启动驱动已接好的小电机，指定毫秒后自动停止。用户要求电机转动、启动"
                    "风扇时调用。"
                    "默认1000毫秒，允许100到5000毫秒；1秒=1000毫秒。"
                    "运行中不能续时，停止后需等2秒再启动；不要循环调用来延长运行。"
                    "时长包含软启动过程，不提供全速模式。ok=false表示请求未成功执行。"
                    "返回的是控制输出状态，没有转速反馈，不能保证或确认实际转动。",
                    PropertyList({Property("duration_ms", kPropertyTypeInteger, 1000, 100, 5000)}),
                    [](const PropertyList& properties) -> ReturnValue {
                        return RunMotor(properties["duration_ms"].value<int>());
                    });
        mcp.AddTool("self.motor.stop", "立即关闭电机控制输出，不必等待定时结束。", PropertyList(),
                    [](const PropertyList&) -> ReturnValue { return StopMotor(); });
        mcp.AddTool(
            "self.motor.get_state",
            "查询电机控制输出、自动停止剩余毫秒和冷却时间；无转速传感器，不能据此声称轴确实在转。",
            PropertyList(), [](const PropertyList&) -> ReturnValue { return GetMotorStateJson(); });
        Application::GetInstance().AddStateChangeListener([](DeviceState, DeviceState next) {
            if (next == kDeviceStateUpgrading || next == kDeviceStateWifiConfiguring ||
                next == kDeviceStateFatalError)
                StopMotor();
        });
        McpServer::GetInstance().AddTool(
            "self.environment.get_current",
            "读取设备附近 DHT11 实时温度（摄氏度）和相对湿度（%RH）。用户询问现在的室温、"
            "温湿度、冷热或干湿时必须调用本工具，不能用天气或记忆代替。数据每3秒更新，"
            "返回 age_ms。仅贵宾模式可查询。error=vip_required 时请提示用户待机时刷卡进入"
            "绿灯贵宾模式，不要报数值。其他 ok=false 表示传感器暂不可用，不得编造数值。",
            PropertyList(), [](const PropertyList&) -> ReturnValue {
                ESP_LOGI("EnvironmentTool", "get_current");
                return GetEnvironmentReadingJson();
            });
        StartSensorService(RequestVibrationReaction, VibrationWakeEligible, RequestBreathReaction);
        StartRfidService(RequestRfidReaction, RfidWakeEligible);
        ESP_LOGI("PrechinBoot", "Board initialization complete");
    }

    AudioCodec* GetAudioCodec() override {
        static PrechinAudioCodec codec(AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
                                       AUDIO_I2S_SPK_GPIO_BCLK, AUDIO_I2S_SPK_GPIO_LRCK,
                                       AUDIO_I2S_SPK_GPIO_DOUT, AUDIO_I2S_MIC_GPIO_SCK,
                                       AUDIO_I2S_MIC_GPIO_WS, AUDIO_I2S_MIC_GPIO_DIN);
        return &codec;
    }

    Display* GetDisplay() override { return display_; }

    Backlight* GetBacklight() override {
        static PwmBacklight backlight(DISPLAY_BACKLIGHT_PIN, false);
        return &backlight;
    }
    // Board::GetLed() supplies NoLed: GPIO48 is the LCD MISO line.
};

DECLARE_BOARD(PrechinS3TftSensorsBoard);
