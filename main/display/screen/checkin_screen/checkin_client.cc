#include "checkin_client.h"

#include <cstring>
#include <ctime>
#include <mutex>
#include <string>

#include "utils/api_gate.h"
#include "board.h"
#include "cJSON.h"
#include "esp_log.h"
#include "http.h"
#include "settings.h"
#include "system_info.h"

namespace {

constexpr const char* TAG = "CheckinClient";
constexpr const char* kSettingsNs = "podcast";
constexpr const char* kKeyDeviceToken = "device_token";
constexpr const char* kApiBase = "https://www.yi-edu.com";
constexpr int kHttpTimeoutMs = 15000;

std::mutex s_http_mutex;

std::string FriendlyError(const char* code, int status) {
    const std::string value = code != nullptr ? code : "";
    if (value == "device_unauthorized") {
        return "设备未授权，请联系老师";
    }
    if (value == "task_not_found") {
        return "这条打卡已经不存在";
    }
    if (!value.empty() && value.compare(0, 7, "http://") != 0 &&
        value.compare(0, 8, "https://") != 0) {
        return value;
    }
    if (status == 401 || status == 403) {
        return "设备未授权，请联系老师";
    }
    if (status == 404) {
        return "打卡服务还没开通，稍后再试";
    }
    if (status >= 500) {
        return "打卡服务暂时不可用，稍后再试";
    }
    return "打卡服务返回 HTTP " + std::to_string(status);
}

const char* JsonString(const cJSON* object, const char* key) {
    const cJSON* item = cJSON_GetObjectItem(object, key);
    return cJSON_IsString(item) ? item->valuestring : "";
}

bool JsonBool(const cJSON* object, const char* key, bool fallback = false) {
    const cJSON* item = cJSON_GetObjectItem(object, key);
    if (cJSON_IsBool(item)) {
        return cJSON_IsTrue(item);
    }
    if (cJSON_IsNumber(item)) {
        return item->valueint != 0;
    }
    return fallback;
}

bool LoadDeviceToken(std::string& token, std::string& error) {
    Settings settings(kSettingsNs, false);
    token = settings.GetString(kKeyDeviceToken, CONFIG_PODCAST_DEVICE_TOKEN);
    if (token.empty()) {
        error = "设备未绑定\n请联系管理员配置";
        return false;
    }
    return true;
}

std::string UrlEncode(const std::string& raw) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(raw.size() * 3);
    for (unsigned char ch : raw) {
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
            (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.' ||
            ch == '~') {
            out.push_back(static_cast<char>(ch));
        } else {
            out.push_back('%');
            out.push_back(kHex[ch >> 4]);
            out.push_back(kHex[ch & 0x0F]);
        }
    }
    return out;
}

bool HttpRequest(const char* method, const std::string& path,
                 const std::string& token, std::string content,
                 std::string& body, int& status, std::string& error) {
    std::lock_guard<std::mutex> lock(s_http_mutex);
    auto network = Board::GetInstance().GetNetwork();
    if (network == nullptr) {
        error = "网络未连接";
        return false;
    }
    // 与英语/宠物/播客共用同一条 TLS 闸，避免并发握手打爆内存。
    std::lock_guard<std::mutex> gate(api_gate::Mutex());
    auto http = network->CreateHttp(0);
    if (http == nullptr) {
        error = "创建网络请求失败";
        return false;
    }

    const std::string url = std::string(kApiBase) + path;
    http->SetTimeout(kHttpTimeoutMs);
    http->SetHeader("Accept", "application/json");
    // Cloudflare 会 403 掉没有 User-Agent 的请求。
    http->SetHeader("User-Agent", SystemInfo::GetUserAgent());
    http->SetHeader("Connection", "close");
    http->SetHeader("Authorization", "Bearer " + token);
    if (!content.empty()) {
        http->SetHeader("Content-Type", "application/json");
        http->SetContent(std::move(content));
    }
    if (!http->Open(method, url)) {
        error = "连接打卡服务失败";
        return false;
    }

    status = http->GetStatusCode();
    // ReadAll() 对超过 8KB 的 chunked 响应会死锁，这里流式读。
    body.clear();
    char chunk[2048];
    while (true) {
        const int read = http->Read(chunk, sizeof(chunk));
        if (read < 0) {
            http->Close();
            error = "读取打卡服务响应失败";
            return false;
        }
        if (read == 0) {
            break;
        }
        body.append(chunk, static_cast<size_t>(read));
        if (body.size() > 512 * 1024) {
            break;
        }
    }
    http->Close();

    if (status >= 200 && status < 300) {
        return true;
    }
    cJSON* root = cJSON_Parse(body.c_str());
    const char* detail = nullptr;
    if (root != nullptr) {
        detail = JsonString(root, "error");
    }
    error = FriendlyError(detail, status);
    if (root != nullptr) {
        cJSON_Delete(root);
    }
    return false;
}

