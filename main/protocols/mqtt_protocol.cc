#include "mqtt_protocol.h"
#include "board.h"
#include "application.h"
#include "settings.h"

#include <esp_log.h>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <arpa/inet.h>
#include "assets/lang_config.h"

#define TAG "MQTT"

namespace {
constexpr size_t kAesKeySize = 16;
constexpr size_t kAesNonceSize = 16;

bool IsValidUdpServerHost(const std::string& host) {
    if (host.empty() || host.size() > 255) {
        return false;
    }
    if (host.front() == '.' || host.back() == '.') {
        return false;
    }
    for (unsigned char c : host) {
        if (!std::isalnum(c) && c != '.' && c != '-' && c != '_' && c != ':' &&
            c != '[' && c != ']') {
            return false;
        }
    }
    return true;
}
}  // namespace

MqttProtocol::MqttProtocol() {
    event_group_handle_ = xEventGroupCreate();

    // Initialize reconnect timer
    esp_timer_create_args_t reconnect_timer_args = {
        .callback = [](void* arg) {
            MqttProtocol* protocol = static_cast<MqttProtocol*>(arg);
            auto state = protocol->callback_state_;
            if (state->shutting_down.load(std::memory_order_acquire)) {
                return;
            }
            const uint32_t generation =
                state->generation.load(std::memory_order_acquire);
            ESP_LOGI(TAG, "Reconnecting to MQTT server");
            Application::GetInstance().Schedule([protocol, state, generation]() {
                // 主循环真正执行前再次校验：协议可能已被销毁/重建。
                if (state->shutting_down.load(std::memory_order_acquire) ||
                    state->generation.load(std::memory_order_acquire) != generation) {
                    ESP_LOGI(TAG, "Skip stale MQTT reconnect request");
                    return;
                }
                protocol->StartMqttClient(false);
            });
        },
        .arg = this,
    };
    esp_timer_create(&reconnect_timer_args, &reconnect_timer_);
}

MqttProtocol::~MqttProtocol() {
    ESP_LOGI(TAG, "MqttProtocol deinit");
    // 先置关闭标志，让已经排队的回调/重连任务在主循环里自行失效。
    if (callback_state_) {
        callback_state_->shutting_down.store(true, std::memory_order_release);
    }
    if (reconnect_timer_ != nullptr) {
        // 等待正在执行的回调退出，避免删除后定时器回调再访问本对象。
        esp_timer_stop_blocking(reconnect_timer_, portMAX_DELAY);
        esp_timer_delete(reconnect_timer_);
        reconnect_timer_ = nullptr;
    }

    // 先停 MQTT（esp_mqtt_client_stop 会等待其事件任务退出），再释放 UDP；
    // 反过来会让 MQTT 回调在 UDP 已销毁后仍可能访问本对象状态。
    mqtt_.reset();
    {
        std::lock_guard<std::mutex> lock(channel_mutex_);
        udp_.reset();
        session_id_.clear();
        error_occurred_ = true;
    }

    if (event_group_handle_ != nullptr) {
        vEventGroupDelete(event_group_handle_);
        event_group_handle_ = nullptr;
    }
}

bool MqttProtocol::Start() {
    return StartMqttClient(false);
}

