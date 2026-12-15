#include "ota.h"
#include "display.h"
#include "system_info.h"
#include "settings.h"
#include "assets/lang_config.h"

#include <cJSON.h>
#include <esp_log.h>
#include <esp_partition.h>
#include <esp_ota_ops.h>
#include <esp_app_format.h>
#include <esp_efuse.h>
#include <esp_efuse_table.h>
#include <esp_task_wdt.h>
#include "ota_screen.h"
#include "esp_lv_adapter.h"
#ifdef SOC_HMAC_SUPPORTED
#include <esp_hmac.h>
#endif

#include <cstring>
#include <cerrno>
#include <cctype>
#include <climits>
#include <cstdlib>
#include <vector>
#include <sstream>
#include <algorithm>

#define TAG "Ota"

namespace {

// 固件下载只允许明确的 https:// URL（拒绝 http://、空串、带空白控制字符或无主机名）。
bool IsHttpsUrl(const std::string& url) {
    constexpr const char* kHttpsScheme = "https://";
    constexpr size_t kSchemeLen = 8;
    if (url.size() <= kSchemeLen || url.size() > 1024) {
        return false;
    }
    for (size_t i = 0; i < kSchemeLen; ++i) {
        if (std::tolower(static_cast<unsigned char>(url[i])) != kHttpsScheme[i]) {
            return false;
        }
    }
    for (unsigned char c : url) {
        if (c <= 0x20 || c == 0x7f) {
            return false;
        }
    }
    const size_t host_start = kSchemeLen;
    size_t host_end = url.find_first_of("/?#", host_start);
    if (host_end == std::string::npos) {
        host_end = url.size();
    }
    const std::string authority = url.substr(host_start, host_end - host_start);
    if (authority.empty() || authority.find('@') != std::string::npos) {
        return false;
    }
    return true;
}

class LvglPauseGuard {
public:
    LvglPauseGuard() {
        if (OtaScreen::IsActive()) {
            return;
        }
        if (esp_lv_adapter_is_initialized()) {
            if (esp_lv_adapter_pause(-1) == ESP_OK) {
                paused_ = true;
            }
        }
    }

    ~LvglPauseGuard() {
        if (paused_) {
            esp_lv_adapter_resume();
        }
    }

private:
    bool paused_ = false;
};

}  // namespace


Ota::Ota() {
#ifdef ESP_EFUSE_BLOCK_USR_DATA
    // Read Serial Number from efuse user_data
    uint8_t serial_number[33] = {0};
    if (esp_efuse_read_field_blob(ESP_EFUSE_USER_DATA, serial_number, 32 * 8) == ESP_OK) {
        if (serial_number[0] == 0) {
            has_serial_number_ = false;
        } else {
            serial_number_ = std::string(reinterpret_cast<char*>(serial_number), 32);
            has_serial_number_ = true;
        }
    }
#endif
}

Ota::~Ota() {
}

std::string Ota::GetCheckVersionUrl() {
    static constexpr const char* kDefaultOtaUrl = "https://api.tenclass.net/xiaozhi/ota/";
    Settings settings("wifi", false);
    std::string url = settings.GetString("ota_url");
    if (url.empty()) {
        url = kDefaultOtaUrl;
    }
    return url;
}

std::unique_ptr<Http> Ota::SetupHttp() {
    auto& board = Board::GetInstance();
    auto network = board.GetNetwork();
    if (network == nullptr) {
        ESP_LOGW(TAG, "Network interface is not ready, skip OTA HTTP setup");
        return nullptr;
    }
    auto http = network->CreateHttp(0);
    if (!http) {
        ESP_LOGW(TAG, "Failed to create HTTP client");
        return nullptr;
    }
    auto user_agent = SystemInfo::GetUserAgent();
    http->SetHeader("Activation-Version", has_serial_number_ ? "2" : "1");
    http->SetHeader("Device-Id", SystemInfo::GetMacAddress().c_str());
    http->SetHeader("Client-Id", board.GetUuid());
    if (has_serial_number_) {
        http->SetHeader("Serial-Number", serial_number_.c_str());
        ESP_LOGI(TAG, "Setup HTTP, User-Agent: %s, Serial-Number: %s", user_agent.c_str(), serial_number_.c_str());
    }
    http->SetHeader("User-Agent", user_agent);
    http->SetHeader("Accept-Language", Lang::CODE);
    http->SetHeader("Content-Type", "application/json");

    return http;
}