void ParseTask(const cJSON* item, std::vector<CheckinTask>& out) {
    if (!cJSON_IsObject(item)) {
        return;
    }
    CheckinTask task;
    task.id = JsonString(item, "id");
    task.title = JsonString(item, "title");
    if (task.title.empty()) {
        task.title = JsonString(item, "name");
    }
    task.module = JsonString(item, "module");
    if (task.module.empty()) {
        task.module = JsonString(item, "module_id");
    }
    task.date = JsonString(item, "date");
    if (task.date.empty()) {
        task.date = JsonString(item, "due_date");
    }
    task.done = JsonBool(item, "done", JsonBool(item, "completed", false));
    if (task.id.empty() || task.title.empty()) {
        return;
    }
    out.push_back(std::move(task));
}

bool ParseTasks(const std::string& body, std::vector<CheckinTask>& tasks) {
    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr) {
        return false;
    }
    const cJSON* list = cJSON_GetObjectItem(root, "tasks");
    if (!cJSON_IsArray(list)) {
        list = cJSON_GetObjectItem(root, "data");
    }
    if (cJSON_IsArray(list)) {
        const int count = cJSON_GetArraySize(list);
        for (int i = 0; i < count; ++i) {
            ParseTask(cJSON_GetArrayItem(list, i), tasks);
        }
    } else if (cJSON_IsArray(root)) {
        const int count = cJSON_GetArraySize(root);
        for (int i = 0; i < count; ++i) {
            ParseTask(cJSON_GetArrayItem(root, i), tasks);
        }
    }
    cJSON_Delete(root);
    return true;
}

}  // namespace

std::string CheckinClient::Today() {
    const time_t now = time(nullptr);
    struct tm tm_info = {};
    if (localtime_r(&now, &tm_info) == nullptr ||
        tm_info.tm_year < 2025 - 1900) {
        return std::string();
    }
    char buf[16];
    strftime(buf, sizeof(buf), "%Y-%m-%d", &tm_info);
    return std::string(buf);
}

bool CheckinClient::Fetch(std::string& date, std::vector<CheckinTask>& tasks,
                          std::string& error) {
    error.clear();
    std::string token;
    if (!LoadDeviceToken(token, error)) {
        return false;
    }
    if (date.empty()) {
        date = Today();
    }
    std::string path = "/api/device/v1/checkin/tasks";
    if (!date.empty()) {
        path += "?date=" + UrlEncode(date);
    }

    std::string body;
    int status = 0;
    if (!HttpRequest("GET", path, token, "", body, status, error)) {
        ESP_LOGW(TAG, "fetch failed: %s", error.c_str());
        return false;
    }
    tasks.clear();
    if (!ParseTasks(body, tasks)) {
        error = "打卡数据格式错误";
        return false;
    }
    ESP_LOGI(TAG, "fetched %u tasks", static_cast<unsigned>(tasks.size()));
    return true;
}

bool CheckinClient::SetDone(const std::string& id, bool done,
                            std::string& error) {
    error.clear();
    if (id.empty()) {
        error = "任务缺少 id";
        return false;
    }
    std::string token;
    if (!LoadDeviceToken(token, error)) {
        return false;
    }

    cJSON* payload = cJSON_CreateObject();
    cJSON_AddBoolToObject(payload, "done", done);
    char* raw = cJSON_PrintUnformatted(payload);
    std::string content = raw != nullptr ? raw : "{}";
    cJSON_free(raw);
    cJSON_Delete(payload);

    const std::string path =
        "/api/device/v1/checkin/tasks/" + UrlEncode(id) + "/check";
    std::string body;
    int status = 0;
    if (!HttpRequest("POST", path, token, content, body, status, error)) {
        ESP_LOGW(TAG, "check failed: %s", error.c_str());
        return false;
    }
    return true;
}
