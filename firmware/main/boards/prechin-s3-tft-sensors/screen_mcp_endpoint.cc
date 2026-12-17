#include "screen_mcp_endpoint.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include <driver/uart.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <wifi_manager.h>

#include "application.h"
#include "board.h"
#include "cjson_utils.h"
#include "conversation_light.h"
#include "mcp_server.h"
#include "motor_service.h"
#include "music_stream.h"
#include "prechin_display.h"
#include "quiet_audio.h"
#include "sensor_service.h"
#include "settings.h"
#include "vibration_reaction.h"

namespace {

constexpr char kTag[] = "ScreenMcp";
constexpr size_t kMaxRequest = 4096;
constexpr size_t kMaxReply = 8192;
constexpr size_t kQueueLimit = 8;
constexpr unsigned kMaxPendingTools = 4;

uint64_t NowMs() { return esp_timer_get_time() / 1000; }

struct Route {
    bool local = false;
    uint32_t generation = 0;
    std::weak_ptr<WebSocket> socket;
};

enum class MessageKind { Request, Reply, Pong };

struct Message {
    MessageKind kind;
    Route route;
    std::string text;
};

class ScreenMcpEndpoint {
public:
    void Start() {
        // The underlying WebSocket DEBUG log includes the full request path.
        esp_log_level_set("WebSocket", ESP_LOG_INFO);
        {
            Settings settings("screen_mcp");
            endpoint_ = settings.GetString("endpoint");
            if (!screen_mcp_detail::ValidEndpoint(endpoint_)) {
                endpoint_.clear();
            }
            configured_ = !endpoint_.empty();
        }
        if (xTaskCreate(WorkerEntry, "screen_mcp", 6144, this, 1, nullptr) != pdPASS) {
            ESP_LOGE(kTag, "Unable to start endpoint worker");
            return;
        }
        // The console already configures UART0 pins/baud. Install RX only; leave the
        // console's ROM/VFS output and all hardware configuration unchanged.
        if (!uart_is_driver_installed(UART_NUM_0) &&
            uart_driver_install(UART_NUM_0, 8192, 0, 0, nullptr, 0) != ESP_OK) {
            ESP_LOGE(kTag, "Unable to enable local configuration input");
            return;
        }
        if (xTaskCreate(UartEntry, "screen_config", 4096, this, 1, nullptr) != pdPASS) {
            ESP_LOGE(kTag, "Unable to start local configuration task");
        }
    }

private:
    std::atomic<uint32_t> host_lease_until_{0};
    std::mutex config_mutex_;
    std::string endpoint_;
    std::atomic<uint32_t> config_revision_{0};
    std::atomic<uint32_t> generation_{0};
    std::atomic<bool> configured_{false};
    std::atomic<bool> connected_{false};
    std::atomic<bool> initialized_{false};
    std::atomic<bool> tools_listed_{false};
    std::atomic<bool> reconnect_{false};
    std::atomic<uint32_t> last_activity_ms_{0};
    std::atomic<unsigned> pending_tools_{0};
    std::mutex queue_mutex_;
    std::deque<Message> queue_;

    static void WorkerEntry(void* arg) { static_cast<ScreenMcpEndpoint*>(arg)->Worker(); }
    static void UartEntry(void* arg) { static_cast<ScreenMcpEndpoint*>(arg)->Uart(); }

    bool Enqueue(MessageKind kind, const Route& route, std::string text) {
        const size_t limit = kind == MessageKind::Request ? kMaxRequest : kMaxReply;
        if (text.size() > limit) {
            return false;
        }
        std::lock_guard<std::mutex> lock(queue_mutex_);
        if (queue_.size() >= kQueueLimit) {
            return false;
        }
        queue_.push_back({kind, route, std::move(text)});
        return true;
    }

    bool Current(const Route& route) const {
        auto socket = route.socket.lock();
        return screen_mcp_detail::RouteIsCurrent(route.local, route.generation, generation_.load(),
                                                 socket && socket->IsConnected());
    }