/* 
 * Specification: https://ccnphfhqs21z.feishu.cn/wiki/FjW6wZmisimNBBkov6OcmfvknVd
 */
esp_err_t Ota::CheckVersion() {
    auto& board = Board::GetInstance();
    auto app_desc = esp_app_get_description();

    // Check if there is a new firmware version available
    current_version_ = app_desc->version;
    ESP_LOGI(TAG, "Current version: %s", current_version_.c_str());

    std::string url = GetCheckVersionUrl();
    if (url.length() < 10) {
        ESP_LOGE(TAG, "Check version URL is not properly set");
        return ESP_ERR_INVALID_ARG;
    }

    auto http = SetupHttp();
    if (!http) {
        return ESP_ERR_INVALID_STATE;
    }

    std::string data = board.GetSystemInfoJson();
    std::string method = data.length() > 0 ? "POST" : "GET";
    http->SetContent(std::move(data));

    if (!http->Open(method, url)) {
        int last_error = http->GetLastError();
        ESP_LOGE(TAG, "Failed to open HTTP connection, code=0x%x", last_error);
        return last_error;
    }

    auto status_code = http->GetStatusCode();
    if (status_code != 200) {
        ESP_LOGE(TAG, "Failed to check version, status code: %d", status_code);
        return status_code;
    }

    data = http->ReadAll();
    http->Close();

    // Response: { "firmware": { "version": "1.0.0", "url": "http://" } }
    // Parse the JSON response and check if the version is newer
    // If it is, set has_new_version_ to true and store the new version and URL
    
    cJSON *root = cJSON_Parse(data.c_str());
    if (root == NULL) {
        ESP_LOGE(TAG, "Failed to parse JSON response");
        return ESP_ERR_INVALID_RESPONSE;
    }

    has_activation_code_ = false;
    has_activation_challenge_ = false;
    cJSON *activation = cJSON_GetObjectItem(root, "activation");
    if (cJSON_IsObject(activation)) {
        cJSON* message = cJSON_GetObjectItem(activation, "message");
        if (cJSON_IsString(message)) {
            activation_message_ = message->valuestring;
        }
        cJSON* code = cJSON_GetObjectItem(activation, "code");
        if (cJSON_IsString(code)) {
            activation_code_ = code->valuestring;
            has_activation_code_ = true;
        }
        cJSON* challenge = cJSON_GetObjectItem(activation, "challenge");
        if (cJSON_IsString(challenge)) {
            activation_challenge_ = challenge->valuestring;
            has_activation_challenge_ = true;
        }
        cJSON* timeout_ms = cJSON_GetObjectItem(activation, "timeout_ms");
        if (cJSON_IsNumber(timeout_ms)) {
            activation_timeout_ms_ = timeout_ms->valueint;
        }
    }

    has_mqtt_config_ = false;
    cJSON *mqtt = cJSON_GetObjectItem(root, "mqtt");
    if (cJSON_IsObject(mqtt)) {
        Settings settings("mqtt", true);
        cJSON *item = NULL;
        cJSON_ArrayForEach(item, mqtt) {
            if (cJSON_IsString(item)) {
                if (settings.GetString(item->string) != item->valuestring) {
                    settings.SetString(item->string, item->valuestring);
                }
            } else if (cJSON_IsNumber(item)) {
                if (settings.GetInt(item->string) != item->valueint) {
                    settings.SetInt(item->string, item->valueint);
                }
            }
        }
        has_mqtt_config_ = true;
    } else {
        ESP_LOGI(TAG, "No mqtt section found !");
    }

    has_websocket_config_ = false;
    cJSON *websocket = cJSON_GetObjectItem(root, "websocket");
    if (cJSON_IsObject(websocket)) {
        Settings settings("websocket", true);
        cJSON *item = NULL;
        cJSON_ArrayForEach(item, websocket) {
            if (cJSON_IsString(item)) {
                if (settings.GetString(item->string) != item->valuestring) {
                    settings.SetString(item->string, item->valuestring);
                }
            } else if (cJSON_IsNumber(item)) {
                if (settings.GetInt(item->string) != item->valueint) {
                    settings.SetInt(item->string, item->valueint);
                }
            }
        }
        has_websocket_config_ = true;
    } else {
        ESP_LOGI(TAG, "No websocket section found!");
    }

    has_server_time_ = false;
    cJSON *server_time = cJSON_GetObjectItem(root, "server_time");
    if (cJSON_IsObject(server_time)) {
        cJSON *timestamp = cJSON_GetObjectItem(server_time, "timestamp");
        cJSON *timezone_offset = cJSON_GetObjectItem(server_time, "timezone_offset");
        
        if (cJSON_IsNumber(timestamp)) {
            // 设置系统时间
            struct timeval tv;
            double ts = timestamp->valuedouble;

            // 时间戳本身是 UTC 纪元时间，绝不能叠加 timezone_offset：
            // 显示时 localtime() 会按 TZ 再加一次，叠加就会整整多/少 8 小时。
            if (cJSON_IsNumber(timezone_offset)) {
                ESP_LOGI(TAG, "server timezone_offset=%d min (仅记录，不参与对时)",
                         timezone_offset->valueint);
            }

            tv.tv_sec = (time_t)(ts / 1000);  // 转换毫秒为秒
            tv.tv_usec = (suseconds_t)((long long)ts % 1000) * 1000;  // 剩余的毫秒转换为微秒
            settimeofday(&tv, NULL);
            has_server_time_ = true;
        }
    } else {
        ESP_LOGW(TAG, "No server_time section found!");
    }

    has_new_version_ = false;
    cJSON *firmware = cJSON_GetObjectItem(root, "firmware");
    if (cJSON_IsObject(firmware)) {
        cJSON *version = cJSON_GetObjectItem(firmware, "version");
        if (cJSON_IsString(version)) {
            firmware_version_ = version->valuestring;
        }
        cJSON *url = cJSON_GetObjectItem(firmware, "url");
        if (cJSON_IsString(url)) {
            firmware_url_ = url->valuestring;
        }

        if (cJSON_IsString(version) && cJSON_IsString(url)) {
            if (!IsHttpsUrl(firmware_url_)) {
                // 服务器下发非 https 下载地址时拒绝自动升级（不做 Secure Boot 时的基础加固）。
                ESP_LOGE(TAG, "Reject non-https firmware URL: %s", firmware_url_.c_str());
                has_new_version_ = false;
            } else {
                // Check if the version is newer, for example, 0.1.0 is newer than 0.0.1
                has_new_version_ = IsNewVersionAvailable(current_version_, firmware_version_);
                if (has_new_version_) {
                    ESP_LOGI(TAG, "New version available: %s", firmware_version_.c_str());
                } else {
                    ESP_LOGI(TAG, "Current is the latest version");
                }
                // If the force flag is set to 1, the given version is forced to be installed
                cJSON *force = cJSON_GetObjectItem(firmware, "force");
                if (cJSON_IsNumber(force) && force->valueint == 1) {
                    has_new_version_ = true;
                }
            }
        }
    } else {
        ESP_LOGW(TAG, "No firmware section found!");
    }

    cJSON_Delete(root);
    return ESP_OK;
}

