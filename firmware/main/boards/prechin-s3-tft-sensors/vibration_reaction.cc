#include "vibration_reaction.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <esp_attr.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include "application.h"
#include "conversation_light.h"
#include "motor_service.h"
#include "music_stream.h"
#include "prechin_display.h"

extern const char request_pcm_start[] asm("_binary_vibration_request_pcm_start");
extern const char request_pcm_end[] asm("_binary_vibration_request_pcm_end");
extern const char breath_pcm_start[] asm("_binary_breath_request_pcm_start");
extern const char breath_pcm_end[] asm("_binary_breath_request_pcm_end");
extern const char rfid_pcm_start[] asm("_binary_rfid_request_pcm_start");
extern const char rfid_pcm_end[] asm("_binary_rfid_request_pcm_end");
extern const char farewell_pcm_start[] asm("_binary_rfid_farewell_pcm_start");
extern const char farewell_pcm_end[] asm("_binary_rfid_farewell_pcm_end");

namespace {
// Best-effort breadcrumb across warm resets. Do not persist audio or card data.
constexpr uint32_t kWakeMarker = 0x57530000;
RTC_NOINIT_ATTR volatile uint32_t wake_marker;
struct WakeRequest {
    const char* tag;
    const char* signal;
    const char* start;
    const char* end;
    bool startled;
};
const WakeRequest vibration{"VibrationWake", "vibration", request_pcm_start, request_pcm_end, true};
const WakeRequest breath{"BreathWake", "someone_blew_on_you", breath_pcm_start, breath_pcm_end,
                         true};
const WakeRequest arrival{"RfidWake", "owner_arrival", rfid_pcm_start, rfid_pcm_end, false};
const WakeRequest farewell{"RfidWake", "owner_departure", farewell_pcm_start, farewell_pcm_end,
                           false};
bool IsCard(const WakeRequest& request) { return &request == &arrival || &request == &farewell; }
std::atomic<bool> pending{false};
PrechinDisplay* screen = nullptr;
std::mutex input_mutex;
const WakeRequest* current = &vibration;  // Static lifetime, selected under input_mutex.
bool injecting = false;
size_t input_position = 0;
int64_t deadline = 0;
constexpr int64_t kWakeBudgetUs = 25000000;
uint32_t request_id = 0;
constexpr size_t kLeadSamples = 8000;
constexpr size_t kTailSamples = 24000;

void CancelInput() {
    std::lock_guard<std::mutex> lock(input_mutex);
    wake_marker = 0;
    ++request_id;
    injecting = false;
    pending = false;
}
}  // namespace

namespace {
bool CanWake(bool card) {
    auto& app = Application::GetInstance();
    const auto state = app.GetDeviceState();
    if (state != kDeviceStateIdle && state != kDeviceStateConnecting &&
        state != kDeviceStateListening && state != kDeviceStateSpeaking)
        return false;
    // The sensor task also checks this when no input frames are arriving.
    if (pending.load()) {
        std::lock_guard<std::mutex> lock(input_mutex);
        if (pending && esp_timer_get_time() < deadline)
            return card && !IsCard(*current);
        if (pending) {
            wake_marker = 0;
            pending = false;
            const auto expired = request_id;
            ESP_LOGW(current->tag, "expired id=%lu", (unsigned long)expired);
            // Keep replacing microphone samples with silence until this session closes.
            app.RequestCloseListeningChannel([expired]() {
                std::lock_guard<std::mutex> guard(input_mutex);
                return expired == request_id && !pending;
            }, false);
        }
        return card;
    }
    return card || !MotorSuppressesVibration();
}

bool BlockPreviousReply() {
    std::lock_guard<std::mutex> lock(input_mutex);
    if (!pending)
        return false;
    // Old cloud audio must not interrupt the new prompt. Allow the server
    // to respond during trailing silence or just before the end of speech.
    const size_t samples = (current->end - current->start) / sizeof(int16_t);
    return !injecting ? input_position == 0 : input_position < kLeadSamples + samples / 2;
}
}  // namespace

bool RfidWakeEligible() { return CanWake(true); }
bool VibrationWakeEligible() { return CanWake(false); }
bool SensorWakePending() { return pending.load(); }

bool RfidGreetingPending() {
    std::lock_guard<std::mutex> lock(input_mutex);
    return pending.load() && IsCard(*current);
}

