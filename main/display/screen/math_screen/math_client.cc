#include "math_client.h"

#include <algorithm>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>

#include "utils/device_api_client.h"
#include "cJSON.h"
#include "esp_log.h"
#include "settings.h"

namespace {

constexpr const char* TAG = "MathClient";
constexpr int kHttpTimeoutMs = 5000;
constexpr int kUploadTimeoutMs = 60000;
constexpr size_t kMaxResponseBytes = 256 * 1024;

std::mutex s_http_mutex;
std::string s_last_debug;

// 业务码 → 中文（后端未带中文 error 时兜底；后端中文 error 优先）。
const device_api::CodeText kErrorCodes[] = {
    {"invalid_audio", "录音格式不支持，再讲一次"},
    {"device_unauthorized", "设备未授权，请联系老师"},
    {"task_not_found", "这道题已经不存在，刷新看看"},
    {"max_attempts_reached", "这道题已经讲满 3 次"},
};
const device_api::ErrorPolicy kErrorPolicy = {
    kErrorCodes,
    sizeof(kErrorCodes) / sizeof(kErrorCodes[0]),
    "数学服务还没开通，稍后再试",
    "这道题已经讲满 3 次",
};

bool HttpRequest(const char* method, const std::string& path,
                 const std::string& token, const char* content_type,
                 std::string content, std::string& body, int& status,
                 std::string& error, int timeout_ms = kHttpTimeoutMs) {
    device_api::ApiRequest request;
    request.method = method;
    request.url = std::string(device_api::kDefaultApiBase) + path;
    request.token = token;
    request.content = std::move(content);
    request.content_type = content_type;
    request.timeout_ms = timeout_ms;
    request.max_body_bytes = kMaxResponseBytes;
    request.mutex = &s_http_mutex;
    request.gate = device_api::ApiRequest::Gate::kBlocking;
    request.service = "数学";
    request.policy = &kErrorPolicy;

    device_api::ApiResponse response;
    const bool ok = device_api::Call(request, response);
    status = response.status;
    body = std::move(response.body);
    error = std::move(response.error);
    return ok;
}

std::string SanitizeMathText(const std::string& in);

void ParseTask(const cJSON* item, std::vector<MathTask>& out) {
    if (!cJSON_IsObject(item)) {
        return;
    }
    MathTask task;
    task.id = device_api::JsonString(item, "id");
    task.title = SanitizeMathText(device_api::JsonString(item, "title"));
    task.problem = SanitizeMathText(device_api::JsonString(item, "problem"));
    if (task.problem.empty()) {
        task.problem =
            SanitizeMathText(device_api::JsonString(item, "question"));
    }
    task.date = device_api::JsonString(item, "date");
    if (task.date.empty()) {
        task.date = device_api::JsonString(item, "due_date");
    }
    task.status = device_api::JsonString(item, "status");
    task.feedback = SanitizeMathText(device_api::JsonString(item, "feedback"));
    task.attempts = device_api::JsonInt(item, "attempts");
    if (task.id.empty()) {
        return;
    }
    if (task.title.empty()) {
        task.title = task.problem;
    }
    out.push_back(std::move(task));
}

void ApplyTaskJson(const cJSON* root, MathTask& out) {
    if (!cJSON_IsObject(root)) {
        return;
    }
    const cJSON* data = cJSON_GetObjectItem(root, "task");
    const cJSON* source = cJSON_IsObject(data) ? data : root;
    const char* feedback = device_api::JsonString(source, "feedback");
    if (feedback != nullptr && feedback[0] != '\0') {
        out.feedback = SanitizeMathText(feedback);
    }
    const char* status = device_api::JsonString(source, "status");
    if (status != nullptr && status[0] != '\0') {
        out.status = status;
    }
    out.attempts = device_api::JsonInt(source, "attempts", nullptr, out.attempts);
    const int attempt = device_api::JsonInt(root, "attempt", nullptr, -1);
    if (attempt > 0) {
        out.attempts = attempt;
    }
}

// 本地历史缓存：后端只回当天数据时，历史题目从 NVS 里补。
constexpr const char* kCacheNs = "math_cache";
constexpr const char* kCacheKey = "tasks";
constexpr size_t kMaxCachedTasks = 12;

void LoadCache(std::vector<MathTask>& out) {
    Settings settings(kCacheNs, false);
    const std::string raw = settings.GetString(kCacheKey, "");
    if (raw.empty()) {
        return;
    }
    cJSON* root = cJSON_Parse(raw.c_str());
    if (root == nullptr) {
        return;
    }
    if (cJSON_IsArray(root)) {
        const int count = cJSON_GetArraySize(root);
        for (int i = 0; i < count; ++i) {
            ParseTask(cJSON_GetArrayItem(root, i), out);
        }
    }
    cJSON_Delete(root);
}

void SaveCache(const std::vector<MathTask>& tasks) {
    cJSON* root = cJSON_CreateArray();
    size_t written = 0;
    for (const auto& task : tasks) {
        if (written >= kMaxCachedTasks) {
            break;
        }
        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "id", task.id.c_str());
        cJSON_AddStringToObject(item, "title", task.title.c_str());
        cJSON_AddStringToObject(item, "problem", task.problem.c_str());
        cJSON_AddStringToObject(item, "date", task.date.c_str());
        cJSON_AddStringToObject(item, "status", task.status.c_str());
        cJSON_AddStringToObject(item, "feedback", task.feedback.c_str());
        cJSON_AddNumberToObject(item, "attempts", task.attempts);
        cJSON_AddItemToArray(root, item);
        ++written;
    }
    char* raw = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (raw == nullptr) {
        return;
    }
    // nvs_set_str 单条上限约 4000 字节，超了就宁可不写。
    if (std::strlen(raw) < 3800) {
        Settings settings(kCacheNs, true);
        settings.SetString(kCacheKey, raw);
    } else {
        ESP_LOGW(TAG, "math cache too large (%u bytes), skip",
                 static_cast<unsigned>(std::strlen(raw)));
    }
    cJSON_free(raw);
}