bool MqttProtocol::StartMqttClient(bool report_error) {
    auto state = callback_state_;
    if (state->shutting_down.load(std::memory_order_acquire)) {
        ESP_LOGW(TAG, "MqttProtocol is shutting down, skip StartMqttClient");
        return false;
    }
    if (reconnect_timer_ != nullptr) {
        // 先停掉旧的重连定时器并等其回调退出，再让旧代回调失效。
        esp_timer_stop_blocking(reconnect_timer_, portMAX_DELAY);
    }
    // 递增 generation：旧 MQTT/UDP 回调即使还在路上，也会被直接忽略。
    const uint32_t generation =
        state->generation.fetch_add(1, std::memory_order_acq_rel) + 1;

    // 重建前作废旧会话：清 UDP 与 session，并置通道无效。
    {
        std::lock_guard<std::mutex> lock(channel_mutex_);
        udp_.reset();
        session_id_.clear();
        error_occurred_ = true;
    }

    if (mqtt_ != nullptr) {
        ESP_LOGW(TAG, "Mqtt client already started");
        mqtt_.reset();
    }

    Settings settings("mqtt", false);
    auto endpoint = settings.GetString("endpoint");
    auto client_id = settings.GetString("client_id");
    auto username = settings.GetString("username");
    auto password = settings.GetString("password");
    int keepalive_interval = settings.GetInt("keepalive", 240);
    publish_topic_ = settings.GetString("publish_topic");

    if (endpoint.empty()) {
        ESP_LOGW(TAG, "MQTT endpoint is not specified");
        if (report_error) {
            SetError(Lang::Strings::SERVER_NOT_FOUND);
        }
        return false;
    }

    auto network = Board::GetInstance().GetNetwork();
    if (network == nullptr) {
        ESP_LOGE(TAG, "Network is not ready, cannot create mqtt client");
        if (report_error) {
            SetError(Lang::Strings::SERVER_NOT_FOUND);
        }
        return false;
    }
    mqtt_ = network->CreateMqtt(0);
    if (mqtt_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create mqtt client");
        return false;
    }
    mqtt_->SetKeepAlive(keepalive_interval);

    mqtt_->OnDisconnected([this, state, generation]() {
        if (state->shutting_down.load(std::memory_order_acquire) ||
            state->generation.load(std::memory_order_acquire) != generation) {
            return;
        }
        // 断线即作废旧会话：清 UDP/session 并置通道无效，
        // 避免旧会话的 UDP 继续收发或 IsAudioChannelOpened() 仍为真。
        {
            std::lock_guard<std::mutex> lock(channel_mutex_);
            udp_.reset();
            session_id_.clear();
            error_occurred_ = true;
        }
        if (on_disconnected_ != nullptr) {
            on_disconnected_();
        }
        ESP_LOGI(TAG, "MQTT disconnected, schedule reconnect in %d seconds", MQTT_RECONNECT_INTERVAL_MS / 1000);
        esp_timer_start_once(reconnect_timer_, MQTT_RECONNECT_INTERVAL_MS * 1000);
    });

    mqtt_->OnConnected([this, state, generation]() {
        if (state->shutting_down.load(std::memory_order_acquire) ||
            state->generation.load(std::memory_order_acquire) != generation) {
            return;
        }
        if (on_connected_ != nullptr) {
            on_connected_();
        }
        esp_timer_stop(reconnect_timer_);
    });

    mqtt_->OnMessage([this, state, generation](const std::string& topic, const std::string& payload) {
        if (state->shutting_down.load(std::memory_order_acquire) ||
            state->generation.load(std::memory_order_acquire) != generation) {
            return;
        }
        cJSON* root = cJSON_ParseWithLength(payload.data(), payload.size());
        if (root == nullptr) {
            ESP_LOGE(TAG, "Failed to parse json message %s", payload.c_str());
            return;
        }
        cJSON* type = cJSON_GetObjectItem(root, "type");
        if (!cJSON_IsString(type)) {
            ESP_LOGE(TAG, "Message type is invalid");
            cJSON_Delete(root);
            return;
        }

        if (strcmp(type->valuestring, "hello") == 0) {
            ParseServerHello(root);
        } else if (strcmp(type->valuestring, "goodbye") == 0) {
            auto session_id = cJSON_GetObjectItem(root, "session_id");
            // 字段缺失或类型错误时按“全局 goodbye”处理，但绝不直接解引用 NULL。
            const char* session_id_str =
                cJSON_IsString(session_id) ? session_id->valuestring : nullptr;
            ESP_LOGI(TAG, "Received goodbye message, session_id: %s",
                     session_id_str != nullptr ? session_id_str : "null");
            bool session_matches = (session_id_str == nullptr);
            if (!session_matches) {
                std::lock_guard<std::mutex> lock(channel_mutex_);
                session_matches = (session_id_ == session_id_str);
            }
            if (session_matches) {
                Application::GetInstance().Schedule([this, state, generation]() {
                    if (state->shutting_down.load(std::memory_order_acquire) ||
                        state->generation.load(std::memory_order_acquire) != generation) {
                        return;
                    }
                    CloseAudioChannel();
                });
            }
        } else if (on_incoming_json_ != nullptr) {
            on_incoming_json_(root);
        }
        cJSON_Delete(root);
        last_incoming_time_ = std::chrono::steady_clock::now();
    });

    ESP_LOGI(TAG, "Connecting to endpoint %s", endpoint.c_str());
    std::string broker_address;
    int broker_port = 8883;
    size_t pos = endpoint.find(':');
    if (pos != std::string::npos) {
        broker_address = endpoint.substr(0, pos);
        const std::string port_str = endpoint.substr(pos + 1);
        errno = 0;
        char* end = nullptr;
        const long parsed_port = strtol(port_str.c_str(), &end, 10);
        if (broker_address.empty() || port_str.empty() || errno != 0 ||
            end == port_str.c_str() || *end != '\0' || parsed_port < 1 ||
            parsed_port > 65535) {
            ESP_LOGE(TAG, "Invalid MQTT endpoint: %s", endpoint.c_str());
            mqtt_.reset();
            if (report_error) {
                SetError(Lang::Strings::SERVER_NOT_FOUND);
            }
            return false;
        }
        broker_port = static_cast<int>(parsed_port);
    } else {
        broker_address = endpoint;
    }
    if (!mqtt_->Connect(broker_address, broker_port, client_id, username, password)) {
        ESP_LOGE(TAG, "Failed to connect to endpoint, code=%d", mqtt_->GetLastError());
        if (report_error) {
            SetError(Lang::Strings::SERVER_NOT_CONNECTED);
        }
        if (reconnect_timer_ != nullptr) {
            esp_timer_start_once(reconnect_timer_, MQTT_RECONNECT_INTERVAL_MS * 1000);
        }
        return false;
    }

    ESP_LOGI(TAG, "Connected to endpoint");
    return true;
}