void Ota::MarkCurrentVersionValid() {
    auto partition = esp_ota_get_running_partition();
    if (strcmp(partition->label, "factory") == 0) {
        ESP_LOGI(TAG, "Running from factory partition, skipping");
        return;
    }

    ESP_LOGI(TAG, "Running partition: %s", partition->label);
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(partition, &state) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to get state of partition");
        return;
    }

    if (state == ESP_OTA_IMG_PENDING_VERIFY) {
        ESP_LOGI(TAG, "Marking firmware as valid");
        esp_ota_mark_app_valid_cancel_rollback();
    }
}

bool Ota::Upgrade(const std::string& firmware_url) {
    // 不做 Secure Boot 的前提下，至少保证下载链路是 https 且镜像描述与当前固件同源。
    if (!IsHttpsUrl(firmware_url)) {
        ESP_LOGE(TAG, "Refuse firmware upgrade from non-https URL: %s", firmware_url.c_str());
        return false;
    }
    LvglPauseGuard lvgl_pause;
    ESP_LOGI(TAG, "Upgrading firmware from %s", firmware_url.c_str());
    esp_ota_handle_t update_handle = 0;
    auto update_partition = esp_ota_get_next_update_partition(NULL);
    if (update_partition == NULL) {
        ESP_LOGE(TAG, "Failed to get update partition");
        return false;
    }

    ESP_LOGI(TAG, "Writing to partition %s at offset 0x%lx", update_partition->label, update_partition->address);
    constexpr size_t kAppDescOffset = sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t);
    constexpr size_t kMinHeaderSize = kAppDescOffset + sizeof(esp_app_desc_t);
    bool image_header_checked = false;
    char pending_buf[1024];
    size_t pending_len = 0;

    auto network = Board::GetInstance().GetNetwork();
    if (network == nullptr) {
        ESP_LOGE(TAG, "Network interface is not ready, cannot download firmware");
        return false;
    }
    auto http = network->CreateHttp(0);
    if (!http) {
        ESP_LOGE(TAG, "Failed to create HTTP client");
        return false;
    }
    if (!http->Open("GET", firmware_url)) {
        ESP_LOGE(TAG, "Failed to open HTTP connection");
        return false;
    }

    if (http->GetStatusCode() != 200) {
        ESP_LOGE(TAG, "Failed to get firmware, status code: %d", http->GetStatusCode());
        return false;
    }

    size_t content_length = http->GetBodyLength();
    if (content_length == 0) {
        ESP_LOGE(TAG, "Failed to get content length");
        return false;
    }

    char buffer[512];
    size_t total_read = 0, recent_read = 0;
    auto last_calc_time = esp_timer_get_time();
    while (true) {
        // esp_task_wdt_reset();
        int ret = http->Read(buffer, sizeof(buffer));
        if (ret < 0) {
            ESP_LOGE(TAG, "Failed to read HTTP data: %s", esp_err_to_name(ret));
            if (update_handle != 0) {
                esp_ota_abort(update_handle);
                update_handle = 0;
            }
            return false;
        }

        recent_read += ret;
        total_read += ret;
        if (esp_timer_get_time() - last_calc_time >= 1000000 || ret == 0) {
            size_t progress = total_read * 100 / content_length;
            ESP_LOGI(TAG, "Progress: %u%% (%u/%u), Speed: %uB/s", progress, (unsigned)total_read, (unsigned)content_length, (unsigned)recent_read);
            if (upgrade_callback_) {
                upgrade_callback_(progress, total_read, content_length, recent_read);
            }
            last_calc_time = esp_timer_get_time();
            recent_read = 0;
        }

        if (ret == 0) {
            break;
        }

        if (!image_header_checked) {
            if (pending_len + ret > sizeof(pending_buf)) {
                ESP_LOGE(TAG, "Pending buffer overflow: %u + %d", (unsigned)pending_len, ret);
                if (update_handle != 0) {
                    esp_ota_abort(update_handle);
                    update_handle = 0;
                }
                return false;
            }
            memcpy(pending_buf + pending_len, buffer, ret);
            pending_len += ret;
            if (pending_len >= kMinHeaderSize) {
                esp_app_desc_t new_app_info;
                memcpy(&new_app_info, pending_buf + kAppDescOffset, sizeof(esp_app_desc_t));

                const esp_app_desc_t* current_app = esp_app_get_description();
                const char* reject_reason = nullptr;
                if (new_app_info.magic_word != ESP_APP_DESC_MAGIC_WORD) {
                    reject_reason = "invalid app descriptor magic";
                } else if (memchr(new_app_info.project_name, '\0',
                                  sizeof(new_app_info.project_name)) == nullptr ||
                           new_app_info.project_name[0] == '\0') {
                    reject_reason = "missing/invalid project_name";
                } else if (strncmp(new_app_info.project_name, current_app->project_name,
                                   sizeof(new_app_info.project_name)) != 0) {
                    reject_reason = "project_name mismatch";
                } else if (memchr(new_app_info.version, '\0',
                                  sizeof(new_app_info.version)) == nullptr ||
                           new_app_info.version[0] == '\0') {
                    reject_reason = "missing/invalid version";
                } else {
                    bool valid_chars = true;
                    for (size_t i = 0; new_app_info.version[i] != '\0'; ++i) {
                        const unsigned char c =
                            static_cast<unsigned char>(new_app_info.version[i]);
                        if (!std::isalnum(c) && c != '.' && c != '-' && c != '_' &&
                            c != '+') {
                            valid_chars = false;
                            break;
                        }
                    }
                    if (!valid_chars || ParseVersion(new_app_info.version).empty()) {
                        reject_reason = "invalid version format";
                    } else if (!firmware_version_.empty() &&
                               firmware_url == firmware_url_ &&
                               strcmp(new_app_info.version, firmware_version_.c_str()) != 0) {
                        // OTA 服务器先宣告了版本号，镜像内版本必须与之一致，避免“说 A 装 B”。
                        reject_reason = "version does not match advertised firmware version";
                    }
                }
                if (reject_reason != nullptr) {
                    ESP_LOGE(TAG,
                             "Reject firmware image: %s (project_name='%.*s', version='%.*s', current='%s')",
                             reject_reason,
                             static_cast<int>(sizeof(new_app_info.project_name)),
                             new_app_info.project_name,
                             static_cast<int>(sizeof(new_app_info.version)),
                             new_app_info.version,
                             current_app->project_name);
                    http->Close();
                    return false;
                }
                ESP_LOGI(TAG, "Current version: %s, New version: %s",
                         current_app->version, new_app_info.version);

                esp_err_t begin_err = esp_ota_begin(update_partition, OTA_WITH_SEQUENTIAL_WRITES, &update_handle);
                if (begin_err != ESP_OK) {
                    esp_ota_abort(update_handle);
                    ESP_LOGE(TAG, "Failed to begin OTA: %s", esp_err_to_name(begin_err));
                    return false;
                }

                image_header_checked = true;
                auto err = esp_ota_write(update_handle, pending_buf, pending_len);
                pending_len = 0;
                if (err != ESP_OK) {
                    ESP_LOGE(TAG, "Failed to write OTA header data: %s", esp_err_to_name(err));
                    esp_ota_abort(update_handle);
                    return false;
                }
                continue;
            }
            continue;
        }

        auto err = esp_ota_write(update_handle, buffer, ret);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to write OTA data: %s", esp_err_to_name(err));
            esp_ota_abort(update_handle);
            return false;
        }
    }
    http->Close();

    if (!image_header_checked) {
        ESP_LOGE(TAG, "Firmware image header is incomplete");
        return false;
    }

    esp_err_t err = esp_ota_end(update_handle);
    if (err != ESP_OK) {
        if (err == ESP_ERR_OTA_VALIDATE_FAILED) {
            ESP_LOGE(TAG, "Image validation failed, image is corrupted");
        } else {
            ESP_LOGE(TAG, "Failed to end OTA: %s", esp_err_to_name(err));
        }
        return false;
    }

    err = esp_ota_set_boot_partition(update_partition);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to set boot partition: %s", esp_err_to_name(err));
        return false;
    }

    ESP_LOGI(TAG, "Firmware upgrade successful");
    return true;
}

