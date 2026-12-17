#pragma once
#include <cstdint>
#include <string>
#include <string_view>
namespace music_detail {
struct View {
    std::string track, title, artist, lyric, clock;
    int32_t position_ms = -1;
    uint32_t duration_ms = 0;
};
inline bool ClockTime(std::string_view text) {
    if (text.size() != 5 || text[2] != ':')
        return false;
    for (size_t i : {0u, 1u, 3u, 4u})
        if (text[i] < '0' || text[i] > '9')
            return false;
    return (text[0] - '0') * 10 + text[1] - '0' < 24 && (text[3] - '0') * 10 + text[4] - '0' < 60;
}
inline bool Timeline(int64_t position, int64_t duration) {
    return position >= -1 && position <= 86400000 && duration >= 0 && duration <= 86400000 &&
           (duration == 0 || position <= duration);
}
inline bool Uint(std::string_view s, uint32_t& out) {
    if (s.empty() || s.size() > 10)
        return false;
    uint64_t v = 0;
    for (char c : s) {
        if (c < '0' || c > '9')
            return false;
        v = v * 10 + (c - '0');
        if (v > UINT32_MAX)
            return false;
    }
    out = static_cast<uint32_t>(v);
    return true;
}
inline bool PcmBase64(std::string_view s) {
    if (s.size() != 1280)
        return false;
    for (char c : s)
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              c == '+' || c == '/'))
            return false;
    return true;
}
struct ReplyGate {
    bool started_idle = false, saw_speaking = false;
    uint64_t quiet_until = 0;
    bool awaiting_reply = false;
    void Begin(bool idle, bool speaking) {
        started_idle = idle;
        saw_speaking = speaking;
        quiet_until = 0;
        awaiting_reply = false;
    }
    void Observe(bool speaking) {
        if (speaking) {
            saw_speaking = true;
            quiet_until = 0;
            awaiting_reply = false;
        }
    }
    // A follow-up utterance owns the channel through its reply, including
    // the silent gap between speech recognition and the next TTS packet.
    void WatchListening(uint64_t now, bool listening, bool voice, bool playback_idle) {
        if (listening && voice && saw_speaking)
            awaiting_reply = true;
        if (!listening || !playback_idle || awaiting_reply || !saw_speaking)
            quiet_until = 0;
        else if (!quiet_until)
            quiet_until = now + 1500;
    }
    bool CanFinishListening(uint64_t now) const {
        return !started_idle && quiet_until && now >= quiet_until;
    }
    bool Ready(bool idle, bool listening, bool playback_idle) const {
        return playback_idle && (started_idle ? idle : (idle || listening) && saw_speaking);
    }
};
struct Cover {
    static constexpr uint32_t size = 18432;
    uint32_t session = 0, offset = 0;
    bool receiving = false;
    bool Begin(uint32_t id, uint32_t total) {
        if (!id || total != size)
            return false;
        session = id;
        offset = 0;
        receiving = true;
        return true;
    }
    bool Chunk(uint32_t id, uint32_t at, uint32_t count) {
        if (!receiving || id != session || at != offset || !count || count > 768 ||
            count > size - offset)
            return false;
        offset += count;
        return true;
    }
    bool End(uint32_t id) {
        if (!receiving || session != id || offset != size)
            return false;
        receiving = false;
        return true;
    }
    void Cancel() {
        receiving = false;
        offset = 0;
        session = 0;
    }
};
struct Session {
    uint32_t id = 0, next = 0;
    bool pending = false, active = false;
    bool Start(uint32_t value) {
        if (value == 0 || value <= id)
            return false;
        id = value;
        next = 0;
        pending = true;
        active = false;
        return true;
    }
    bool Accept(uint32_t value, uint32_t sequence) {
        if (!active || value != id || sequence < next || sequence == UINT32_MAX)
            return false;
        next = sequence + 1;
        return true;
    }
    bool AcceptView(uint32_t value) const {
        return value != 0 && value == id && (active || pending);
    }
    void Stop() {
        active = false;
        pending = false;
    }
};
}  // namespace music_detail
