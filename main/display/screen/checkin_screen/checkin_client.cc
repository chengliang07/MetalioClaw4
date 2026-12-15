#include "checkin_client.h"

#include <ctime>
#include <mutex>
#include <string>

#include "utils/device_api_client.h"
#include "cJSON.h"
#include "esp_log.h"

namespace {

constexpr const char* TAG = "CheckinClient";
constexpr int kHttpTimeoutMs = 8000;
constexpr size_t kMaxResponseBytes = 128 * 1024;

std::mutex s_http_mutex;

// 业务码 → 中文（后端未带中文 error 时兜底；后端中文 error 优先）。
const device_api::CodeText kErrorCodes[] = {
    {"device_unauthorized", "设备未授权，请联系老师"},
    {"task_not_found", "这条打卡已经不存在，刷新看看"},
    {"invalid_request", "请求参数有误，稍后重试"},
};
const device_api::ErrorPolicy kErrorPolicy = {
    kErrorCodes,
    sizeof(kErrorCodes) / sizeof(kErrorCodes[0]),
    "打卡服务还没开通，稍后再试",
    nullptr,
};

bool HttpRequest(const char* method, const std::string& path,
                 const std::string& token, const char* content_type,
                 std::string content, std::string& body, int& status,
                 std::string& error) {
    device_api::ApiRequest request;
    request.method = method;
    request.url = std::string(device_api::kDefaultApiBase) + path;
    request.token = token;
    request.content = std::move(content);
    request.content_type = content_type;
    request.timeout_ms = kHttpTimeoutMs;
    request.max_body_bytes = kMaxResponseBytes;
    request.mutex = &s_http_mutex;
    request.gate = device_api::ApiRequest::Gate::kBlocking;
    request.service = "打卡";
    request.policy = &kErrorPolicy;

    device_api::ApiResponse response;
    const bool ok = device_api::Call(request, response);
    status = response.status;
    body = std::move(response.body);
    error = std::move(response.error);
    return ok;
}

void ParseTask(const cJSON* item, std::vector<CheckinTask>& out) {
    if (!cJSON_IsObject(item)) {
        return;
    }
    CheckinTask task;
    task.id = device_api::JsonString(item, "id");
    task.text = device_api::JsonString(item, "text");
    if (task.text.empty()) {
        task.text = device_api::JsonString(item, "title");
    }
    task.done = device_api::JsonBool(item, "done");
    task.done_at = device_api::JsonString(item, "done_at");
    if (task.id.empty() || task.text.empty()) {
        return;
    }
    out.push_back(std::move(task));
}

void ParsePeriod(const cJSON* root, CheckinPeriod& period) {
    const cJSON* item = cJSON_GetObjectItem(root, "period");
    if (!cJSON_IsObject(item)) {
        period.valid = false;
        return;
    }
    period.start = device_api::JsonString(item, "start");
    period.end = device_api::JsonString(item, "end");
    period.label = device_api::JsonString(item, "label");
    period.valid = !period.label.empty() || !period.start.empty();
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

bool CheckinClient::Fetch(const std::string& date,
                          std::vector<CheckinTask>& tasks,
                          CheckinPeriod& period, std::string& error) {
    error.clear();
    std::string token;
    if (!device_api::LoadDeviceToken(token, error)) {
        return false;
    }
    std::string path = "/api/device/v1/checkin/tasks";
    if (!date.empty()) {
        path += "?date=" + device_api::UrlEncode(date);
    }
    std::string body;
    int status = 0;
    if (!HttpRequest("GET", path, token, nullptr, "", body, status, error)) {
        ESP_LOGW(TAG, "fetch failed: %s", error.c_str());
        return false;
    }
    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr) {
        error = "打卡数据格式错误";
        return false;
    }
    tasks.clear();
    period = CheckinPeriod{};
    ParsePeriod(root, period);
    const cJSON* list = cJSON_GetObjectItem(root, "tasks");
    if (!cJSON_IsArray(list)) {
        list = cJSON_GetObjectItem(root, "data");
    }
    if (cJSON_IsArray(list)) {
        const int count = cJSON_GetArraySize(list);
        for (int i = 0; i < count; ++i) {
            ParseTask(cJSON_GetArrayItem(list, i), tasks);
        }
    }
    cJSON_Delete(root);
    ESP_LOGI(TAG, "fetched %u checkin tasks",
             static_cast<unsigned>(tasks.size()));
    return true;
}

bool CheckinClient::SetDone(const std::string& id, bool done,
                            std::string& error) {
    error.clear();
    std::string token;
    if (!device_api::LoadDeviceToken(token, error)) {
        return false;
    }
    cJSON* payload = cJSON_CreateObject();
    cJSON_AddBoolToObject(payload, "done", done);
    char* raw = cJSON_PrintUnformatted(payload);
    std::string content = raw != nullptr ? raw : "{}";
    cJSON_free(raw);
    cJSON_Delete(payload);

    std::string body;
    int status = 0;
    const std::string path =
        "/api/device/v1/checkin/tasks/" + device_api::UrlEncode(id) + "/check";
    return HttpRequest("POST", path, token, "application/json",
                       std::move(content), body, status, error);
}