bool MqttProtocol::SendText(const std::string& text) {
    if (publish_topic_.empty()) {
        return false;
    }
    if (mqtt_ == nullptr) {
        ESP_LOGE(TAG, "MQTT client is not ready");
        return false;
    }
    if (!mqtt_->Publish(publish_topic_, text)) {
        ESP_LOGE(TAG, "Failed to publish message: %s", text.c_str());
        SetError(Lang::Strings::SERVER_ERROR);
        return false;
    }
    return true;
}

bool MqttProtocol::SendAudio(std::unique_ptr<AudioStreamPacket> packet) {
    std::lock_guard<std::mutex> lock(channel_mutex_);
    if (udp_ == nullptr || packet == nullptr) {
        return false;
    }
    // hello 未成功或 nonce 长度异常时拒绝发送，避免对 nonce 缓冲区越界写。
    if (aes_nonce_.size() != kAesNonceSize) {
        ESP_LOGE(TAG, "Invalid AES nonce length: %u, expected %u",
                 static_cast<unsigned>(aes_nonce_.size()),
                 static_cast<unsigned>(kAesNonceSize));
        return false;
    }
    if (packet->payload.size() > 0xFFFF) {
        ESP_LOGE(TAG, "Audio payload too large: %u",
                 static_cast<unsigned>(packet->payload.size()));
        return false;
    }

    std::string nonce(aes_nonce_);
    *(uint16_t*)&nonce[2] = htons(packet->payload.size());
    *(uint32_t*)&nonce[8] = htonl(packet->timestamp);
    *(uint32_t*)&nonce[12] = htonl(++local_sequence_);

    std::string encrypted;
    encrypted.resize(aes_nonce_.size() + packet->payload.size());
    memcpy(encrypted.data(), nonce.data(), nonce.size());

    size_t nc_off = 0;
    uint8_t stream_block[16] = {0};
    if (mbedtls_aes_crypt_ctr(&aes_ctx_, packet->payload.size(), &nc_off, (uint8_t*)nonce.c_str(), stream_block,
        (uint8_t*)packet->payload.data(), (uint8_t*)&encrypted[nonce.size()]) != 0) {
        ESP_LOGE(TAG, "Failed to encrypt audio data");
        return false;
    }

    return udp_->Send(encrypted) > 0;
}