    void Send(const Route& route, const std::string& text) {
        if (text.size() > kMaxReply || !Current(route)) {
            return;
        }
        if (route.local) {
            printf("SCREEN_RPC_REPLY %s\n", text.c_str());
            fflush(stdout);
        } else if (auto socket = route.socket.lock(); socket && !socket->Send(text)) {
            reconnect_ = true;
        }
    }

    void Reply(const Route& route, const cJSON* id, const char* result, int code = 0,
               const char* error = nullptr) {
        CJsonUniquePtr reply(cJSON_CreateObject());
        if (!reply) {
            return;
        }
        cJSON_AddStringToObject(reply.get(), "jsonrpc", "2.0");
        cJSON_AddItemToObject(reply.get(), "id",
                              id ? cJSON_Duplicate(id, false) : cJSON_CreateNull());
        if (error) {
            auto details = cJSON_AddObjectToObject(reply.get(), "error");
            cJSON_AddNumberToObject(details, "code", code);
            cJSON_AddStringToObject(details, "message", error);
        } else {
            cJSON_AddItemToObject(reply.get(), "result", cJSON_Parse(result));
        }
        CJsonStringUniquePtr serialized(cJSON_PrintUnformatted(reply.get()));
        if (serialized) {
            Send(route, serialized.get());
        }
    }

    void Dispatch(const Message& message) {
        if (!Current(message.route)) {
            return;
        }
        CJsonUniquePtr json(cJSON_ParseWithOpts(message.text.c_str(), nullptr, true));
        if (!json) {
            Reply(message.route, nullptr, nullptr, -32700, "Parse error");
            return;
        }
        auto id = cJSON_GetObjectItemCaseSensitive(json.get(), "id");
        auto version = cJSON_GetObjectItemCaseSensitive(json.get(), "jsonrpc");
        auto method = cJSON_GetObjectItemCaseSensitive(json.get(), "method");
        if (!cJSON_IsObject(json.get()) || !cJSON_IsString(version) ||
            std::string_view(version->valuestring) != "2.0" || !cJSON_IsString(method)) {
            Reply(message.route, nullptr, nullptr, -32600, "Invalid Request");
            return;
        }
        // Notifications have no response and must never execute a tool.
        if (!id) {
            return;
        }
        const bool valid_id =
            (cJSON_IsString(id) && std::string_view(id->valuestring).size() <= 64) ||
            (cJSON_IsNumber(id) && std::isfinite(id->valuedouble) &&
             std::trunc(id->valuedouble) == id->valuedouble &&
             std::abs(id->valuedouble) <= 9007199254740991.0);
        if (!valid_id) {
            Reply(message.route, nullptr, nullptr, -32600, "Invalid request ID");
            return;
        }
        auto params = cJSON_GetObjectItemCaseSensitive(json.get(), "params");
        if (params && !cJSON_IsObject(params)) {
            Reply(message.route, id, nullptr, -32602, "Invalid params");
            return;
        }
        const std::string_view name(method->valuestring);
        if (name == "initialize") {
            // This endpoint exposes only the display. It never applies camera or
            // other global client capabilities to the device's voice session.
            Reply(
                message.route, id,
                R"({"protocolVersion":"2024-11-05","capabilities":{"tools":{}},"serverInfo":{"name":"prechin-screen","version":"1.0.0"}})");
            if (!message.route.local) {
                initialized_ = true;
                ESP_LOGI(kTag, "MCP initialized");
            }
        } else if (name == "ping") {
            Reply(message.route, id, "{}");
        } else if (name == "tools/list") {
            auto cursor = cJSON_GetObjectItemCaseSensitive(params, "cursor");
            if (cursor && (!cJSON_IsString(cursor) || cursor->valuestring[0] != '\0')) {
                Reply(message.route, id, nullptr, -32602, "Invalid cursor");
                return;
            }
            std::string result = "{\"tools\":";
            result += ScreenToolsJson();
            result += "}";
            Reply(message.route, id, result.c_str());
            if (!message.route.local) {
                tools_listed_ = true;
                ESP_LOGI(kTag, "Screen tools listed");
            }
        } else if (name == "tools/call") {
            auto tool = cJSON_GetObjectItemCaseSensitive(params, "name");
            if (!cJSON_IsString(tool) ||
                !screen_mcp_detail::IsAllowedTool(tool->valuestring, message.route.local)) {
                Reply(message.route, id, nullptr, -32602, "Only screen tools are available");
                return;
            }
            if (pending_tools_.load() >= kMaxPendingTools) {
                Reply(message.route, id, nullptr, -32000, "Screen is busy; retry later");
                return;
            }
            ++pending_tools_;
            auto lease = std::shared_ptr<unsigned>(&pending_storage_,
                                                   [this](unsigned*) { --pending_tools_; });
            // McpServer validates the actual properties and schedules the tool on
            // the application task. Its reply callback only queues data here.
            McpServer::GetInstance().ParseMessage(
                message.text, [this, route = message.route, lease](const std::string& payload) {
                    if ((route.local || route.generation == generation_.load()) &&
                        !Enqueue(MessageKind::Reply, route, payload)) {
                        if (!route.local) {
                            reconnect_ = true;
                        }
                    }
                });
        } else {
            Reply(message.route, id, nullptr, -32601, "Method not available");
        }
    }

