#include "websocket_protocol.h"
#include "board.h"
#include "system_info.h"
#include "application.h"
#include "settings.h"

#include <cstring>
#include <cJSON.h>
#include <esp_log.h>
#include <arpa/inet.h>
#include "assets/lang_config.h"

#define TAG "WS"

namespace {
// 入站二进制帧（音频）载荷上限：正常一帧 Opus 只有几百字节，留足余量，
// 防止异常/恶意帧导致大块内存分配或越界读取。
constexpr size_t kMaxIncomingBinaryPayloadSize = 256 * 1024;
// 入站文本帧（JSON）上限，避免超大 JSON 把堆打满。
constexpr size_t kMaxIncomingJsonLength = 256 * 1024;
}  // namespace

WebsocketProtocol::WebsocketProtocol() {
    event_group_handle_ = xEventGroupCreate();
}

WebsocketProtocol::~WebsocketProtocol() {
    vEventGroupDelete(event_group_handle_);
}

bool WebsocketProtocol::Start() {
    // Only connect to server when audio channel is needed
    return true;
}

bool WebsocketProtocol::SendAudio(std::unique_ptr<AudioStreamPacket> packet) {
    if (websocket_ == nullptr || !websocket_->IsConnected()) {
        return false;
    }

    if (version_ == 2) {
        std::string serialized;
        serialized.resize(sizeof(BinaryProtocol2) + packet->payload.size());
        auto bp2 = (BinaryProtocol2*)serialized.data();
        bp2->version = htons(version_);
        bp2->type = 0;
        bp2->reserved = 0;
        bp2->timestamp = htonl(packet->timestamp);
        bp2->payload_size = htonl(packet->payload.size());
        memcpy(bp2->payload, packet->payload.data(), packet->payload.size());

        return websocket_->Send(serialized.data(), serialized.size(), true);
    } else if (version_ == 3) {
        std::string serialized;
        serialized.resize(sizeof(BinaryProtocol3) + packet->payload.size());
        auto bp3 = (BinaryProtocol3*)serialized.data();
        bp3->type = 0;
        bp3->reserved = 0;
        bp3->payload_size = htons(packet->payload.size());
        memcpy(bp3->payload, packet->payload.data(), packet->payload.size());

        return websocket_->Send(serialized.data(), serialized.size(), true);
    } else {
        return websocket_->Send(packet->payload.data(), packet->payload.size(), true);
    }
}

bool WebsocketProtocol::SendText(const std::string& text) {
    if (websocket_ == nullptr || !websocket_->IsConnected()) {
        return false;
    }

    if (!websocket_->Send(text)) {
        ESP_LOGE(TAG, "Failed to send text: %s", text.c_str());
        SetError(Lang::Strings::SERVER_ERROR);
        return false;
    }

    return true;
}

bool WebsocketProtocol::IsAudioChannelOpened() const {
    return websocket_ != nullptr && websocket_->IsConnected() && !error_occurred_ && !IsTimeout();
}

void WebsocketProtocol::CloseAudioChannel() {
    websocket_.reset();
}