bool Ota::StartUpgrade(OtaProgressCallback callback) {
    upgrade_callback_ = std::move(callback);
    return Upgrade(firmware_url_);
}

bool Ota::StartUpgradeFromUrl(const std::string& url, OtaProgressCallback callback) {
    upgrade_callback_ = std::move(callback);
    return Upgrade(url);
}

std::vector<int> Ota::ParseVersion(const std::string& version) {
    std::vector<int> versionNumbers;
    std::stringstream ss(version);
    std::string segment;
    
    while (std::getline(ss, segment, '.')) {
        // 用 strtol 并校验整段；非数字/空段直接返回空列表，
        // 避免 std::stoi 抛异常导致 abort。
        if (segment.empty()) {
            ESP_LOGW(TAG, "Invalid empty version segment in '%s'", version.c_str());
            return {};
        }
        errno = 0;
        char* end = nullptr;
        const long value = strtol(segment.c_str(), &end, 10);
        if (errno != 0 || end == segment.c_str() || *end != '\0' ||
            value < 0 || value > INT_MAX) {
            ESP_LOGW(TAG, "Invalid version segment '%s' in '%s'",
                     segment.c_str(), version.c_str());
            return {};
        }
        versionNumbers.push_back(static_cast<int>(value));
    }
    
    return versionNumbers;
}