void MqttProtocol::CloseAudioChannel() {
    std::string session_id;
    {
        std::lock_guard<std::mutex> lock(channel_mutex_);
        session_id = session_id_;
        udp_.reset();
        session_id_.clear();
    }

    std::string message = "{";
    message += "\"session_id\":\"" + session_id + "\",";
    message += "\"type\":\"goodbye\"";
    message += "}";
    if (mqtt_ != nullptr && mqtt_->IsConnected()) {
        SendText(message);
    }

    if (on_audio_channel_closed_ != nullptr) {
        on_audio_channel_closed_();
    }
}

bool MqttProtocol::OpenAudioChannel() {
    if (IsAudioChannelOpened()) {
        CloseAudioChannel();
    }
    if (mqtt_ == nullptr || !mqtt_->IsConnected()) {
        ESP_LOGI(TAG, "MQTT is not connected, try to connect now");
        if (!StartMqttClient(true)) {
            return false;
        }
    }

    auto state = callback_state_;
    const uint32_t generation = state->generation.load(std::memory_order_acquire);
    {
        // 开新会话前丢弃残留的旧 UDP 通道与 session。
        std::lock_guard<std::mutex> lock(channel_mutex_);
        udp_.reset();
        session_id_.clear();
        error_occurred_ = false;
    }
    xEventGroupClearBits(event_group_handle_, MQTT_PROTOCOL_SERVER_HELLO_EVENT);

    auto message = GetHelloMessage();
    if (!SendText(message)) {
        return false;
    }

    // 等待服务器响应
    EventBits_t bits = xEventGroupWaitBits(event_group_handle_, MQTT_PROTOCOL_SERVER_HELLO_EVENT, pdTRUE, pdFALSE, pdMS_TO_TICKS(10000));
    if (!(bits & MQTT_PROTOCOL_SERVER_HELLO_EVENT)) {
        ESP_LOGE(TAG, "Failed to receive server hello");
        SetError(Lang::Strings::SERVER_TIMEOUT);
        return false;
    }

    std::lock_guard<std::mutex> lock(channel_mutex_);
    if (state->shutting_down.load(std::memory_order_acquire) ||
        state->generation.load(std::memory_order_acquire) != generation ||
        error_occurred_ || mqtt_ == nullptr || !mqtt_->IsConnected()) {
        // 等待 hello 期间断线/重建：不要带着旧会话创建 UDP 通道。
        ESP_LOGE(TAG, "MQTT disconnected before audio channel could be opened");
        error_occurred_ = true;
        return false;
    }
    auto network = Board::GetInstance().GetNetwork();
    if (network == nullptr) {
        ESP_LOGE(TAG, "Network is not ready, cannot create udp channel");
        return false;
    }
    udp_ = network->CreateUdp(2);
    if (udp_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create udp channel");
        return false;
    }
    udp_->OnMessage([this, state, generation](const std::string& data) {
        if (state->shutting_down.load(std::memory_order_acquire) ||
            state->generation.load(std::memory_order_acquire) != generation) {
            return;
        }
        /*
         * UDP Encrypted OPUS Packet Format:
         * |type 1u|flags 1u|payload_len 2u|ssrc 4u|timestamp 4u|sequence 4u|
         * |payload payload_len|
         */
        if (data.size() < kAesNonceSize) {
            ESP_LOGE(TAG, "Invalid audio packet size: %u",
                     static_cast<unsigned>(data.size()));
            return;
        }
        if (data[0] != 0x01) {
            ESP_LOGE(TAG, "Invalid audio packet type: %x", data[0]);
            return;
        }
        uint32_t timestamp = ntohl(*(uint32_t*)&data[8]);
        uint32_t sequence = ntohl(*(uint32_t*)&data[12]);
        if (sequence < remote_sequence_) {
            ESP_LOGW(TAG, "Received audio packet with old sequence: %lu, expected: %lu", sequence, remote_sequence_);
            return;
        }
        if (sequence != remote_sequence_ + 1) {
            ESP_LOGW(TAG, "Received audio packet with wrong sequence: %lu, expected: %lu", sequence, remote_sequence_ + 1);
        }

        size_t decrypted_size = data.size() - kAesNonceSize;
        size_t nc_off = 0;
        uint8_t stream_block[16] = {0};
        auto nonce = (uint8_t*)data.data();
        auto encrypted = (uint8_t*)data.data() + kAesNonceSize;
        auto packet = std::make_unique<AudioStreamPacket>();
        packet->sample_rate = server_sample_rate_;
        packet->frame_duration = server_frame_duration_;
        packet->timestamp = timestamp;
        packet->payload.resize(decrypted_size);
        int ret = mbedtls_aes_crypt_ctr(&aes_ctx_, decrypted_size, &nc_off, nonce, stream_block, encrypted, (uint8_t*)packet->payload.data());
        if (ret != 0) {
            ESP_LOGE(TAG, "Failed to decrypt audio data, ret: %d", ret);
            return;
        }
        if (on_incoming_audio_ != nullptr) {
            on_incoming_audio_(std::move(packet));
        }
        remote_sequence_ = sequence;
        last_incoming_time_ = std::chrono::steady_clock::now();
    });

    udp_->Connect(udp_server_, udp_port_);

    if (on_audio_channel_opened_ != nullptr) {
        on_audio_channel_opened_();
    }
    return true;
}