bool WebsocketProtocol::OpenAudioChannel() {
    if (websocket_ != nullptr) {
        CloseAudioChannel();
    }
    Settings settings("websocket", false);
    std::string url = settings.GetString("url");
    std::string token = settings.GetString("token");
    int version = settings.GetInt("version");
    if (version != 0) {
        version_ = version;
    }

    error_occurred_ = false;

    auto network = Board::GetInstance().GetNetwork();
    if (network == nullptr) {
        ESP_LOGE(TAG, "Network is not ready, cannot create websocket");
        return false;
    }
    websocket_ = network->CreateWebSocket(1);
    if (websocket_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create websocket");
        return false;
    }

    if (!token.empty()) {
        // If token not has a space, add "Bearer " prefix
        if (token.find(" ") == std::string::npos) {
            token = "Bearer " + token;
        }
        websocket_->SetHeader("Authorization", token.c_str());
    }
    websocket_->SetHeader("Protocol-Version", std::to_string(version_).c_str());
    websocket_->SetHeader("Device-Id", SystemInfo::GetMacAddress().c_str());
    websocket_->SetHeader("Client-Id", Board::GetInstance().GetUuid().c_str());

    websocket_->OnData([this](const char* data, size_t len, bool binary) {
        if (binary) {
            if (len == 0) {
                ESP_LOGW(TAG, "Drop empty binary frame");
                return;
            }
            if (version_ == 2) {
                if (len < sizeof(BinaryProtocol2)) {
                    ESP_LOGE(TAG, "Drop binary v2 frame: too short (%u < %u)",
                             static_cast<unsigned>(len),
                             static_cast<unsigned>(sizeof(BinaryProtocol2)));
                    return;
                }
                // memcpy 到本地结构体：回调 buffer 不保证对齐，且避免改动原始数据。
                BinaryProtocol2 header;
                memcpy(&header, data, sizeof(header));
                const size_t header_size = sizeof(BinaryProtocol2);
                const uint32_t payload_size = ntohl(header.payload_size);
                if (payload_size > len - header_size) {
                    ESP_LOGE(TAG,
                             "Drop binary v2 frame: payload_size %u exceeds frame remainder %u",
                             static_cast<unsigned>(payload_size),
                             static_cast<unsigned>(len - header_size));
                    return;
                }
                if (payload_size > kMaxIncomingBinaryPayloadSize) {
                    ESP_LOGE(TAG, "Drop binary v2 frame: payload_size %u exceeds limit %u",
                             static_cast<unsigned>(payload_size),
                             static_cast<unsigned>(kMaxIncomingBinaryPayloadSize));
                    return;
                }
                if (on_incoming_audio_ != nullptr) {
                    const uint8_t* payload =
                        reinterpret_cast<const uint8_t*>(data) + header_size;
                    on_incoming_audio_(std::make_unique<AudioStreamPacket>(AudioStreamPacket{
                        .sample_rate = server_sample_rate_,
                        .frame_duration = server_frame_duration_,
                        .timestamp = ntohl(header.timestamp),
                        .payload = std::vector<uint8_t>(payload, payload + payload_size)
                    }));
                }
            } else if (version_ == 3) {
                if (len < sizeof(BinaryProtocol3)) {
                    ESP_LOGE(TAG, "Drop binary v3 frame: too short (%u < %u)",
                             static_cast<unsigned>(len),
                             static_cast<unsigned>(sizeof(BinaryProtocol3)));
                    return;
                }
                BinaryProtocol3 header;
                memcpy(&header, data, sizeof(header));
                const size_t header_size = sizeof(BinaryProtocol3);
                const uint16_t payload_size = ntohs(header.payload_size);
                if (payload_size > len - header_size) {
                    ESP_LOGE(TAG,
                             "Drop binary v3 frame: payload_size %u exceeds frame remainder %u",
                             static_cast<unsigned>(payload_size),
                             static_cast<unsigned>(len - header_size));
                    return;
                }
                if (payload_size > kMaxIncomingBinaryPayloadSize) {
                    ESP_LOGE(TAG, "Drop binary v3 frame: payload_size %u exceeds limit %u",
                             static_cast<unsigned>(payload_size),
                             static_cast<unsigned>(kMaxIncomingBinaryPayloadSize));
                    return;
                }
                if (on_incoming_audio_ != nullptr) {
                    const uint8_t* payload =
                        reinterpret_cast<const uint8_t*>(data) + header_size;
                    on_incoming_audio_(std::make_unique<AudioStreamPacket>(AudioStreamPacket{
                        .sample_rate = server_sample_rate_,
                        .frame_duration = server_frame_duration_,
                        .timestamp = 0,
                        .payload = std::vector<uint8_t>(payload, payload + payload_size)
                    }));
                }
            } else {
                if (len > kMaxIncomingBinaryPayloadSize) {
                    ESP_LOGE(TAG, "Drop raw binary frame: length %u exceeds limit %u",
                             static_cast<unsigned>(len),
                             static_cast<unsigned>(kMaxIncomingBinaryPayloadSize));
                    return;
                }
                if (on_incoming_audio_ != nullptr) {
                    const uint8_t* payload = reinterpret_cast<const uint8_t*>(data);
                    on_incoming_audio_(std::make_unique<AudioStreamPacket>(AudioStreamPacket{
                        .sample_rate = server_sample_rate_,
                        .frame_duration = server_frame_duration_,
                        .timestamp = 0,
                        .payload = std::vector<uint8_t>(payload, payload + len)
                    }));
                }
            }
        } else {
            // WebSocket 帧不保证以 NUL 结尾，必须用带长度的解析接口。
            if (len == 0 || len > kMaxIncomingJsonLength) {
                ESP_LOGE(TAG, "Drop text frame: invalid length %u",
                         static_cast<unsigned>(len));
                return;
            }
            auto root = cJSON_ParseWithLength(data, len);
            if (root == nullptr) {
                ESP_LOGE(TAG, "Failed to parse JSON message, length: %u",
                         static_cast<unsigned>(len));
                return;
            }
            auto type = cJSON_GetObjectItem(root, "type");
            if (cJSON_IsString(type)) {
                if (strcmp(type->valuestring, "hello") == 0) {
                    ParseServerHello(root);
                } else if (on_incoming_json_ != nullptr) {
                    on_incoming_json_(root);
                }
            } else {
                ESP_LOGE(TAG, "Missing message type, length: %u",
                         static_cast<unsigned>(len));
            }
            cJSON_Delete(root);
        }
        last_incoming_time_ = std::chrono::steady_clock::now();
    });

    websocket_->OnDisconnected([this]() {
        ESP_LOGI(TAG, "Websocket disconnected");
        if (on_audio_channel_closed_ != nullptr) {
            on_audio_channel_closed_();
        }
    });

    ESP_LOGI(TAG, "Connecting to websocket server: %s with version: %d", url.c_str(), version_);
    if (!websocket_->Connect(url.c_str())) {
        ESP_LOGE(TAG, "Failed to connect to websocket server, code=%d", websocket_->GetLastError());
        SetError(Lang::Strings::SERVER_NOT_CONNECTED);
        return false;
    }

    // Send hello message to describe the client
    auto message = GetHelloMessage();
    if (!SendText(message)) {
        return false;
    }

    // Wait for server hello
    EventBits_t bits = xEventGroupWaitBits(event_group_handle_, WEBSOCKET_PROTOCOL_SERVER_HELLO_EVENT, pdTRUE, pdFALSE, pdMS_TO_TICKS(10000));
    if (!(bits & WEBSOCKET_PROTOCOL_SERVER_HELLO_EVENT)) {
        ESP_LOGE(TAG, "Failed to receive server hello");
        SetError(Lang::Strings::SERVER_TIMEOUT);
        return false;
    }

    if (on_audio_channel_opened_ != nullptr) {
        on_audio_channel_opened_();
    }

    return true;
}

