#include "music_stream.h"
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <mbedtls/base64.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include "application.h"
#include "board.h"
#include "cjson_utils.h"
#include "display/lvgl_display/lvgl_image.h"
#include "music_policy.h"
#if CONFIG_BOARD_TYPE_PRECHIN_S3_TFT_SENSORS
#include "../prechin-s3-tft-sensors/conversation_light.h"
#include "../prechin-s3-tft-sensors/prechin_display.h"
#include "../prechin-s3-tft-sensors/vibration_reaction.h"
#else
#include "../prechin-s3-tft/prechin_display.h"
#endif

namespace {
#if CONFIG_BOARD_TYPE_PRECHIN_S3_TFT_SENSORS
constexpr bool kProtectFollowUp = true;
#else
constexpr bool kProtectFollowUp = false;
#endif

bool PlaybackAllowed() {
#if CONFIG_BOARD_TYPE_PRECHIN_S3_TFT_SENSORS
    return conversation_light::IsVip();
#else
    return true;
#endif
}

uint64_t Now() { return esp_timer_get_time() / 1000; }
std::mutex gate;
music_detail::Session session;
music_detail::ReplyGate reply_gate;
uint64_t track_revision = 0;
bool view_scheduled = false;
music_detail::View view;
std::atomic<bool> active{false};
std::deque<std::array<int16_t, 480>> packets;
std::function<void(std::vector<int16_t>&)> output;
uint64_t requested = 0, last_packet = 0;
uint32_t frames = 0, dropped = 0, last_peak = 0;
uint64_t closing_at = 0;
std::string event;
uint32_t event_session = 0;
music_detail::Cover cover;
std::unique_ptr<uint8_t, decltype(&heap_caps_free)> cover_data(nullptr, heap_caps_free);
std::unique_ptr<LvglImage> cover_ready;
void ClearCover() {
    cover.Cancel();
    cover_data.reset();
    cover_ready.reset();
}
void PublishCover() {
    uint32_t id;
    uint64_t revision;
    auto holder = std::make_shared<std::unique_ptr<LvglImage>>();
    {
        std::lock_guard<std::mutex> lock(gate);
        if (!session.active || !cover_ready)
            return;
        id = session.id;
        revision = track_revision;
        *holder = std::move(cover_ready);
    }
    Application::GetInstance().Schedule([holder, id, revision]() {
        {
            std::lock_guard<std::mutex> lock(gate);
            if (!session.active || session.id != id || track_revision != revision)
                return;
        }
        static_cast<PrechinDisplay*>(Board::GetInstance().GetDisplay())
            ->SetMusicCover(std::move(*holder));
    });
}
void StopLocked(const char* reason) {
    if (session.active || session.pending) {
        event = reason;
        event_session = session.id;
    }
    active = false;
    session.Stop();
    ClearCover();
    packets.clear();
}

// A single queued callback always renders the latest state. Frequent host updates cannot
// build an unbounded main-loop queue, and a queued old update cannot resurrect a stopped view.
void ShowMetadata() {
    {
        std::lock_guard<std::mutex> lock(gate);
        if (view_scheduled)
            return;
        view_scheduled = true;
    }
    Application::GetInstance().Schedule([]() {
        music_detail::View latest;
        bool showing;
        {
            std::lock_guard<std::mutex> lock(gate);
            view_scheduled = false;
            latest = view;
            showing = session.active;
        }
        // Font layout and display locking do not hold the PCM queue mutex.
        auto display = static_cast<PrechinDisplay*>(Board::GetInstance().GetDisplay());
        display->SetMusicView(latest);
        display->SetMusicActive(showing);
    });
}
void Worker(void*) {
    auto& app = Application::GetInstance();
    std::vector<int16_t> pcm(480);
    for (;;) {
        bool play = false, ready = false, close = false;
        uint32_t ready_id = 0;
        std::string emitted;
        uint32_t emitted_id = 0;
        {
            std::lock_guard<std::mutex> lock(gate);
            const auto state = app.GetDeviceState();
            const auto now = Now();
            if ((session.pending || session.active) && !PlaybackAllowed())
                StopLocked("vip_required");
            if (session.pending) {
                reply_gate.Observe(state == kDeviceStateSpeaking);
                const bool playback_idle = app.GetAudioService().IsPlaybackIdle();
                if (kProtectFollowUp)
                    reply_gate.WatchListening(now, state == kDeviceStateListening,
                                              app.IsVoiceDetected(), playback_idle);
                if (now - requested > (kProtectFollowUp ? 60000 : 15000))
                    StopLocked("timeout");
                else if (now - requested >= 2000 &&
                         reply_gate.Ready(state == kDeviceStateIdle, state == kDeviceStateListening,
                                          playback_idle)) {
                    if (state == kDeviceStateIdle) {
                        session.pending = false;
                        session.active = true;
                        active = true;
                        last_packet = now;
                        ready = true;
                        ready_id = session.id;
                    } else if (state == kDeviceStateListening &&
                               (!kProtectFollowUp || reply_gate.CanFinishListening(now)) &&
                               now - closing_at >= 500) {
                        closing_at = now;
                        ready_id = session.id;
                        close = true;
                    }
                }
            }
            if (session.active) {
                if (state != kDeviceStateIdle)
                    StopLocked("wake_pause");
                else if (now - last_packet > 500)
                    StopLocked("underrun");
                else if (!packets.empty()) {
                    std::copy(packets.front().begin(), packets.front().end(), pcm.begin());
                    packets.pop_front();
                    play = true;
                }
            }
            emitted.swap(event);
            emitted_id = event_session;
        }
        if (close) {
            app.RequestCloseListeningChannel([ready_id]() {
                auto& app = Application::GetInstance();
                std::lock_guard<std::mutex> lock(gate);
                if (kProtectFollowUp && (app.PriorityWakePending() || app.IsVoiceDetected() ||
                                         !reply_gate.CanFinishListening(Now())))
                    return false;
                return PlaybackAllowed() && session.pending && session.id == ready_id &&
                       !reply_gate.started_idle;
            });
        }
        if (ready && active && PlaybackAllowed() && app.GetDeviceState() == kDeviceStateIdle) {
            printf("MUSIC_READY %lu\n", static_cast<unsigned long>(ready_id));
            fflush(stdout);
            ShowMetadata();
            PublishCover();
        }
        if (!emitted.empty()) {
            ShowMetadata();
            printf("MUSIC_EVENT %s %lu\n", emitted.c_str(), static_cast<unsigned long>(emitted_id));
            fflush(stdout);
        }
        if (play && active && app.GetDeviceState() == kDeviceStateIdle) {
            uint32_t peak = 0;
            for (int16_t x : pcm)
                peak = std::max(peak, static_cast<uint32_t>(std::abs(static_cast<int>(x))));
            output(pcm);
            std::lock_guard<std::mutex> lock(gate);
            ++frames;
            last_peak = peak;
        } else {
            // At 100 Hz, 5 ms rounds down to zero ticks. Always block so the
            // lower-priority startup and idle tasks can run after a reset.
            vTaskDelay(std::max<TickType_t>(1, pdMS_TO_TICKS(5)));
        }
    }
}
}  // namespace
bool MusicStreamActive() { return active.load(); }
void StopMusicStream(const char* reason) {
    std::lock_guard<std::mutex> lock(gate);
    StopLocked(reason);
}
void StartMusicStream(std::function<void(std::vector<int16_t>&)> callback) {
    output = std::move(callback);
    Application::GetInstance().AddStateChangeListener([](DeviceState, DeviceState next) {
        std::lock_guard<std::mutex> lock(gate);
        if (session.pending)
            reply_gate.Observe(next == kDeviceStateSpeaking);
        if (next != kDeviceStateIdle &&
            (session.active || (session.pending && (reply_gate.started_idle ||
                                                    (kProtectFollowUp && next == kDeviceStateConnecting)))))
            StopLocked("wake_pause");
    });
    if (xTaskCreate(Worker, "music_pcm", 4096, nullptr, 3, nullptr) != pdPASS)
        puts("MUSIC_ERROR worker_failed");
}
bool HandleMusicLine(const std::string& line) {
    if (line.starts_with("MUSIC_VIEW ")) {
        if (line.size() > 3000) {
            puts("MUSIC_ERROR invalid_view");
            return true;
        }
        CJsonUniquePtr json(cJSON_ParseWithOpts(line.c_str() + 11, nullptr, true));
        auto number = [&json](const char* name, int64_t low, int64_t high, int64_t& result) {
            auto value = cJSON_GetObjectItemCaseSensitive(json.get(), name);
            if (!cJSON_IsNumber(value) || !std::isfinite(value->valuedouble) ||
                value->valuedouble < low || value->valuedouble > high ||
                std::floor(value->valuedouble) != value->valuedouble)
                return false;
            result = static_cast<int64_t>(value->valuedouble);
            return true;
        };
        auto text = [&json](const char* name, std::string& result, size_t limit) {
            auto value = cJSON_GetObjectItemCaseSensitive(json.get(), name);
            if (!cJSON_IsString(value) || !ValidMusicText(value->valuestring) ||
                strlen(value->valuestring) > limit)
                return false;
            result = value->valuestring;
            return true;
        };
        int64_t id = 0, position = -1, duration = 0;
        music_detail::View next;
        if (!cJSON_IsObject(json.get()) || !number("session", 1, UINT32_MAX, id) ||
            !number("position_ms", -1, 86400000, position) ||
            !number("duration_ms", 0, 86400000, duration) ||
            !music_detail::Timeline(position, duration) || !text("track", next.track, 120) ||
            next.track.empty() || !text("title", next.title, 240) ||
            !text("artist", next.artist, 240) || !text("lyric", next.lyric, 240) ||
            !text("clock", next.clock, 5) || !music_detail::ClockTime(next.clock)) {
            puts("MUSIC_ERROR invalid_view");
            return true;
        }
        next.position_ms = static_cast<int32_t>(position);
        next.duration_ms = static_cast<uint32_t>(duration);
        {
            std::lock_guard<std::mutex> lock(gate);
            if (!session.AcceptView(static_cast<uint32_t>(id))) {
                puts("MUSIC_ERROR stale_view");
                return true;
            }
            if (next.track != view.track) {
                ++track_revision;
                ClearCover();
            }
            view = std::move(next);
        }
        ShowMetadata();
        puts("MUSIC_VIEW_OK");
        fflush(stdout);
        return true;
    }
    if (line.starts_with("MUSIC_COVER_")) {
        const auto space = line.find(' ');
        if (space == std::string::npos) {
            puts("MUSIC_COVER_ERROR syntax");
            return true;
        }
        const auto command = line.substr(0, space);
        std::string_view args(line.data() + space + 1, line.size() - space - 1);
        const auto split = args.find(' ');
        uint32_t id = 0;
        if (!music_detail::Uint(args.substr(0, split), id)) {
            puts("MUSIC_COVER_ERROR session");
            return true;
        }
        bool publish = false;
        {
            std::lock_guard<std::mutex> lock(gate);
            if (id != session.id || (!session.pending && !session.active)) {
                puts("MUSIC_COVER_ERROR stale");
                return true;
            }
            if (command == "MUSIC_COVER_BEGIN") {
                uint32_t total;
                if (split == args.npos || !music_detail::Uint(args.substr(split + 1), total) ||
                    total != music_detail::Cover::size) {
                    puts("MUSIC_COVER_ERROR size");
                    return true;
                }
                ClearCover();
                cover_data.reset(static_cast<uint8_t*>(
                    heap_caps_malloc(total, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
                if (!cover_data) {
                    puts("MUSIC_COVER_ERROR memory");
                    return true;
                }
                cover.Begin(id, total);
                puts("MUSIC_COVER_BEGIN_OK");
            } else if (command == "MUSIC_COVER_CHUNK") {
                if (split == args.npos) {
                    puts("MUSIC_COVER_ERROR syntax");
                    return true;
                }
                args.remove_prefix(split + 1);
                const auto pos = args.find(' ');
                uint32_t offset;
                if (pos == args.npos || !music_detail::Uint(args.substr(0, pos), offset)) {
                    puts("MUSIC_COVER_ERROR offset");
                    return true;
                }
                args.remove_prefix(pos + 1);
                if (args.empty() || args.size() > 1024 || args.size() % 4) {
                    puts("MUSIC_COVER_ERROR base64");
                    return true;
                }
                for (size_t i = 0; i < args.size(); ++i) {
                    char c = args[i];
                    if (c == '=' && i >= args.size() - 2 &&
                        (i == args.size() - 1 || args[i + 1] == '='))
                        continue;
                    if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                          (c >= '0' && c <= '9') || c == '+' || c == '/')) {
                        puts("MUSIC_COVER_ERROR base64");
                        return true;
                    }
                }
                std::array<uint8_t, 768> decoded;
                size_t count = 0;
                if (mbedtls_base64_decode(decoded.data(), decoded.size(), &count,
                                          reinterpret_cast<const unsigned char*>(args.data()),
                                          args.size()) ||
                    !cover_data || !cover.Chunk(id, offset, count)) {
                    puts("MUSIC_COVER_ERROR chunk");
                    return true;
                }
                memcpy(cover_data.get() + offset, decoded.data(), count);
            } else if (command == "MUSIC_COVER_END") {
                if (split != args.npos || !cover_data || !cover.End(id)) {
                    puts("MUSIC_COVER_ERROR incomplete");
                    return true;
                }
                cover_ready = std::make_unique<LvglAllocatedImage>(cover_data.release(),
                                                                   music_detail::Cover::size, 96,
                                                                   96, 192, LV_COLOR_FORMAT_RGB565);
                publish = session.active;
                puts("MUSIC_COVER_OK");
            } else {
                puts("MUSIC_COVER_ERROR command");
                return true;
            }
        }
        if (publish)
            PublishCover();
        fflush(stdout);
        return true;
    }
    if (line.starts_with("MUSIC_START ")) {
        uint32_t id;
        if (!music_detail::Uint(std::string_view(line).substr(12), id)) {
            puts("MUSIC_ERROR invalid_session");
            return true;
        }
        std::lock_guard<std::mutex> lock(gate);
        if (!PlaybackAllowed()) {
            printf("MUSIC_EVENT vip_required %lu\n", static_cast<unsigned long>(id));
            fflush(stdout);
            return true;
        }
#if CONFIG_BOARD_TYPE_PRECHIN_S3_TFT_SENSORS
        if (SensorWakePending()) {
            printf("MUSIC_EVENT wake_pause %lu\n", static_cast<unsigned long>(id));
            fflush(stdout);
            return true;
        }
#endif
        if (!session.Start(id)) {
            puts("MUSIC_ERROR stale_session");
            return true;
        }
        active = false;
        packets.clear();
        ClearCover();
        ++track_revision;
        view = music_detail::View{};
        frames = dropped = last_peak = 0;
        const auto initial_state = Application::GetInstance().GetDeviceState();
        reply_gate.Begin(initial_state == kDeviceStateIdle, initial_state == kDeviceStateSpeaking);
        requested = Now();
        closing_at = 0;
        printf("MUSIC_PENDING %lu\n", static_cast<unsigned long>(id));
    } else if (line.starts_with("MUSIC_STOP ")) {
        uint32_t id;
        if (!music_detail::Uint(std::string_view(line).substr(11), id)) {
            puts("MUSIC_ERROR invalid_session");
            return true;
        }
        std::lock_guard<std::mutex> lock(gate);
        if (id == session.id)
            StopLocked("stopped");
        else
            puts("MUSIC_ERROR stale_session");
    } else if (line.starts_with("MUSIC_PCM ")) {
        if (!PlaybackAllowed())
            return true;
        std::string_view rest(line);
        rest.remove_prefix(10);
        const auto first = rest.find(' ');
        if (first == rest.npos)
            return true;
        uint32_t id, seq;
        if (!music_detail::Uint(rest.substr(0, first), id))
            return true;
        rest.remove_prefix(first + 1);
        const auto second = rest.find(' ');
        if (second == rest.npos || !music_detail::Uint(rest.substr(0, second), seq))
            return true;
        rest.remove_prefix(second + 1);
        if (!music_detail::PcmBase64(rest))
            return true;
        std::array<int16_t, 480> pcm;
        size_t size = 0;
        if (mbedtls_base64_decode(reinterpret_cast<unsigned char*>(pcm.data()), 960, &size,
                                  reinterpret_cast<const unsigned char*>(rest.data()),
                                  rest.size()) != 0 ||
            size != 960)
            return true;
        std::lock_guard<std::mutex> lock(gate);
        if (!session.Accept(id, seq)) {
            ++dropped;
            return true;
        }
        last_packet = Now();
        if (packets.size() >= 10) {
            ++dropped;
            packets.pop_front();
        }
        packets.push_back(pcm);
    } else if (line == "MUSIC_STATUS") {
        std::lock_guard<std::mutex> lock(gate);
        printf(
            "MUSIC_STATUS "
            "{\"active\":%s,\"pending\":%s,\"session\":%lu,\"frames\":%lu,\"dropped\":%lu,\"last_"
            "peak\":%lu,\"state\":%d,\"playback_allowed\":%s}\n",
            session.active ? "true" : "false", session.pending ? "true" : "false",
            (unsigned long)session.id, (unsigned long)frames, (unsigned long)dropped,
            (unsigned long)last_peak, (int)Application::GetInstance().GetDeviceState(),
            PlaybackAllowed() ? "true" : "false");
    } else if (line.starts_with("MUSIC_META ")) {
        CJsonUniquePtr json(cJSON_ParseWithOpts(line.c_str() + 11, nullptr, true));
        auto t = cJSON_GetObjectItemCaseSensitive(json.get(), "title");
        auto a = cJSON_GetObjectItemCaseSensitive(json.get(), "artist");
        if (!cJSON_IsObject(json.get()) || !cJSON_IsString(t) || !cJSON_IsString(a) ||
            !ValidMusicText(t->valuestring) || !ValidMusicText(a->valuestring)) {
            puts("MUSIC_ERROR invalid_metadata");
            return true;
        }
        {
            std::lock_guard<std::mutex> lock(gate);
            // Compatibility with earlier bridge versions; the new MUSIC_VIEW path is
            // session-bound and carries separate title/artist/timeline fields.
            std::string legacy_track = std::string(t->valuestring) + "|" + a->valuestring;
            if (view.track != legacy_track) {
                ++track_revision;
                ClearCover();
                view = music_detail::View{};
            }
            view.track = std::move(legacy_track);
            view.title = t->valuestring;
            view.artist = a->valuestring;
        }
        ShowMetadata();
        puts("MUSIC_META_OK");
    } else
        return false;
    if (line.starts_with("MUSIC_START "))
        ShowMetadata();
    fflush(stdout);
    return true;
}