    unsigned pending_storage_ = 0;  // Address-only token for request lifetime accounting.

    void Drain() {
        // Bounded work per iteration leaves time for connection lifecycle checks.
        for (size_t i = 0; i < kQueueLimit; ++i) {
            Message message;
            {
                std::lock_guard<std::mutex> lock(queue_mutex_);
                if (queue_.empty()) {
                    break;
                }
                message = std::move(queue_.front());
                queue_.pop_front();
            }
            if (message.kind == MessageKind::Request) {
                Dispatch(message);
            } else if (message.kind == MessageKind::Reply) {
                Send(message.route, message.text);
            } else if (Current(message.route)) {
                if (auto socket = message.route.socket.lock()) {
                    socket->SendPong(message.text.data(), message.text.size());
                }
            }
        }
    }

    void Worker() {
        std::shared_ptr<WebSocket> socket;
        uint32_t revision = config_revision_;
        uint64_t retry_at = 0;
        uint64_t ping_at = 0;
        unsigned retry_seconds = 2;
        for (;;) {
            auto& wifi = WifiManager::GetInstance();
            if (!wifi.IsInitialized()) {
                // Tools are registered before Wi-Fi initialization; local RPC waits.
                vTaskDelay(pdMS_TO_TICKS(100));
                continue;
            }
            auto lease = host_lease_until_.load();
            if (lease && static_cast<int32_t>(static_cast<uint32_t>(NowMs()) - lease) >= 0 &&
                host_lease_until_.compare_exchange_strong(lease, 0)) {
                StopMusicStream("host_timeout");
                puts("MUSIC_HOST_EXPIRED");
                fflush(stdout);
                uart_wait_tx_done(UART_NUM_0, pdMS_TO_TICKS(100));
                uart_set_baudrate(UART_NUM_0, 115200);
            }
            const auto host_deadline = host_lease_until_.load();
            const bool host =
                host_deadline != 0 &&
                static_cast<int32_t>(host_deadline - static_cast<uint32_t>(NowMs())) > 0;
            const bool online = wifi.IsInitialized() && wifi.IsConnected();
            const bool changed = revision != config_revision_.load();
            const bool reconnect_requested = reconnect_.exchange(false);
            if (changed || reconnect_requested ||
                (socket && (host || !online || !socket->IsConnected()))) {
                ++generation_;
                socket.reset();  // Joins receive task here, never inside its callback.
                connected_ = false;
                initialized_ = false;
                tools_listed_ = false;
                revision = config_revision_;
                retry_at = NowMs() + (changed ? 0 : retry_seconds * 1000);
                retry_seconds = std::min(retry_seconds * 2, 60U);
            }
            Drain();
            if (!host && !socket && online && configured_ && NowMs() >= retry_at) {
                std::string endpoint;
                {
                    std::lock_guard<std::mutex> lock(config_mutex_);
                    endpoint = endpoint_;
                }
                // Wi-Fi cannot be initialized/connected until the board singleton
                // constructor has returned and Application starts the network.
                socket = Board::GetInstance().GetNetwork()->CreateWebSocket(2);
                if (!socket) {
                    retry_at = NowMs() + retry_seconds * 1000;
                    retry_seconds = std::min(retry_seconds * 2, 60U);
                    vTaskDelay(pdMS_TO_TICKS(100));
                    continue;
                }
                Route route{false, ++generation_, socket};
                socket->OnData([this, route](const char* data, size_t size, bool binary) {
                    if (route.generation != generation_.load()) {
                        return;
                    }
                    last_activity_ms_ = NowMs();
                    if (binary || size > kMaxRequest ||
                        !Enqueue(MessageKind::Request, route, std::string(data, size))) {
                        reconnect_ = true;
                    }
                });
                socket->OnPing([this, route](const char* data, size_t size) {
                    if (route.generation != generation_.load()) {
                        return;
                    }
                    last_activity_ms_ = NowMs();
                    if (size > 125 || !Enqueue(MessageKind::Pong, route, std::string(data, size))) {
                        reconnect_ = true;
                    }
                });
                socket->OnPong([this, route](const char*, size_t) {
                    if (route.generation == generation_.load()) {
                        last_activity_ms_ = NowMs();
                    }
                });
                socket->OnDisconnected([this, route]() {
                    if (route.generation == generation_.load()) {
                        reconnect_ = true;
                    }
                });
                ESP_LOGI(kTag, "Connecting screen MCP endpoint");
                if (auto result = socket->Connect(endpoint.c_str()); result) {
                    connected_ = true;
                    last_activity_ms_ = NowMs();
                    ping_at = NowMs() + 30000;
                    retry_seconds = 2;
                    ESP_LOGI(kTag, "Endpoint connected");
                } else {
                    ESP_LOGW(kTag, "Endpoint connection failed; retry scheduled");
                    reconnect_ = true;
                }
            }
            if (socket && connected_) {
                if (static_cast<uint32_t>(NowMs()) - last_activity_ms_.load() > 90000) {
                    reconnect_ = true;
                } else if (NowMs() >= ping_at) {
                    socket->Ping();
                    ping_at = NowMs() + 30000;
                }
            }
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }

    void HandleLine(const std::string& line) {
        if (line == "MUSIC_HOST 1") {
            host_lease_until_ = NowMs() + 20000;
            puts("MUSIC_HOST_OK 1");
            fflush(stdout);
            return;
        }
        if (line == "MUSIC_HOST 0") {
            host_lease_until_ = 0;
            StopMusicStream("host_stopped");
            puts("MUSIC_HOST_OK 0");
            fflush(stdout);
            return;
        }
        if (line == "MUSIC_BAUD 921600" || line == "MUSIC_BAUD 115200") {
            puts("MUSIC_BAUD_OK");
            fflush(stdout);
            uart_wait_tx_done(UART_NUM_0, pdMS_TO_TICKS(100));
            vTaskDelay(pdMS_TO_TICKS(30));
            uart_set_baudrate(UART_NUM_0, line == "MUSIC_BAUD 921600" ? 921600 : 115200);
            return;
        }
        if (line == "RGB_TEST") {
            conversation_light::StartTest();
            fflush(stdout);
            return;
        }
        if (line == "RGB_MODE") {
            conversation_light::PrintMode();
            fflush(stdout);
            return;
        }
        if (line == "RGB_STATUS") {
            conversation_light::PrintStatus();
            fflush(stdout);
            return;
        }
        if (line == "SENSOR_STATUS") {
            printf("SENSOR_STATUS %s\n", GetSensorStateJson().c_str());
            fflush(stdout);
            return;
        }
        if (line == "MOTOR_STATUS") {
            printf("MOTOR_STATUS %s\n", GetMotorStateJson().c_str());
            return;
        }
        if (line == "SENSOR_WAKE_TEST") {
            Application::GetInstance().Schedule(RequestVibrationReaction);
            return;
        }
        if (line == "SENSOR_DIAGNOSTICS 1" || line == "SENSOR_DIAGNOSTICS 0") {
            SetSensorDiagnostics(line.back() == '1');
            printf("SENSOR_DIAGNOSTICS enabled=%d\n", SensorDiagnostics());
            fflush(stdout);
            return;
        }
        if (HandleMusicLine(line))
            return;
        constexpr std::string_view config_prefix = "SCREEN_MCP_SET ";
        constexpr std::string_view rpc_prefix = "SCREEN_RPC ";
        if (line.starts_with(config_prefix)) {
            auto endpoint = line.substr(config_prefix.size());
            if (!screen_mcp_detail::ValidEndpoint(endpoint)) {
                puts("SCREEN_MCP_INVALID_ENDPOINT");
                return;
            }
            {
                Settings settings("screen_mcp", true);
                settings.SetString("endpoint", endpoint);
            }
            {
                std::lock_guard<std::mutex> lock(config_mutex_);
                endpoint_ = std::move(endpoint);
            }
            configured_ = true;
            ++config_revision_;
            puts("SCREEN_MCP_CONFIGURED");
        } else if (line == "SCREEN_AUDIO_QUIET") {
            SetScreenAudioQuiet(true);
            puts("SCREEN_AUDIO quiet=1");
        } else if (line == "SCREEN_AUDIO_RESUME") {
            SetScreenAudioQuiet(false);
            puts("SCREEN_AUDIO quiet=0");
        } else if (line == "SCREEN_MCP_STATUS") {
            printf("SCREEN_MCP_STATUS configured=%d connected=%d initialized=%d tools_listed=%d\n",
                   configured_.load(), connected_.load(), initialized_.load(),
                   tools_listed_.load());
            printf("SCREEN_AUDIO quiet=%d\n", ScreenAudioQuiet());
        } else if (line.starts_with(rpc_prefix)) {
            if (!Enqueue(MessageKind::Request, Route{true, 0, {}},
                         line.substr(rpc_prefix.size()))) {
                puts("SCREEN_RPC_BUSY");
            }
        }
        fflush(stdout);
    }

    void Uart() {
        std::string line;
        line.reserve(512);
        bool overflow = false;
        uint8_t bytes[128];
        for (;;) {
            const bool testing = conversation_light::UpdateTest();
            int count = uart_read_bytes(UART_NUM_0, bytes, sizeof(bytes),
                                        pdMS_TO_TICKS(testing ? 50 : 200));
            for (int i = 0; i < count; ++i) {
                const char c = static_cast<char>(bytes[i]);
                if (c == '\n') {
                    if (!overflow && !line.empty()) {
                        HandleLine(line);
                    } else if (overflow) {
                        puts("SCREEN_COMMAND_TOO_LONG");
                    }
                    line.clear();
                    overflow = false;
                } else if (c != '\r' && !overflow) {
                    if (line.size() >= kMaxRequest + 32 || c == '\0') {
                        line.clear();
                        overflow = true;
                    } else {
                        line.push_back(c);  // Input is never echoed, including credentials.
                    }
                }
            }
        }
    }
};

}  // namespace

void StartScreenMcpEndpoint() {
    static ScreenMcpEndpoint endpoint;
    static bool started = false;
    if (!started) {
        started = true;
        endpoint.Start();
    }
}