std::string WebsocketProtocol::GetHelloMessage() {
    // keys: message type, version, audio_params (format, sample_rate, channels)
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "hello");
    cJSON_AddNumberToObject(root, "version", version_);
    cJSON* features = cJSON_CreateObject();
    cJSON_AddBoolToObject(features, "mcp", true);
    cJSON_AddItemToObject(root, "features", features);
    cJSON_AddStringToObject(root, "transport", "websocket");
    cJSON* audio_params = cJSON_CreateObject();
    cJSON_AddStringToObject(audio_params, "format", "opus");
    cJSON_AddNumberToObject(audio_params, "sample_rate", 16000);
    cJSON_AddNumberToObject(audio_params, "channels", 1);
    cJSON_AddNumberToObject(audio_params, "frame_duration", OPUS_FRAME_DURATION_MS);
    cJSON_AddItemToObject(root, "audio_params", audio_params);
    auto json_str = cJSON_PrintUnformatted(root);
    std::string message(json_str);
    cJSON_free(json_str);
    cJSON_Delete(root);
    return message;
}

void WebsocketProtocol::ParseServerHello(const cJSON* root) {
    auto transport = cJSON_GetObjectItem(root, "transport");
    if (!cJSON_IsString(transport) || strcmp(transport->valuestring, "websocket") != 0) {
        ESP_LOGE(TAG, "Unsupported transport: %s",
                 cJSON_IsString(transport) ? transport->valuestring : "(missing)");
        return;
    }

    auto session_id = cJSON_GetObjectItem(root, "session_id");
    if (cJSON_IsString(session_id)) {
        session_id_ = session_id->valuestring;
        ESP_LOGI(TAG, "Session ID: %s", session_id_.c_str());
    }

    auto audio_params = cJSON_GetObjectItem(root, "audio_params");
    if (cJSON_IsObject(audio_params)) {
        auto sample_rate = cJSON_GetObjectItem(audio_params, "sample_rate");
        if (cJSON_IsNumber(sample_rate)) {
            server_sample_rate_ = sample_rate->valueint;
        }
        auto frame_duration = cJSON_GetObjectItem(audio_params, "frame_duration");
        if (cJSON_IsNumber(frame_duration)) {
            server_frame_duration_ = frame_duration->valueint;
        }
    }

    xEventGroupSetBits(event_group_handle_, WEBSOCKET_PROTOCOL_SERVER_HELLO_EVENT);
}
