#include "plan_client.h"

#include <atomic>
#include <ctime>
#include <mutex>
#include <string>

#include "utils/api_gate.h"
#include "utils/device_api_client.h"
#include "board.h"
#include "cJSON.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace {

constexpr const char* TAG = "PlanClient";
constexpr int kHttpTimeoutMs = 20000;
constexpr int kUploadTimeoutMs = 120000;
// 长上传等待响应时按小片轮询，便于用户取消/离页后尽快退出。
constexpr int kUploadPollMs = 1000;
// 普通请求等待全局 HTTP 闸门的上限（原实现无限等待，可能被别的长请求拖死）。
constexpr int kGateWaitMs = 10000;
// 上传等待 plan 内部在途请求/上一条上传收尾的上限（期间可被取消打断）。
constexpr int kUploadGateWaitMs = 15000;
constexpr size_t kMaxResponseBytes = 256 * 1024;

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

// 给公共 HTTP 层的取消回调（token == 0 时恒为 false，与旧 IsCancelled 一致）。
bool IsCancelledCallback(void* ctx) {
    return IsCancelled(*static_cast<uint32_t*>(ctx));
}

// 业务码 → 中文（后端未带中文 error 时兜底；后端中文 error 优先）。
const device_api::CodeText kErrorCodes[] = {
    {"invalid_audio", "录音格式不支持，再讲一次"},
    {"device_unauthorized", "设备未授权，请联系老师"},
    {"task_not_found", "这条计划已经不存在"},
};
const device_api::ErrorPolicy kErrorPolicy = {
    kErrorCodes,
    sizeof(kErrorCodes) / sizeof(kErrorCodes[0]),
    "计划服务还没开通，稍后再试",
    nullptr,
};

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

bool HttpRequest(const char* method, const std::string& path,
                 const std::string& token, const char* content_type,
                 std::string content, std::string& body, int& status,
                 std::string& error, int timeout_ms = kHttpTimeoutMs,
                 bool upload = false, uint32_t cancel_token = 0) {
    // 批次2 的独立上传闸门 / 取消令牌 / 分片等待保持不变：
    //   1) 先拿 plan 内部串行锁（可取消、限时）；
    //   2) 上传走 plan 自己的 s_upload_mutex（不占全局 api_gate），
    //      普通请求限时等全局 api_gate；
    //   3) 传输交给公共层：带取消 token 或上传时按 1s 分片轮询（可取消 + 总超时），
    //      其余保持原来的阻塞读与整段超时。
    std::unique_lock<std::mutex> lock(s_http_mutex, std::defer_lock);
    if (!AcquireMutex(lock, upload ? kUploadGateWaitMs : kGateWaitMs,
                      cancel_token,
                      upload ? "计划正在同步，请稍后再试"
                             : "网络忙，请稍后再试",
                      error)) {
        return false;
    }
    if (Board::GetInstance().GetNetwork() == nullptr) {
        error = "网络未连接";
        return false;
    }
    GateGuard gate;
    if (!AcquireGate(upload, cancel_token, gate, error)) {
        return false;
    }

    const bool polled = upload || cancel_token != 0;
    device_api::ApiRequest request;
    request.method = method;
    request.url = std::string(device_api::kDefaultApiBase) + path;
    request.token = token;
    request.content = std::move(content);
    request.content_type = content_type;
    request.timeout_ms = polled ? kUploadPollMs : timeout_ms;
    request.max_body_bytes = kMaxResponseBytes;
    request.mutex = nullptr;  // 已由上面的 s_http_mutex 串行化
    request.gate = device_api::ApiRequest::Gate::kExternal;  // 已持有闸门
    request.poll_ms = polled ? kUploadPollMs : 0;
    request.total_timeout_ms = timeout_ms;
    request.timeout_error =
        upload ? "上传超时，请稍后再试" : "请求超时，请稍后再试";
    request.cancelled = &IsCancelledCallback;
    request.cancel_ctx = &cancel_token;
    request.service = "计划";
    request.policy = &kErrorPolicy;

    device_api::ApiResponse response;
    const bool ok = device_api::Call(request, response);
    status = response.status;
    body = std::move(response.body);
    error = std::move(response.error);
    return ok;
}

void ParseTask(const cJSON* item, std::vector<PlanTask>& out) {
    if (!cJSON_IsObject(item)) {
        return;
    }
    PlanTask task;
    task.id = device_api::JsonString(item, "id");
    task.text = device_api::JsonString(item, "text");
    if (task.text.empty()) {
        task.text = device_api::JsonString(item, "title");
    }
    task.date = device_api::JsonString(item, "date");
    task.period = device_api::JsonString(item, "period");
    task.done = device_api::JsonBool(item, "done");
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
    if (!device_api::LoadDeviceToken(token, error)) {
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
        const char* msg = device_api::JsonString(root, "msg");
        error = msg[0] != '\0' ? msg : "识别失败";
        cJSON_Delete(root);
        return false;
    }
    const char* result = device_api::JsonString(root, "text");
    if (result[0] == '\0') {
        result = device_api::JsonString(root, "result");
    }
    if (result[0] != '\0') {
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
    if (!device_api::LoadDeviceToken(token, error)) {
        return false;
    }
    std::string path = "/api/device/v1/plan/tasks?period=" +
                       device_api::UrlEncode(period.empty() ? "day" : period);
    if (!date.empty()) {
        path += "&date=" + device_api::UrlEncode(date);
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
    if (!device_api::LoadDeviceToken(token, error)) {
        return false;
    }
    std::string path = "/api/device/v1/plan/ingest?period=" +
                       device_api::UrlEncode(period.empty() ? "day" : period);
    if (!date.empty()) {
        path += "&date=" + device_api::UrlEncode(date);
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
    if (!device_api::LoadDeviceToken(token, error)) {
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
    if (!device_api::LoadDeviceToken(token, error)) {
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
    const std::string path =
        "/api/device/v1/plan/tasks/" + device_api::UrlEncode(id);
    return HttpRequest("PATCH", path, token, "application/json",
                       std::move(content), body, status, error,
                       kHttpTimeoutMs, false, cancel_token);
}

bool PlanClient::SetDone(const std::string& id, bool done,
                         std::string& error, uint32_t cancel_token) {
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
        "/api/device/v1/plan/tasks/" + device_api::UrlEncode(id) + "/check";
    return HttpRequest("POST", path, token, "application/json",
                       std::move(content), body, status, error,
                       kHttpTimeoutMs, false, cancel_token);
}

bool PlanClient::Remove(const std::string& id, std::string& error,
                        uint32_t cancel_token) {
    error.clear();
    std::string token;
    if (!device_api::LoadDeviceToken(token, error)) {
        return false;
    }
    std::string body;
    int status = 0;
    const std::string path =
        "/api/device/v1/plan/tasks/" + device_api::UrlEncode(id);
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
    if (!device_api::LoadDeviceToken(token, error)) {
        return false;
    }
    std::string body;
    int status = 0;
    const std::string path =
        "/api/device/v1/plan/tasks/" + device_api::UrlEncode(id) + "/edit";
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