std::string MqttProtocol::GetHelloMessage() {
    // 发送 hello 消息申请 UDP 通道
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "hello");
    cJSON_AddNumberToObject(root, "version", 3);
    cJSON_AddStringToObject(root, "transport", "udp");
    cJSON* features = cJSON_CreateObject();
    cJSON_AddBoolToObject(features, "mcp", true);
    cJSON_AddItemToObject(root, "features", features);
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

void MqttProtocol::ParseServerHello(const cJSON* root) {
    auto transport = cJSON_GetObjectItem(root, "transport");
    if (!cJSON_IsString(transport) || strcmp(transport->valuestring, "udp") != 0) {
        ESP_LOGE(TAG, "Unsupported transport: %s",
                 cJSON_IsString(transport) ? transport->valuestring : "(missing)");
        return;
    }

    auto session_id = cJSON_GetObjectItem(root, "session_id");
    std::string hello_session_id;
    if (cJSON_IsString(session_id)) {
        hello_session_id = session_id->valuestring;
    }

    // Get sample rate from hello message
    int hello_sample_rate = server_sample_rate_;
    int hello_frame_duration = server_frame_duration_;
    auto audio_params = cJSON_GetObjectItem(root, "audio_params");
    if (cJSON_IsObject(audio_params)) {
        auto sample_rate = cJSON_GetObjectItem(audio_params, "sample_rate");
        if (cJSON_IsNumber(sample_rate)) {
            hello_sample_rate = sample_rate->valueint;
        }
        auto frame_duration = cJSON_GetObjectItem(audio_params, "frame_duration");
        if (cJSON_IsNumber(frame_duration)) {
            hello_frame_duration = frame_duration->valueint;
        }
    }

    auto udp = cJSON_GetObjectItem(root, "udp");
    if (!cJSON_IsObject(udp)) {
        ESP_LOGE(TAG, "UDP is not specified");
        return;
    }

    auto server = cJSON_GetObjectItem(udp, "server");
    auto port = cJSON_GetObjectItem(udp, "port");
    auto key = cJSON_GetObjectItem(udp, "key");
    auto nonce = cJSON_GetObjectItem(udp, "nonce");
    if (!cJSON_IsString(server) || !cJSON_IsString(key) || !cJSON_IsString(nonce)) {
        ESP_LOGE(TAG, "UDP hello: server/key/nonce must be strings");
        return;
    }
    if (!cJSON_IsNumber(port)) {
        ESP_LOGE(TAG, "UDP hello: port must be a number");
        return;
    }
    const double port_value = port->valuedouble;
    if (port_value < 1 || port_value > 65535 ||
        port_value != static_cast<double>(static_cast<int>(port_value))) {
        ESP_LOGE(TAG, "UDP hello: invalid port %.0f", port_value);
        return;
    }

    std::string udp_server(server->valuestring);
    if (!IsValidUdpServerHost(udp_server)) {
        ESP_LOGE(TAG, "UDP hello: invalid server '%s'", udp_server.c_str());
        return;
    }

    // key/nonce 都是十六进制字符串，解码后必须严格为 16 字节（AES-128）。
    std::string key_bytes = DecodeHexString(key->valuestring);
    std::string nonce_bytes = DecodeHexString(nonce->valuestring);
    if (key_bytes.size() != kAesKeySize) {
        ESP_LOGE(TAG,
                 "UDP hello: invalid key (hex len %u, decoded %u bytes, expected 16)",
                 static_cast<unsigned>(strlen(key->valuestring)),
                 static_cast<unsigned>(key_bytes.size()));
        return;
    }
    if (nonce_bytes.size() != kAesNonceSize) {
        ESP_LOGE(TAG,
                 "UDP hello: invalid nonce (hex len %u, decoded %u bytes, expected 16)",
                 static_cast<unsigned>(strlen(nonce->valuestring)),
                 static_cast<unsigned>(nonce_bytes.size()));
        return;
    }

    // 全部校验通过后才落状态，避免半初始化；与 SendAudio/UDP 回调共用 channel_mutex_。
    {
        std::lock_guard<std::mutex> lock(channel_mutex_);
        mbedtls_aes_init(&aes_ctx_);
        if (mbedtls_aes_setkey_enc(
                &aes_ctx_, reinterpret_cast<const unsigned char*>(key_bytes.data()), 128) != 0) {
            ESP_LOGE(TAG, "UDP hello: failed to set AES key");
            return;
        }
        if (!hello_session_id.empty()) {
            session_id_ = std::move(hello_session_id);
            ESP_LOGI(TAG, "Session ID: %s", session_id_.c_str());
        }
        server_sample_rate_ = hello_sample_rate;
        server_frame_duration_ = hello_frame_duration;
        udp_server_ = std::move(udp_server);
        udp_port_ = static_cast<int>(port_value);
        aes_nonce_ = std::move(nonce_bytes);
        local_sequence_ = 0;
        remote_sequence_ = 0;
        error_occurred_ = false;
    }
    xEventGroupSetBits(event_group_handle_, MQTT_PROTOCOL_SERVER_HELLO_EVENT);
}