// The codec still drains I2S first, preserving real-time pacing. Only this
// sensor event substitutes input; the synthetic instruction is never played.
void ApplyVibrationInput(std::vector<int16_t>& data) {
    std::lock_guard<std::mutex> lock(input_mutex);
    if (!injecting && !pending)
        return;
    if (Application::GetInstance().GetDeviceState() != kDeviceStateListening)
        return;
    const char* pcm_start = current->start;
    const size_t pcm_samples = (current->end - pcm_start) / sizeof(int16_t);
    std::fill(data.begin(), data.end(), int16_t{0});
    if (!injecting || esp_timer_get_time() >= deadline ||
        !Application::GetInstance().GetAudioService().IsAudioProcessorRunning())
        return;
    const size_t begin = std::max(input_position, kLeadSamples);
    const size_t end = std::min(input_position + data.size(), kLeadSamples + pcm_samples);
    if (end > begin) {
        std::memcpy(data.data() + (begin - input_position),
                    pcm_start + (begin - kLeadSamples) * sizeof(int16_t),
                    (end - begin) * sizeof(int16_t));
    }
    input_position += data.size();
    if (input_position >= kLeadSamples + pcm_samples + kTailSamples) {
        wake_marker = 0;
        injecting = false;
        // Keep the priority until the cloud starts its reply or we time out.
        ESP_LOGI(current->tag, "local_input_complete id=%lu samples=%u", (unsigned long)request_id,
                 unsigned(pcm_samples));
    }
}

void InitializeVibrationReaction(PrechinDisplay* display) {
    const auto marker = wake_marker;
    if ((marker & 0xffff0000) == kWakeMarker)
        ESP_LOGW("PrechinBoot", "previous sensor wake source=%u stage=%u",
                 unsigned((marker >> 8) & 0xff), unsigned(marker & 0xff));
    wake_marker = 0;
    screen = display;
    Application::GetInstance().SetWakeGuards(SensorWakePending, BlockPreviousReply);
    Application::GetInstance().AddStateChangeListener([](DeviceState old, DeviceState next) {
        auto wake = conversation_light::Wake::Normal;
        if (pending.load() && next == kDeviceStateListening) {
            std::lock_guard<std::mutex> lock(input_mutex);
            if (!pending)
                return;
            input_position = 0;
            injecting = true;
            if (current == &arrival)
                wake = conversation_light::Wake::Arrival;
            else if (current == &farewell)
                wake = conversation_light::Wake::Departure;
            else
                wake = conversation_light::Wake::Startled;
            wake_marker = (wake_marker & 0xffffff00) | 2;
            ESP_LOGI(current->tag, "voice_request_start id=%lu", (unsigned long)request_id);
        } else if (next != kDeviceStateConnecting && next != kDeviceStateListening) {
            CancelInput();
        }
        conversation_light::OnState(old, next, wake);
        if (screen && (old == kDeviceStateSpeaking || next == kDeviceStateIdle))
            screen->SetVibrationFace(false);
    });
}

namespace {
void RequestReaction(const WakeRequest& request) {
    const bool card = IsCard(request);
    if (!screen || !(card ? RfidWakeEligible() : VibrationWakeEligible()))
        return;
    auto& app = Application::GetInstance();
    if (!app.PreparePriorityWake())
        return;
    if (&request == &farewell)
        conversation_light::LeaveVip();
    StopMusicStream("wake_pause");
    const auto expires = esp_timer_get_time() + kWakeBudgetUs;
    {
        std::lock_guard<std::mutex> lock(input_mutex);
        injecting = false;
        input_position = 0;
        current = &request;
        deadline = expires;
        ++request_id;
        const unsigned source = card ? 3U : (&request == &breath ? 2U : 1U);
        wake_marker = kWakeMarker | (source << 8) | 1U;
        pending = true;
    }
    // Reuse a pending channel open. Scheduling a second open could replay
    // a lower-priority wake word or tear down the replacement input.
    if (app.GetDeviceState() != kDeviceStateConnecting && !app.TryStartConversation(expires)) {
        CancelInput();
        ESP_LOGW(request.tag, "conversation unavailable");
        return;
    }
    screen->SetMusicActive(false);
    screen->SetVibrationFace(request.startled);
    if (card)
        screen->SetEmotion("happy");
    ESP_LOGI(request.tag, "reaction_start signal=%s emotion=%s voice=configured_cloud input=audio",
             request.signal, request.startled ? "confused" : "happy");
}
}  // namespace

void RequestVibrationReaction() { RequestReaction(vibration); }
void RequestBreathReaction() { RequestReaction(breath); }
void RequestRfidReaction() {
    // Arrival grants privileges on successful listening. Departure revokes
    // them immediately, even when the farewell cannot reach the server.
    RequestReaction(conversation_light::IsVip() ? farewell : arrival);
}
