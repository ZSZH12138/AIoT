#include "rfid_service.h"
#include "application.h"
#include "rfid_policy.h"
#include "sensor_service.h"

#include <driver/gpio.h>
#include <esp_log.h>
#include <esp_rom_sys.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <atomic>
#include <utility>

namespace {
using rfid_detail::Event;
using rfid_detail::Tag;
constexpr const char* kTag = "RfidWake";
// Same software SPI pins and protocol as the RAM-only RC522 hardware probe.
constexpr gpio_num_t CS = GPIO_NUM_17, CLK = GPIO_NUM_12, MOSI = GPIO_NUM_11, MISO = GPIO_NUM_13,
                     RST = GPIO_NUM_18;
enum {
    CMD = 1,
    IRQ = 4,
    ERR = 6,
    FIFO = 9,
    LEVEL = 10,
    CONTROL = 12,
    FRAMING = 13,
    COLL = 14,
    MODE = 17,
    TX = 20,
    VERSION = 55
};

static void wait_ms(uint32_t ms) {
    // The shipping firmware uses 100 Hz ticks, while the RAM probe used 1000 Hz.
    vTaskDelay((ms * configTICK_RATE_HZ + 999) / 1000);
}
static uint8_t transfer(uint8_t out) {
    uint8_t in = 0;
    for (int bit = 7; bit >= 0; --bit) {
        gpio_set_level(MOSI, (out >> bit) & 1);
        esp_rom_delay_us(1);
        gpio_set_level(CLK, 1);
        esp_rom_delay_us(1);
        in = (in << 1) | gpio_get_level(MISO);
        gpio_set_level(CLK, 0);
    }
    return in;
}
static uint8_t reg_io(uint8_t address, uint8_t data) {
    gpio_set_level(CS, 0);
    transfer(address);
    uint8_t result = transfer(data);
    gpio_set_level(CS, 1);
    return result;
}
static uint8_t rd(int reg) { return reg_io(0x80 | (reg << 1), 0); }
static void wr(int reg, int value) { reg_io(reg << 1, value); }

static esp_err_t ConfigurePins() {
    gpio_set_level(CS, 1);
    gpio_set_level(RST, 0);
    gpio_set_level(CLK, 0);
    gpio_set_level(MOSI, 0);
    gpio_config_t c{};
    c.pin_bit_mask = (1ULL << CS) | (1ULL << CLK) | (1ULL << MOSI) | (1ULL << RST);
    c.mode = GPIO_MODE_OUTPUT;
    esp_err_t err = gpio_config(&c);
    if (err != ESP_OK)
        return err;
    c.pin_bit_mask = 1ULL << MISO;
    c.mode = GPIO_MODE_INPUT;
    c.pull_down_en = GPIO_PULLDOWN_ENABLE;
    return gpio_config(&c);
}

static bool InitReader(uint8_t& version) {
    gpio_set_level(RST, 0);
    wait_ms(15);
    gpio_set_level(RST, 1);
    wait_ms(55);
    version = rd(VERSION);
    const uint8_t v = version;
    bool stable = v != 0 && v != 0xff;
    for (int i = 0; i < 6; i++)
        stable &= rd(VERSION) == v;
    wr(0x2c, 0x43);
    bool probe = rd(0x2c) == 0x43;
    wr(0x2c, 0);
    probe &= rd(0x2c) == 0;
    if (!stable || !probe)
        return false;
    wr(0x12, 0);
    wr(0x13, 0);
    wr(0x24, 0x26);
    wr(0x2a, 0x80);
    wr(0x2b, 0xa9);  // ~40 kHz timer
    wr(0x2d, 0xe8);
    wr(0x2c, 3);  // 25 ms
    wr(0x15, 0x40);
    wr(MODE, 0x3d);
    wr(TX, rd(TX) | 3);
    wait_ms(20);
    return (rd(TX) & 3) == 3;
}

static uint16_t crc_a(const uint8_t* s, int len) {
    uint16_t crc = 0x6363;
    while (len--) {
        uint8_t x = *s++ ^ crc;
        x ^= x << 4;
        crc = (crc >> 8) ^ ((uint16_t)x << 8) ^ ((uint16_t)x << 3) ^ (x >> 4);
    }
    return crc;
}

// REQA/WUPA, anticollision and selection only. Never authenticate or write.
static int exchange(const uint8_t* src, int len, int bits, uint8_t* dst, int expected) {
    wr(CMD, 0);
    wr(IRQ, 0x7f);
    wr(LEVEL, 0x80);
    for (int i = 0; i < len; i++)
        wr(FIFO, src[i]);
    wr(FRAMING, bits);
    wr(CMD, 0x0c);
    wr(FRAMING, 0x80 | bits);
    int64_t until = esp_timer_get_time() + 60000;
    for (;;) {
        uint8_t irq = rd(IRQ);
        if (irq & 0x30)
            break;
        if (irq & 1)
            return 0;
        if (esp_timer_get_time() >= until)
            return -1;
        wait_ms(1);
    }
    if (rd(ERR) & 0x1b)
        return -2;
    if (rd(LEVEL) != expected || (rd(CONTROL) & 7))
        return -3;
    for (int i = 0; i < expected; i++)
        dst[i] = rd(FIFO);
    return 1;
}
static int Scan(Tag* tag) {
    uint8_t atqa[2];
    uint8_t msg[9] = {0x52}, data[5];
    wr(COLL, rd(COLL) & 0x7f);
    int ret = exchange(msg, 1, 7, atqa, 2);
    if (ret != 1)
        return ret;
    for (int level = 0; level < 3; level++) {
        msg[0] = 0x93 + 2 * level;
        msg[1] = 0x20;
        if (exchange(msg, 2, 0, data, 5) != 1)
            return -4;
        if ((data[0] ^ data[1] ^ data[2] ^ data[3]) != data[4])
            return -5;
        bool cascade = data[0] == 0x88 && level < 2;
        size_t n = cascade ? 3 : 4;
        if (tag->len + n > sizeof tag->id)
            return -6;
        std::memcpy(tag->id + tag->len, data + (cascade ? 1 : 0), n);
        tag->len += n;
        msg[1] = 0x70;
        std::memcpy(msg + 2, data, 5);
        uint16_t crc = crc_a(msg, 7);
        msg[7] = crc;
        msg[8] = crc >> 8;
        if (exchange(msg, 9, 0, data, 3) != 1)
            return -7;
        if (crc_a(data, 1) != (data[1] | (data[2] << 8)))
            return -8;
        if (bool(data[0] & 4) != cascade)
            return -9;
        if (!cascade)
            return 1;
    }
    return -10;
}

class RfidService {
public:
    void Start(std::function<void()> on_wake, std::function<bool()> eligible) {
        if (started_.exchange(true))
            return;
        on_wake_ = std::move(on_wake);
        eligible_ = std::move(eligible);
        if (xTaskCreate(Entry, "rfid_reader", 4096, this, 1, nullptr) != pdPASS) {
            ESP_LOGE(kTag, "reader task unavailable");
        }
    }

private:
    std::atomic<bool> started_{false};
    std::atomic<bool> pending_{false};
    std::atomic<unsigned> revision_{0};
    std::function<void()> on_wake_;
    std::function<bool()> eligible_;

