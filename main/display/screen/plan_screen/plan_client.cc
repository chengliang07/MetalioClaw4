#include "plan_client.h"

#include <atomic>
#include <ctime>
#include <mutex>
#include <string>

#include "utils/api_gate.h"
#include "api_endpoints.h"
#include "board.h"
#include "cJSON.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "http.h"
#include "settings.h"
#include "system_info.h"

namespace {

constexpr const char* TAG = "PlanClient";
constexpr const char* kSettingsNs = "podcast";
constexpr const char* kKeyDeviceToken = "device_token";
constexpr const char* kApiBase = "https://www.yi-edu.com";
constexpr int kHttpTimeoutMs = 20000;
constexpr int kUploadTimeoutMs = 120000;
// 长上传等待响应时按小片轮询，便于用户取消/离页后尽快退出。
constexpr int kUploadPollMs = 1000;
// 普通请求等待全局 HTTP 闸门的上限（原实现无限等待，可能被别的长请求拖死）。
constexpr int kGateWaitMs = 10000;
// 上传等待 plan 内部在途请求/上一条上传收尾的上限（期间可被取消打断）。
constexpr int kUploadGateWaitMs = 15000;

std::mutex s_http_mutex;
// 计划自己的上传闸门：长上传不再占用全局 api_gate，避免其他页面 HTTP 被 120s 阻塞。
std::mutex s_upload_mutex;
std::atomic<uint32_t> s_upload_seq{0};
std::atomic<uint32_t> s_upload_cancel_epoch{0};

int64_t NowMs() {
    return esp_timer_get_time() / 1000;
}

// token == 0 表示不可取消（供 MCP 等外部调用方使用）。
bool IsCancelled(uint32_t token) {
    return token != 0 &&
           s_upload_cancel_epoch.load(std::memory_order_acquire) >= token;
}

struct GateGuard {
    bool hold_shared = false;
    bool hold_upload = false;
    ~GateGuard() {
        if (hold_upload) {
            s_upload_mutex.unlock();
        }
        if (hold_shared) {
            api_gate::Mutex().unlock();
        }
    }
};

// 带超时/可取消的闸门获取：
//   - 上传：用计划自己的上传锁，try_lock 轮询，可被 CancelRequests 打断；
//   - 普通请求：用全局 api_gate，最多等 kGateWaitMs，拿不到直接报“网络忙”。
bool AcquireGate(bool upload, uint32_t token, GateGuard& guard,
                 std::string& error) {
    std::mutex* mutex = upload ? &s_upload_mutex : &api_gate::Mutex();
    const int64_t deadline = NowMs() + (upload ? kUploadGateWaitMs : kGateWaitMs);
    while (!mutex->try_lock()) {
        if (IsCancelled(token)) {
            error = "已取消";
            return false;
        }
        if (NowMs() >= deadline) {
            error = upload ? "计划正在同步，请稍后再试"
                           : "网络忙，请稍后再试";
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (IsCancelled(token)) {
        mutex->unlock();
        error = "已取消";
        return false;
    }
    if (upload) {
        guard.hold_upload = true;
    } else {
        guard.hold_shared = true;
    }
    return true;
}

// 带超时/可取消地拿一把普通互斥锁（用于 plan 内部请求串行锁）。
bool AcquireMutex(std::unique_lock<std::mutex>& lock, int wait_ms,
                  uint32_t token, const char* busy_error, std::string& error) {
    const int64_t deadline = NowMs() + wait_ms;
    while (!lock.try_lock()) {
        if (IsCancelled(token)) {
            error = "已取消";
            return false;
        }
        if (NowMs() >= deadline) {
            error = busy_error;
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (IsCancelled(token)) {
        lock.unlock();
        error = "已取消";
        return false;
    }
    return true;
}

std::string FriendlyError(const char* code, int status) {
    const std::string value = code != nullptr ? code : "";
    if (value == "invalid_audio") {
        return "录音格式不支持，再讲一次";
    }
    if (value == "device_unauthorized") {
        return "设备未授权，请联系老师";
    }
    if (value == "task_not_found") {
        return "这条计划已经不存在";
    }
    if (!value.empty() && value.compare(0, 7, "http://") != 0 &&
        value.compare(0, 8, "https://") != 0) {
        return value;
    }
    if (status == 401 || status == 403) {
        return "设备未授权，请联系老师";
    }
    if (status == 404) {
        return "计划服务还没开通，稍后再试";
    }
    if (status >= 500) {
        return "计划服务暂时不可用，稍后再试";
    }
    return "计划服务返回 HTTP " + std::to_string(status);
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
                 const std::string& token, const char* content_type,
                 std::string content, std::string& body, int& status,
                 std::string& error, int timeout_ms = kHttpTimeoutMs,
                 bool upload = false, uint32_t cancel_token = 0) {
    std::unique_lock<std::mutex> lock(s_http_mutex, std::defer_lock);
    if (!AcquireMutex(lock, upload ? kUploadGateWaitMs : kGateWaitMs,
                      cancel_token,
                      upload ? "计划正在同步，请稍后再试"
                             : "网络忙，请稍后再试",
                      error)) {
        return false;
    }
    auto network = Board::GetInstance().GetNetwork();
    if (network == nullptr) {
        error = "网络未连接";
        return false;
    }
    GateGuard gate;
    if (!AcquireGate(upload, cancel_token, gate, error)) {
        return false;
    }
    auto http = network->CreateHttp(0);
    if (http == nullptr) {
        error = "创建网络请求失败";
        return false;
    }

    const std::string url = std::string(kApiBase) + path;
    // 带取消 token 的请求（含长上传）用小片超时轮询响应，便于尽快取消；
    // 不传 token 的普通请求保持原来的整段超时与阻塞读。
    const bool polled = upload || cancel_token != 0;
    http->SetTimeout(polled ? kUploadPollMs : timeout_ms);
    http->SetHeader("Accept", "application/json");
    http->SetHeader("User-Agent", SystemInfo::GetUserAgent());
    http->SetHeader("Connection", "close");
    http->SetHeader("Authorization", "Bearer " + token);
    if (content_type != nullptr) {
        http->SetHeader("Content-Type", content_type);
    }
    if (!content.empty()) {
        http->SetContent(std::move(content));
    }
    if (IsCancelled(cancel_token)) {
        error = "已取消";
        return false;
    }
    const int64_t deadline_ms = NowMs() + timeout_ms;
    if (!http->Open(method, url)) {
        error = IsCancelled(cancel_token) ? "已取消" : "连接计划服务失败";
        return false;
    }

    const char* timeout_error =
        upload ? "上传超时，请稍后再试" : "请求超时，请稍后再试";
    if (polled) {
        // 响应头 + 响应体均按 kUploadPollMs 分片等待，每片之间检查取消与总超时。
        // 说明：Open()（建连+TLS+发送）本身不可中断，但之后的长等待可尽快退出。
        status = -1;
        for (;;) {
            if (IsCancelled(cancel_token)) {
                http->Close();
                error = "已取消";
                return false;
            }
            if (NowMs() >= deadline_ms) {
                http->Close();
                error = timeout_error;
                return false;
            }
            const int64_t started = NowMs();
            status = http->GetStatusCode();
            if (status >= 0) {
                break;
            }
            // 没等满一个轮询片就返回 -1，说明不是超时而是连接/解析错误。
            if (NowMs() - started < kUploadPollMs / 2) {
                http->Close();
                error = "读取计划服务响应失败";
                return false;
            }
        }
        body.clear();
        char chunk[2048];
        for (;;) {
            if (IsCancelled(cancel_token)) {
                http->Close();
                error = "已取消";
                return false;
            }
            if (NowMs() >= deadline_ms) {
                http->Close();
                error = timeout_error;
                return false;
            }
            const int64_t started = NowMs();
            const int read = http->Read(chunk, sizeof(chunk));
            if (read > 0) {
                body.append(chunk, static_cast<size_t>(read));
                if (body.size() > 256 * 1024) {
                    break;
                }
                continue;
            }
            if (read == 0) {
                break;
            }
            if (NowMs() - started < kUploadPollMs / 2) {
                http->Close();
                error = "读取计划服务响应失败";
                return false;
            }
        }
        http->Close();
    } else {
        status = http->GetStatusCode();
        body.clear();
        char chunk[2048];
        while (true) {
            const int read = http->Read(chunk, sizeof(chunk));
            if (read < 0) {
                http->Close();
                error = "读取计划服务响应失败";
                return false;
            }
            if (read == 0) {
                break;
            }
            body.append(chunk, static_cast<size_t>(read));
            if (body.size() > 256 * 1024) {
                break;
            }
        }
        http->Close();
    }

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

void ParseTask(const cJSON* item, std::vector<PlanTask>& out) {
    if (!cJSON_IsObject(item)) {
        return;
    }
    PlanTask task;
    task.id = JsonString(item, "id");
    task.text = JsonString(item, "text");
    if (task.text.empty()) {
        task.text = JsonString(item, "title");
    }
    task.date = JsonString(item, "date");
    task.period = JsonString(item, "period");
    task.done = JsonBool(item, "done", false);
    if (task.text.empty()) {
        return;
    }
    out.push_back(std::move(task));
}

void ParseTaskList(const std::string& body, std::vector<PlanTask>& out) {
    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr) {
        return;
    }
    const cJSON* list = cJSON_GetObjectItem(root, "tasks");
    if (!cJSON_IsArray(list)) {
        list = cJSON_GetObjectItem(root, "data");
    }
    if (cJSON_IsArray(list)) {
        const int count = cJSON_GetArraySize(list);
        for (int i = 0; i < count; ++i) {
            ParseTask(cJSON_GetArrayItem(list, i), out);
        }
    }
    cJSON_Delete(root);
}

}  // namespace

bool PlanClient::Recognize(std::string wav, std::string& text,
                           std::string& error) {
    text.clear();
    error.clear();
    if (wav.empty()) {
        error = "没有可识别的录音";
        return false;
    }
    std::string token;
    if (!LoadDeviceToken(token, error)) {
        return false;
    }
    std::string body;
    int status = 0;
    // 识别超时单独设 30s：接口没上线时不要让学生干等两分钟
    if (!HttpRequest("POST", "/api/device/v1/asr", token, "audio/wav",
                     std::move(wav), body, status, error, 30000, true)) {
        ESP_LOGW(TAG, "asr failed: %s", error.c_str());
        if (error.find("连接") != std::string::npos) {
            error = "识别服务连不上（可能还没开通）";
        }
        return false;
    }
    ESP_LOGI(TAG, "POST /asr -> %d: %.160s", status, body.c_str());
    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr) {
        error = "识别结果格式错误";
        return false;
    }
    const cJSON* code = cJSON_GetObjectItem(root, "code");
    if (cJSON_IsNumber(code) && code->valueint != 0) {
        const char* msg = JsonString(root, "msg");
        error = (msg != nullptr && msg[0] != '\0') ? msg : "识别失败";
        cJSON_Delete(root);
        return false;
    }
    const char* result = JsonString(root, "text");
    if (result == nullptr || result[0] == '\0') {
        result = JsonString(root, "result");
    }
    if (result != nullptr) {
        text = result;
    }
    cJSON_Delete(root);
    if (text.empty()) {
        error = "没听清，再说一次";
        return false;
    }
    return true;
}

std::string PlanClient::Today() {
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

bool PlanClient::Fetch(const std::string& period, const std::string& date,
                       std::vector<PlanTask>& tasks, std::string& error,
                       uint32_t cancel_token) {
    error.clear();
    std::string token;
    if (!LoadDeviceToken(token, error)) {
        return false;
    }
    std::string path = "/api/device/v1/plan/tasks?period=" +
                       UrlEncode(period.empty() ? "day" : period);
    if (!date.empty()) {
        path += "&date=" + UrlEncode(date);
    }
    std::string body;
    int status = 0;
    if (!HttpRequest("GET", path, token, nullptr, "", body, status, error,
                     kHttpTimeoutMs, false, cancel_token)) {
        ESP_LOGW(TAG, "fetch failed: %s", error.c_str());
        return false;
    }
    tasks.clear();
    ParseTaskList(body, tasks);
    return true;
}

bool PlanClient::Ingest(const std::string& period, const std::string& date,
                        std::string wav, std::vector<PlanTask>& out,
                        std::string& error, uint32_t cancel_token) {
    error.clear();
    if (wav.empty()) {
        error = "没有可上传的录音";
        return false;
    }
    std::string token;
    if (!LoadDeviceToken(token, error)) {
        return false;
    }
    std::string path = "/api/device/v1/plan/ingest?period=" +
                       UrlEncode(period.empty() ? "day" : period);
    if (!date.empty()) {
        path += "&date=" + UrlEncode(date);
    }
    std::string body;
    int status = 0;
    const size_t wav_bytes = wav.size();
    if (!HttpRequest("POST", path, token, "audio/wav",
                     std::move(wav), body, status, error, kUploadTimeoutMs,
                     true, cancel_token)) {
        ESP_LOGW(TAG, "ingest failed (%u bytes): %s",
                 static_cast<unsigned>(wav_bytes), error.c_str());
        return false;
    }
    ESP_LOGI(TAG, "POST %s (%u bytes) -> %d: %.200s", path.c_str(),
             static_cast<unsigned>(wav_bytes), status, body.c_str());
    out.clear();
    ParseTaskList(body, out);
    return true;
}

bool PlanClient::AddTasks(const std::vector<std::string>& texts,
                          std::string& error, uint32_t cancel_token) {
    error.clear();
    if (texts.empty()) {
        error = "没有可添加的计划";
        return false;
    }
    std::string token;
    if (!LoadDeviceToken(token, error)) {
        return false;
    }
    cJSON* payload = cJSON_CreateObject();
    cJSON_AddStringToObject(payload, "date", Today().c_str());
    cJSON_AddStringToObject(payload, "period", "day");
    cJSON* list = cJSON_AddArrayToObject(payload, "texts");
    for (const auto& text : texts) {
        cJSON_AddItemToArray(list, cJSON_CreateString(text.c_str()));
    }
    char* raw = cJSON_PrintUnformatted(payload);
    std::string content = raw != nullptr ? raw : "{}";
    cJSON_free(raw);
    cJSON_Delete(payload);

    std::string body;
    int status = 0;
    if (!HttpRequest("POST", "/api/device/v1/plan/tasks", token,
                     "application/json", std::move(content), body, status,
                     error, kUploadTimeoutMs, true, cancel_token)) {
        ESP_LOGW(TAG, "add tasks failed: %s", error.c_str());
        return false;
    }
    ESP_LOGI(TAG, "POST /plan/tasks (%u items) -> %d: %.200s",
             static_cast<unsigned>(texts.size()), status, body.c_str());
    return true;
}

bool PlanClient::UpdateText(const std::string& id, const std::string& text,
                            std::string& error, uint32_t cancel_token) {
    error.clear();
    if (id.empty() || text.empty()) {
        error = "没有要修改的内容";
        return false;
    }
    std::string token;
    if (!LoadDeviceToken(token, error)) {
        return false;
    }
    cJSON* payload = cJSON_CreateObject();
    cJSON_AddStringToObject(payload, "text", text.c_str());
    char* raw = cJSON_PrintUnformatted(payload);
    std::string content = raw != nullptr ? raw : "{}";
    cJSON_free(raw);
    cJSON_Delete(payload);

    std::string body;
    int status = 0;
    const std::string path = "/api/device/v1/plan/tasks/" + UrlEncode(id);
    return HttpRequest("PATCH", path, token, "application/json",
                       std::move(content), body, status, error,
                       kHttpTimeoutMs, false, cancel_token);
}

bool PlanClient::SetDone(const std::string& id, bool done,
                         std::string& error, uint32_t cancel_token) {
    error.clear();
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

    std::string body;
    int status = 0;
    const std::string path =
        "/api/device/v1/plan/tasks/" + UrlEncode(id) + "/check";
    return HttpRequest("POST", path, token, "application/json",
                       std::move(content), body, status, error,
                       kHttpTimeoutMs, false, cancel_token);
}

bool PlanClient::Remove(const std::string& id, std::string& error,
                        uint32_t cancel_token) {
    error.clear();
    std::string token;
    if (!LoadDeviceToken(token, error)) {
        return false;
    }
    std::string body;
    int status = 0;
    const std::string path =
        "/api/device/v1/plan/tasks/" + UrlEncode(id);
    return HttpRequest("DELETE", path, token, nullptr, "", body, status,
                       error, kHttpTimeoutMs, false, cancel_token);
}

bool PlanClient::EditWithVoice(const std::string& id, std::string wav,
                               PlanTask& out, std::string& error,
                               uint32_t cancel_token) {
    error.clear();
    if (wav.empty()) {
        error = "没有可上传的录音";
        return false;
    }
    std::string token;
    if (!LoadDeviceToken(token, error)) {
        return false;
    }
    std::string body;
    int status = 0;
    const std::string path =
        "/api/device/v1/plan/tasks/" + UrlEncode(id) + "/edit";
    if (!HttpRequest("POST", path, token, "audio/wav", std::move(wav), body,
                     status, error, kUploadTimeoutMs, true, cancel_token)) {
        ESP_LOGW(TAG, "edit failed: %s", error.c_str());
        return false;
    }
    ESP_LOGI(TAG, "POST %s -> %d: %.200s", path.c_str(), status, body.c_str());
    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr) {
        error = "改写结果格式错误";
        return false;
    }
    const cJSON* task = cJSON_GetObjectItem(root, "task");
    const cJSON* source = cJSON_IsObject(task) ? task : root;
    std::vector<PlanTask> parsed;
    ParseTask(source, parsed);
    cJSON_Delete(root);
    if (parsed.empty()) {
        error = "改写结果缺少任务";
        return false;
    }
    out = parsed.front();
    return true;
}

uint32_t PlanClient::BeginRequest() {
    return s_upload_seq.fetch_add(1, std::memory_order_acq_rel) + 1;
}

void PlanClient::CancelRequests() {
    // 让所有已发出的 token（<= 当前 seq）全部失效；之后新申请的 token 不受影响。
    const uint32_t seq = s_upload_seq.load(std::memory_order_acquire);
    s_upload_cancel_epoch.store(seq, std::memory_order_release);
}
