#include "application.h"
#include "assets/lang_config.h"
#include "button.h"
#include "codecs/no_audio_codec.h"
#include "config.h"
#include "music_stream.h"
#include "prechin_display.h"
#include "quiet_audio.h"
#include "screen_mcp_endpoint.h"
#include "wifi_board.h"

#include <driver/spi_common.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_panel_vendor.h>
#include <esp_log.h>
#include <algorithm>

class PrechinAudioCodec : public NoAudioCodecSimplex {
    std::recursive_mutex output_mutex_;

public:
    using NoAudioCodecSimplex::NoAudioCodecSimplex;
    void EnableOutput(bool enabled) override {
        std::lock_guard<std::recursive_mutex> lock(output_mutex_);
        if (!enabled && MusicStreamActive())
            return;
        NoAudioCodecSimplex::EnableOutput(enabled);
    }
    void OutputMusic(std::vector<int16_t>& data) {
        std::lock_guard<std::recursive_mutex> lock(output_mutex_);
        if (!MusicStreamActive() || Application::GetInstance().GetDeviceState() != kDeviceStateIdle)
            return;
        NoAudioCodecSimplex::EnableOutput(true);
        OutputData(data);
    }
    void OutputData(std::vector<int16_t>& data) override {
        std::lock_guard<std::recursive_mutex> lock(output_mutex_);
        if (ScreenAudioQuiet()) {
            std::fill(data.begin(), data.end(), 0);
        }
        NoAudioCodecSimplex::OutputData(data);
    }
};

class PrechinS3TftBoard : public WifiBoard {
private:
    PrechinDisplay* display_ = nullptr;
    Button boot_button_;
    Button volume_up_button_;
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
        volume_up_button_.OnClick([this]() {
            auto* codec = GetAudioCodec();
            codec->SetOutputVolume(std::min(100, codec->output_volume() + 10));
            display_->ShowNotification(Lang::Strings::VOLUME +
                                       std::to_string(codec->output_volume()));
        });
        volume_up_button_.OnLongPress([this]() { GetAudioCodec()->SetOutputVolume(100); });
        volume_down_button_.OnClick([this]() {
            auto* codec = GetAudioCodec();
            codec->SetOutputVolume(std::max(0, codec->output_volume() - 10));
            display_->ShowNotification(Lang::Strings::VOLUME +
                                       std::to_string(codec->output_volume()));
        });
        volume_down_button_.OnLongPress([this]() { GetAudioCodec()->SetOutputVolume(0); });
    }

public:
    PrechinS3TftBoard()
        : boot_button_(BOOT_BUTTON_GPIO),
          volume_up_button_(VOLUME_UP_BUTTON_GPIO),
          volume_down_button_(VOLUME_DOWN_BUTTON_GPIO) {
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

DECLARE_BOARD(PrechinS3TftBoard);
