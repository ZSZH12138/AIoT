#pragma once

#include <cstdint>
#include <string_view>

// Board-owned service. Starts once, without connecting on the board constructor's task.
void StartScreenMcpEndpoint();

namespace screen_mcp_detail {

inline constexpr bool ValidEndpoint(std::string_view endpoint) {
    constexpr std::string_view prefix = "wss://api.xiaozhi.me/mcp/?token=";
    if (!endpoint.starts_with(prefix) || endpoint.size() > 2048) {
        return false;
    }
    auto token = endpoint.substr(prefix.size());
    if (token.size() < 20) {
        return false;
    }
    int dots = 0;
    bool segment_empty = true;
    for (char c : token) {
        if (c == '.') {
            if (segment_empty || ++dots > 2) {
                return false;
            }
            segment_empty = true;
        } else if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                   c == '-' || c == '_') {
            segment_empty = false;
        } else {
            return false;
        }
    }
    return dots == 2 && !segment_empty;
}

inline constexpr bool IsScreenTool(std::string_view name) {
    return name == "self.screen.set_emotion" || name == "self.screen.show_text" ||
           name == "self.screen.get_state";
}

// USB can adjust the owner's speaker and read back its volume. The remote
// endpoint continues to expose only the three screen operations.
inline constexpr bool IsAllowedTool(std::string_view name, bool local) {
    return IsScreenTool(name) ||
           (local && (name == "self.audio_speaker.set_volume" || name == "self.get_device_status" ||
                      name == "self.environment.get_current" || name == "self.motor.run" ||
                      name == "self.motor.stop" || name == "self.motor.get_state"));
}

// A response belongs to one connection, never to a replacement after reconnect.
inline constexpr bool RouteIsCurrent(bool local, uint32_t request_generation, uint32_t generation,
                                     bool socket_connected) {
    return local || (request_generation == generation && socket_connected);
}

}  // namespace screen_mcp_detail