// 服务端结果合并进缓存：同 id 以服务端为准，新题追加。
// 注意：本函数只负责"增/改"，不删除；删除策略由调用方在确认服务端快照完整后
// 先调 PruneCacheByDate 清理（主列表按当天 prune，历史补拉只增不删）。
void MergeCache(std::vector<MathTask>& cache,
                const std::vector<MathTask>& server) {
    for (const auto& item : server) {
        bool replaced = false;
        for (auto& local : cache) {
            if (!item.id.empty() && local.id == item.id) {
                local = item;
                replaced = true;
                break;
            }
        }
        if (!replaced) {
            cache.push_back(item);
        }
    }
    // 按日期倒序，只留最近若干条。
    std::stable_sort(cache.begin(), cache.end(),
                     [](const MathTask& a, const MathTask& b) {
                         return a.date > b.date;
                     });
    if (cache.size() > kMaxCachedTasks) {
        cache.resize(kMaxCachedTasks);
    }
}

// 主列表请求成功时，服务端返回的是该日期的权威快照：把缓存里同日期、
// 但服务端已不再返回的题清掉，避免老师撤掉的题永远留在设备上。
// 只处理本次请求覆盖的日期；更早的历史题继续由 FetchHistory 合并补齐。
void PruneCacheByDate(std::vector<MathTask>& cache,
                      const std::vector<MathTask>& server,
                      const std::string& date) {
    if (date.empty()) {
        return;
    }
    cache.erase(
        std::remove_if(cache.begin(), cache.end(),
                       [&](const MathTask& local) {
                           if (local.date != date) {
                               return false;
                           }
                           for (const auto& item : server) {
                               if (!item.id.empty() && item.id == local.id) {
                                   return false;
                               }
                           }
                           return true;
                       }),
        cache.end());
}


// 老师端题干是 LaTeX，设备不渲染公式，这里把常见记号翻成能看懂的中文/符号。
// 例：\overrightarrow{AB} -> 向量AB，\frac{a}{b} -> a/b，$..$ 去掉。
std::string SanitizeMathText(const std::string& in);