static const char hex_chars[] = "0123456789ABCDEF";
// 辅助函数，将单个十六进制字符转换为对应的数值
static inline uint8_t CharToHex(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return 0;  // 对于无效输入，返回0
}

static inline bool IsHexChar(char c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') ||
           (c >= 'a' && c <= 'f');
}

std::string MqttProtocol::DecodeHexString(const std::string& hex_string) {
    // 奇数长度或含非十六进制字符时返回空串，避免越界读取 i+1。
    if (hex_string.size() % 2 != 0) {
        return "";
    }
    std::string decoded;
    decoded.reserve(hex_string.size() / 2);
    for (size_t i = 0; i < hex_string.size(); i += 2) {
        if (!IsHexChar(hex_string[i]) || !IsHexChar(hex_string[i + 1])) {
            return "";
        }
        char byte = static_cast<char>((CharToHex(hex_string[i]) << 4) |
                                      CharToHex(hex_string[i + 1]));
        decoded.push_back(byte);
    }
    return decoded;
}

bool MqttProtocol::IsAudioChannelOpened() const {
    std::lock_guard<std::mutex> lock(channel_mutex_);
    // MQTT 已断开时，即使 UDP 对象尚未回收也不能算“通道已打开”。
    return udp_ != nullptr && mqtt_ != nullptr && mqtt_->IsConnected() &&
           !error_occurred_ && !IsTimeout();
}