    static void Entry(void* arg) {
        static_cast<RfidService*>(arg)->Loop();
        vTaskDelete(nullptr);
    }

    bool Eligible() const { return !SensorDiagnostics() && eligible_ && eligible_(); }

    void Queue() {
        if (!on_wake_ || pending_.exchange(true))
            return;
        const unsigned revision = revision_.load();
        const int64_t deadline = esp_timer_get_time() + 750000;
        Application::GetInstance().Schedule([this, revision, deadline]() {
            if (revision_.load() == revision && esp_timer_get_time() < deadline && Eligible()) {
                ESP_LOGI(kTag, "wake callback");
                on_wake_();
            }
            pending_ = false;
        });
    }

    void Loop() {
        if (ConfigurePins() != ESP_OK) {
            ESP_LOGE(kTag, "GPIO configuration failed");
            return;
        }
        rfid_detail::PresentationGate gate;
        bool ready = false, reported = false;
        uint8_t version = 0;
        int errors = 0;
        for (;;) {
            if (!ready) {
                if (!InitReader(version)) {
                    if (!reported)
                        ESP_LOGW(kTag, "reader unavailable; retrying in background");
                    reported = true;
                    wait_ms(3000);
                    continue;
                }
                ready = true;
                reported = false;
                errors = 0;
                ESP_LOGI(kTag, "ready version=0x%02X CS=17 SCK=12 MOSI=11 MISO=13 RST=18", version);
            }
            bool eligible = Eligible();
            Tag tag{};
            int result = Scan(&tag);
            eligible = eligible && Eligible();
            if (!eligible)
                ++revision_;
            if (result < 0)
                ++errors;
            else
                errors = 0;
            if (rd(VERSION) != version || (rd(TX) & 3) != 3 || errors >= 8) {
                ++revision_;
                gate.Observe(-1, {}, false);
                ready = false;
                wait_ms(500);
                continue;
            }
            const auto event = gate.Observe(result, tag, eligible);
            if (event == Event::Wake || event == Event::Suppressed) {
                ESP_LOGI(kTag, "tag recognized uid_bytes=%u wake=%d", unsigned(tag.len),
                         event == Event::Wake);
                if (event == Event::Wake)
                    Queue();
            } else if (event == Event::Removed) {
                ++revision_;
                ESP_LOGI(kTag, "removed");
            }
            // Reset the field between independent selection attempts, including while busy.
            wr(TX, rd(TX) & ~3);
            wait_ms(55);
            wr(TX, rd(TX) | 3);
            wait_ms(40);
        }
    }
};
}  // namespace

void StartRfidService(std::function<void()> on_wake, std::function<bool()> eligible) {
    static RfidService service;
    service.Start(std::move(on_wake), std::move(eligible));
}