bool ReadBraced(const std::string& s, size_t& pos, std::string& out) {
    out.clear();
    if (pos >= s.size() || s[pos] != '{') {
        return false;
    }
    int depth = 0;
    size_t start = pos + 1;
    for (size_t i = pos; i < s.size(); ++i) {
        if (s[i] == '{') {
            ++depth;
        } else if (s[i] == '}') {
            --depth;
            if (depth == 0) {
                out = s.substr(start, i - start);
                pos = i + 1;
                return true;
            }
        }
    }
    return false;
}

// 单参数命令：读一个 {..}，没有花括号就取后面一个字符。
std::string ReadArg(const std::string& s, size_t& pos) {
    std::string out;
    if (ReadBraced(s, pos, out)) {
        return out;
    }
    if (pos < s.size()) {
        return std::string(1, s[pos++]);
    }
    return std::string();
}

struct MathSymbol {
    const char* cmd;
    const char* text;
};

const MathSymbol kMathSymbols[] = {
    {"times", "×"},       {"cdot", "·"},      {"div", "÷"},
    {"pm", "±"},          {"mp", "∓"},        {"le", "≤"},
    {"leq", "≤"},         {"ge", "≥"},        {"geq", "≥"},
    {"ne", "≠"},          {"neq", "≠"},       {"approx", "≈"},
    {"equiv", "≡"},       {"infty", "∞"},     {"angle", "∠"},
    {"triangle", "△"},    {"perp", "⊥"},      {"parallel", "∥"},
    {"because", "∵"},     {"therefore", "∴"}, {"in", "∈"},
    {"notin", "∉"},       {"subset", "⊂"},    {"cup", "∪"},
    {"cap", "∩"},         {"degree", "°"},    {"circ", "°"},
    {"pi", "π"},          {"alpha", "α"},     {"beta", "β"},
    {"gamma", "γ"},       {"delta", "δ"},     {"theta", "θ"},
    {"lambda", "λ"},      {"mu", "μ"},        {"sigma", "σ"},
    {"phi", "φ"},         {"omega", "ω"},     {"Rightarrow", "⇒"},
    {"rightarrow", "→"},  {"leftarrow", "←"}, {"to", "→"},
    {"ldots", "…"},       {"dots", "…"},      {"sum", "∑"},
    {"int", "∫"},         {"prime", "′"},
};

std::string SanitizeMathText(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    size_t i = 0;
    while (i < in.size()) {
        const char c = in[i];
        if (c == '$') {
            ++i;
            continue;
        }
        if (c == '{' || c == '}') {
            ++i;
            continue;
        }
        if (c == '^' || c == '_') {
            const char marker = c;
            ++i;
            std::string arg = ReadArg(in, i);
            if (marker == '^' && arg.size() == 1 &&
                (arg[0] == '2' || arg[0] == '3')) {
                out += arg[0] == '2' ? "²" : "³";
            } else if (!arg.empty()) {
                // 下标/其它上标：退化成普通文字
                out += arg;
            }
            continue;
        }
        if (c != '\\') {
            out.push_back(c);
            ++i;
            continue;
        }
        // 命令
        size_t j = i + 1;
        std::string cmd;
        while (j < in.size() &&
               ((in[j] >= 'a' && in[j] <= 'z') ||
                (in[j] >= 'A' && in[j] <= 'Z'))) {
            cmd.push_back(in[j]);
            ++j;
        }
        i = j;
        if (cmd.empty()) {
            // \frac 之外的 \{ \} \, \; 等
            if (i < in.size()) {
                ++i;
            }
            continue;
        }
        if (cmd == "overrightarrow" || cmd == "vec" || cmd == "overline") {
            std::string arg = ReadArg(in, i);
            out += "向量";
            out += SanitizeMathText(arg);
            continue;
        }
        if (cmd == "frac" || cmd == "dfrac" || cmd == "tfrac") {
            std::string a = ReadArg(in, i);
            std::string b = ReadArg(in, i);
            out += SanitizeMathText(a);
            out += "/";
            out += SanitizeMathText(b);
            continue;
        }
        if (cmd == "sqrt") {
            std::string a = ReadArg(in, i);
            out += "√";
            out += SanitizeMathText(a);
            continue;
        }
        if (cmd == "text" || cmd == "mathrm" || cmd == "mathbf" ||
            cmd == "mathit" || cmd == "textbf") {
            std::string a = ReadArg(in, i);
            out += SanitizeMathText(a);
            continue;
        }
        if (cmd == "left" || cmd == "right") {
            if (i < in.size()) {
                const char d = in[i];
                if (d != '.' && d != ' ') {
                    out.push_back(d);
                }
                ++i;
            }
            continue;
        }
        if (cmd == "quad" || cmd == "qquad") {
            out += "  ";
            continue;
        }
        if (cmd == "sin" || cmd == "cos" || cmd == "tan" || cmd == "log" ||
            cmd == "ln") {
            out += cmd;
            out += " ";
            continue;
        }
        const char* mapped = nullptr;
        for (const auto& item : kMathSymbols) {
            if (cmd == item.cmd) {
                mapped = item.text;
                break;
            }
        }
        if (mapped != nullptr) {
            out += mapped;
            continue;
        }
        // 不认识的花括号参数一并吃掉，别把原文漏出来
        size_t save = i;
        std::string arg;
        if (ReadBraced(in, save, arg)) {
            i = save;
            out += SanitizeMathText(arg);
        }
        // 否则直接丢弃这个命令名
    }
    // 收尾：把连续空白压成一个空格
    std::string compact;
    compact.reserve(out.size());
    bool last_space = false;
    for (char ch : out) {
        const bool is_space = (ch == ' ' || ch == '\t');
        if (is_space) {
            if (!last_space) {
                compact.push_back(' ');
            }
            last_space = true;
        } else {
            compact.push_back(ch);
            last_space = false;
        }
    }
    return compact;
}

}  // namespace