bool Ota::IsNewVersionAvailable(const std::string& currentVersion, const std::string& newVersion) {
    std::vector<int> current = ParseVersion(currentVersion);
    std::vector<int> newer = ParseVersion(newVersion);
    
    for (size_t i = 0; i < std::min(current.size(), newer.size()); ++i) {
        if (newer[i] > current[i]) {
            return true;
        } else if (newer[i] < current[i]) {
            return false;
        }
    }
    
    return newer.size() > current.size();
}

std::string Ota::GetActivationPayload() {
    if (!has_serial_number_) {
        return "{}";
    }

    std::string hmac_hex;
#ifdef SOC_HMAC_SUPPORTED
    uint8_t hmac_result[32]; // SHA-256 输出为32字节
    
    // 使用Key0计算HMAC
    esp_err_t ret = esp_hmac_calculate(HMAC_KEY0, (uint8_t*)activation_challenge_.data(), activation_challenge_.size(), hmac_result);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "HMAC calculation failed: %s", esp_err_to_name(ret));
        return "{}";
    }

    for (size_t i = 0; i < sizeof(hmac_result); i++) {
        char buffer[3];
        sprintf(buffer, "%02x", hmac_result[i]);
        hmac_hex += buffer;
    }
#endif

    cJSON *payload = cJSON_CreateObject();
    cJSON_AddStringToObject(payload, "algorithm", "hmac-sha256");
    cJSON_AddStringToObject(payload, "serial_number", serial_number_.c_str());
    cJSON_AddStringToObject(payload, "challenge", activation_challenge_.c_str());
    cJSON_AddStringToObject(payload, "hmac", hmac_hex.c_str());
    auto json_str = cJSON_PrintUnformatted(payload);
    std::string json(json_str);
    cJSON_free(json_str);
    cJSON_Delete(payload);

    ESP_LOGI(TAG, "Activation payload: %s", json.c_str());
    return json;
}

esp_err_t Ota::Activate() {
    if (!has_activation_challenge_) {
        ESP_LOGW(TAG, "No activation challenge found");
        return ESP_FAIL;
    }

    std::string url = GetCheckVersionUrl();
    if (url.back() != '/') {
        url += "/activate";
    } else {
        url += "activate";
    }

    auto http = SetupHttp();
    if (!http) {
        ESP_LOGE(TAG, "Network interface is not ready, cannot activate");
        return ESP_ERR_INVALID_STATE;
    }

    std::string data = GetActivationPayload();
    http->SetContent(std::move(data));

    if (!http->Open("POST", url)) {
        ESP_LOGE(TAG, "Failed to open HTTP connection");
        return ESP_FAIL;
    }
    
    auto status_code = http->GetStatusCode();
    if (status_code == 202) {
        return ESP_ERR_TIMEOUT;
    }
    if (status_code != 200) {
        ESP_LOGE(TAG, "Failed to activate, code: %d, body: %s", status_code, http->ReadAll().c_str());
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Activation successful");
    return ESP_OK;
}