std::string MathClient::Today() {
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

bool MathClient::Fetch(const std::string& date, std::vector<MathTask>& tasks,
                       std::string& error) {
    error.clear();
    tasks.clear();
    std::string token;
    if (!device_api::LoadDeviceToken(token, error)) {
        return false;
    }

    // 拉一次列表；返回解析出的条数，-1 表示请求失败。
    auto fetchOnce = [&](const std::string& path, std::string& out_error) -> int {
        std::string body;
        int status = 0;
        if (!HttpRequest("GET", path, token, nullptr, "", body, status,
                         out_error)) {
            ESP_LOGW(TAG, "GET %s failed: %s", path.c_str(),
                     out_error.c_str());
            return -1;
        }
        ESP_LOGI(TAG, "GET %s -> %d bytes: %.160s", path.c_str(),
                 static_cast<int>(body.size()), body.c_str());
        {
            std::string snippet = body.substr(0, 90);
            for (char& ch : snippet) {
                if (ch == '\n' || ch == '\r') {
                    ch = ' ';
                }
            }
            s_last_debug = "HTTP " + std::to_string(status) + " " +
                           std::to_string(body.size()) + "B " + snippet;
        }
        cJSON* root = cJSON_Parse(body.c_str());
        if (root == nullptr) {
            out_error = "数学任务格式错误";
            return -1;
        }
        tasks.clear();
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
        return static_cast<int>(tasks.size());
    };

    std::vector<MathTask> cached;
    LoadCache(cached);

    // 主查询只打一次：按当天查（后台最支持的形态），要快。
    int count = 0;
    std::string first_error;
    std::string path = "/api/device/v1/math/tasks";
    if (!date.empty()) {
        path += "?date=" + device_api::UrlEncode(date);
    }
    count = fetchOnce(path, first_error);
    if (count < 0) {
        // 失败不再当成成功返回：页面保留旧列表并提示重试；这里把缓存回填，
        // 页面内存列表为空时还能显示"离线缓存"。
        if (error.empty()) {
            error = first_error;
        }
        tasks = std::move(cached);
        ESP_LOGW(TAG, "fetch failed (%s), fallback to cache: %u tasks",
                 error.c_str(), static_cast<unsigned>(tasks.size()));
        return false;
    }

    {
        std::vector<MathTask> server_tasks = std::move(tasks);
        // 服务端最新列表是当天权威快照：先清掉同日已删除项，再合并。
        PruneCacheByDate(cached, server_tasks, date);
        MergeCache(cached, server_tasks);
        tasks = std::move(cached);
        SaveCache(tasks);
    }
    ESP_LOGI(TAG, "fetched %d from server, %u total after merge", count,
             static_cast<unsigned>(tasks.size()));
    return true;
}

bool MathClient::LoadCachedTasks(std::vector<MathTask>& tasks) {
    std::vector<MathTask> cached;
    LoadCache(cached);
    if (cached.empty()) {
        return false;
    }
    tasks = std::move(cached);
    return true;
}


bool MathClient::FetchHistory(std::vector<MathTask>& tasks,
                               std::string& error) {
    error.clear();
    tasks.clear();
    std::string token;
    if (!device_api::LoadDeviceToken(token, error)) {
        return false;
    }
    std::vector<MathTask> cached;
    LoadCache(cached);

    // 后台补历史：先试 include_past=1，再回翻昨天。
    std::vector<MathTask> fetched;
    auto pull = [&](const std::string& path) -> bool {
        std::string body;
        int status = 0;
        if (!HttpRequest("GET", path, token, nullptr, "", body, status,
                         error)) {
            return false;
        }
        cJSON* root = cJSON_Parse(body.c_str());
        if (root == nullptr) {
            return false;
        }
        const cJSON* list = cJSON_GetObjectItem(root, "tasks");
        if (!cJSON_IsArray(list)) {
            list = cJSON_GetObjectItem(root, "data");
        }
        if (cJSON_IsArray(list)) {
            const int n = cJSON_GetArraySize(list);
            for (int i = 0; i < n; ++i) {
                ParseTask(cJSON_GetArrayItem(list, i), fetched);
            }
        }
        cJSON_Delete(root);
        return !fetched.empty();
    };

    if (!pull("/api/device/v1/math/tasks?include_past=1")) {
        const time_t now = time(nullptr);
        const time_t back = now - 86400;
        struct tm tm_back = {};
        if (localtime_r(&back, &tm_back) != nullptr) {
            char day_buf[16];
            strftime(day_buf, sizeof(day_buf), "%Y-%m-%d", &tm_back);
            pull("/api/device/v1/math/tasks?date=" +
                 device_api::UrlEncode(day_buf));
        }
    }
    if (fetched.empty()) {
        tasks = std::move(cached);
        return false;
    }
    // 历史补拉只做增量合并（不 pruned）：include_past / 昨天都只是部分视图，
    // 不能据此判断其它日期的题已被删除。
    MergeCache(cached, fetched);
    tasks = std::move(cached);
    SaveCache(tasks);
    ESP_LOGI(TAG, "history merged, %u tasks total",
             static_cast<unsigned>(tasks.size()));
    return true;
}

std::string MathClient::LastDebug() {
    return s_last_debug;
}

bool MathClient::UploadAttempt(const std::string& id, std::string wav,
                               MathTask& out, std::string& error) {
    error.clear();
    if (id.empty() || wav.empty()) {
        error = "没有可上传的录音";
        return false;
    }
    std::string token;
    if (!device_api::LoadDeviceToken(token, error)) {
        return false;
    }
    const std::string path =
        "/api/device/v1/math/tasks/" + device_api::UrlEncode(id) + "/attempts";
    std::string body;
    int status = 0;
    if (!HttpRequest("POST", path, token, "audio/wav", std::move(wav), body,
                     status, error, kUploadTimeoutMs)) {
        ESP_LOGW(TAG, "upload failed: %s", error.c_str());
        return false;
    }
    cJSON* root = cJSON_Parse(body.c_str());
    if (root != nullptr) {
        ApplyTaskJson(root, out);
        cJSON_Delete(root);
    }
    return true;
}

bool MathClient::FetchFeedback(const std::string& id, MathTask& out,
                               std::string& error) {
    error.clear();
    if (id.empty()) {
        error = "任务缺少 id";
        return false;
    }
    std::string token;
    if (!device_api::LoadDeviceToken(token, error)) {
        return false;
    }
    const std::string path =
        "/api/device/v1/math/tasks/" + device_api::UrlEncode(id) + "/feedback";
    std::string body;
    int status = 0;
    if (!HttpRequest("GET", path, token, nullptr, "", body, status, error)) {
        return false;
    }
    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr) {
        error = "批改结果格式错误";
        return false;
    }
    ApplyTaskJson(root, out);
    cJSON_Delete(root);
    return true;
}
