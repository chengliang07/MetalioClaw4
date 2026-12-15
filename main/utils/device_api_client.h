#pragma once

// 设备 API 公共客户端层（批次3-C 抽取）。
//
// 背景：english / plan / checkin / math / pet / podcast 六个 *_client.cc 各自重复
// 实现 HttpRequest / UrlEncode / JsonString / JsonInt / FriendlyError；错误文案
// 中英文混杂，超时/UA/流式读各写一份。这里抽出公共实现，六个 client 改为复用。
//
// 提供：
//   1) 配置读取：LoadDeviceToken / ReadDeviceToken / LoadApiBase（NVS "podcast" 命名空间）；
//   2) HTTP 请求：Call() 支持 GET/POST/PATCH/DELETE，流式读取（避开 ReadAll 对 >8KB
//      chunked 响应的已知死锁）、超时、每客户端串行锁、全局 api_gate（阻塞/限时/外部持有）、
//      可选分片轮询取消（plan 的取消令牌与长上传）；
//   3) URL encode：UrlEncode()；
//   4) JSON 安全取值：JsonString / JsonInt / JsonBool / JsonArray（对象/字段缺失均安全）；
//   5) 统一错误映射：MapHttpError()，优先使用后端 {error, code} 的中文文案，其次已知
//      业务码，再按状态码，未知统一回落「服务暂时不可用，稍后再试」。
//
// 实现全部 inline 在本头文件：main/CMakeLists.txt 不在本任务写范围（由构建任务维护），
// 头文件方式无需改动构建脚本即可让 6 个 client 复用。
//
// 既有约束：newlib-nano 不支持 %lld，本文件不做 64 位整型格式化；中文文案保持 UTF-8
// 原样（本文件不截断文案，调用方截断时注意不要把多字节字符截半）。

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>

#include "cJSON.h"
#include "esp_timer.h"

#include "board.h"
#include "http.h"
#include "settings.h"
#include "system_info.h"
#include "utils/api_gate.h"

#ifndef CONFIG_PODCAST_API_BASE
#define CONFIG_PODCAST_API_BASE "https://www.yi-edu.com"
#endif
#ifndef CONFIG_PODCAST_DEVICE_TOKEN
#define CONFIG_PODCAST_DEVICE_TOKEN ""
#endif

namespace device_api {

// ---------------------------------------------------------------------------
// 常量
// ---------------------------------------------------------------------------
constexpr const char* kSettingsNamespace = "podcast";
constexpr const char* kKeyDeviceToken = "device_token";
constexpr const char* kKeyApiBase = "api_base";
constexpr const char* kDefaultApiBase = "https://www.yi-edu.com";

// 与页面/既有逻辑有约定的文案保持原样（例如 plan_screen 精确比较「已取消」，
// pet/math 页面用 contains("未绑定") / contains("未授权") 判断是否保留缓存）。
constexpr const char* kNotBoundError = "设备未绑定\n请联系管理员配置";
constexpr const char* kUnauthorizedError = "设备未授权，请联系老师";
constexpr const char* kBusyError = "网络忙，请稍后再试";
constexpr const char* kCancelledError = "已取消";
constexpr const char* kUnknownError = "服务暂时不可用，稍后再试";
constexpr const char* kGenericTimeoutError = "请求超时，请稍后再试";
constexpr const char* kNetworkError = "网络未连接";
constexpr const char* kCreateHttpError = "创建网络请求失败";

// ---------------------------------------------------------------------------
// 配置读取（NVS "podcast"；设备凭据只存 NVS，不进源码）
// ---------------------------------------------------------------------------
inline std::string TrimTrailingSlash(std::string value) {
    while (!value.empty() && value.back() == '/') {
        value.pop_back();
    }
    return value;
}

// 读取 device_token 原值（空表示未绑定）。
inline std::string ReadDeviceToken() {
    Settings settings(kSettingsNamespace, false);
    return settings.GetString(kKeyDeviceToken, CONFIG_PODCAST_DEVICE_TOKEN);
}

// 读取 device_token；为空时返回 false 并写入统一未绑定文案。
inline bool LoadDeviceToken(std::string& token, std::string& error) {
    token = ReadDeviceToken();
    if (token.empty()) {
        error = kNotBoundError;
        return false;
    }
    return true;
}

// 服务地址：优先 NVS 的 api_base，缺省 CONFIG_PODCAST_API_BASE，去掉结尾 '/'。
// 目前只有 podcast client 使用（其余设备接口固定走 kDefaultApiBase，保持既有行为）。
inline std::string LoadApiBase() {
    Settings settings(kSettingsNamespace, false);
    return TrimTrailingSlash(
        settings.GetString(kKeyApiBase, CONFIG_PODCAST_API_BASE));
}

// ---------------------------------------------------------------------------
// URL encode（RFC 3986 unreserved 保留，其余 %XX；与各 client 旧实现逐字节一致）
// ---------------------------------------------------------------------------
inline std::string UrlEncode(const std::string& raw) {
    static constexpr char kHex[] = "0123456789ABCDEF";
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

// ---------------------------------------------------------------------------
// JSON 安全取值（object 可为 nullptr；字段缺失/类型不符返回安全缺省值）
// ---------------------------------------------------------------------------
inline const cJSON* JsonItem(const cJSON* object, const char* primary,
                             const char* fallback = nullptr) {
    const cJSON* item = cJSON_GetObjectItem(object, primary);
    if (item == nullptr && fallback != nullptr) {
        item = cJSON_GetObjectItem(object, fallback);
    }
    return item;
}

inline const char* JsonString(const cJSON* object, const char* primary,
                              const char* fallback = nullptr) {
    const cJSON* item = cJSON_GetObjectItem(object, primary);
    if (!cJSON_IsString(item) && fallback != nullptr) {
        item = cJSON_GetObjectItem(object, fallback);
    }
    return (cJSON_IsString(item) && item->valuestring != nullptr)
               ? item->valuestring
               : "";
}

inline int JsonInt(const cJSON* object, const char* primary,
                   const char* fallback = nullptr, int default_value = 0) {
    const cJSON* item = cJSON_GetObjectItem(object, primary);
    if (!cJSON_IsNumber(item) && fallback != nullptr) {
        item = cJSON_GetObjectItem(object, fallback);
    }
    return cJSON_IsNumber(item) ? item->valueint : default_value;
}

// 布尔取值：兼容 bool(true/false) 与数字(非 0 为 true)；缺失返回 default_value。
inline bool JsonBool(const cJSON* object, const char* primary,
                     const char* fallback = nullptr,
                     bool default_value = false) {
    const cJSON* item = cJSON_GetObjectItem(object, primary);
    if (item == nullptr && fallback != nullptr) {
        item = cJSON_GetObjectItem(object, fallback);
    }
    if (cJSON_IsBool(item)) {
        return cJSON_IsTrue(item);
    }
    if (cJSON_IsNumber(item)) {
        return item->valueint != 0;
    }
    return default_value;
}

inline const cJSON* JsonArray(const cJSON* object, const char* primary,
                              const char* fallback = nullptr) {
    const cJSON* item = cJSON_GetObjectItem(object, primary);
    if (!cJSON_IsArray(item) && fallback != nullptr) {
        item = cJSON_GetObjectItem(object, fallback);
    }
    return cJSON_IsArray(item) ? item : nullptr;
}

// ---------------------------------------------------------------------------
// 统一错误映射
// ---------------------------------------------------------------------------
struct CodeText {
    const char* code;
    const char* text;
};

// 各 client 的错误文案策略：业务码表 + 状态码兜底。
struct ErrorPolicy {
    const CodeText* codes = nullptr;
    size_t code_count = 0;
    // 404 且后端没有可用中文文案时的文案；nullptr 时用 unavailable。
    const char* not_found = nullptr;
    // 409 且后端没有可用中文文案时的文案；nullptr 时用 unavailable。
    const char* conflict = nullptr;
    const char* unauthorized = kUnauthorizedError;
    const char* unavailable = kUnknownError;
};

inline const char* LookupCode(const ErrorPolicy& policy, const char* value) {
    if (value == nullptr || value[0] == '\0' || policy.codes == nullptr) {
        return nullptr;
    }
    for (size_t i = 0; i < policy.code_count; ++i) {
        if (policy.codes[i].code != nullptr &&
            std::strcmp(policy.codes[i].code, value) == 0) {
            return policy.codes[i].text;
        }
    }
    return nullptr;
}

// 后端文案是否可直接展示：含 UTF-8 多字节（中文）且不是裸 URL。
// 纯 ASCII 的未知字符串（如 save_failed / not_found / internal_error）视为未翻译码，
// 走业务码表/状态码兜底，避免把英文错误码直接显示给学生。
inline bool IsDisplayableBackendError(const char* text) {
    if (text == nullptr || text[0] == '\0') {
        return false;
    }
    if (std::strncmp(text, "http://", 7) == 0 ||
        std::strncmp(text, "https://", 8) == 0) {
        return false;
    }
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(text);
         *p != '\0'; ++p) {
        if (*p >= 0x80) {
            return true;
        }
    }
    return false;
}

// 统一错误映射：
//   1) 响应体 {error} 若为已知业务码 → 码表中文；若为中文文案 → 原样优先使用；
//   2) 否则查 {code} 的已知业务码表；
//   3) 再按 HTTP 状态码（401/403、404、409、其它）；
//   4) 未知回落「服务暂时不可用，稍后再试」。
// 无论是否命中，out_code 都会带回后端 code 字段（宠物页按 code 做本地化）。
inline void MapHttpError(int status, const std::string& body,
                         const ErrorPolicy& policy, std::string& error,
                         std::string* out_code = nullptr) {
    cJSON* root = cJSON_Parse(body.c_str());
    std::string backend_error;
    std::string backend_code;
    if (root != nullptr) {
        if (cJSON_IsObject(root)) {
            backend_error = JsonString(root, "error");
            backend_code = JsonString(root, "code");
        }
        cJSON_Delete(root);
    }
    if (out_code != nullptr) {
        *out_code = backend_code;
    }
    error.clear();
    if (!backend_error.empty()) {
        const char* mapped = LookupCode(policy, backend_error.c_str());
        if (mapped != nullptr) {
            error = mapped;
        } else if (IsDisplayableBackendError(backend_error.c_str())) {
            error = backend_error;
        }
    }
    if (error.empty() && !backend_code.empty()) {
        const char* mapped = LookupCode(policy, backend_code.c_str());
        if (mapped != nullptr) {
            error = mapped;
        }
    }
    if (error.empty()) {
        if (status == 401 || status == 403) {
            error = policy.unauthorized != nullptr ? policy.unauthorized
                                                   : kUnauthorizedError;
        } else if (status == 404 && policy.not_found != nullptr) {
            error = policy.not_found;
        } else if (status == 409 && policy.conflict != nullptr) {
            error = policy.conflict;
        } else {
            error = policy.unavailable != nullptr ? policy.unavailable
                                                  : kUnknownError;
        }
    }
}

// ---------------------------------------------------------------------------
// HTTP 请求
// ---------------------------------------------------------------------------
struct ApiRequest {
    // "GET" / "POST" / "PATCH" / "DELETE"（底层 Open 支持任意方法名）。
    const char* method = "GET";
    // 完整 URL。
    std::string url;
    // Bearer token；为空则不发送 Authorization 头（正常流程经由 LoadDeviceToken 非空）。
    std::string token;
    // 请求体；Call() 会 std::move 消费，避免大 WAV 二次拷贝。
    std::string content;
    // 显式 Content-Type；nullptr/空表示不设置。
    const char* content_type = nullptr;
    // false: Connection: close（打卡/英语/数学/宠物/计划）；true: keep-alive（播客）。
    bool keep_alive = false;
    // 普通（非轮询）模式的 socket 超时。
    int timeout_ms = 8000;
    // 响应体上限（超过后停止读取并按当前内容处理，与旧实现一致）。
    size_t max_body_bytes = 256 * 1024;
    // 每客户端串行锁；nullptr 表示调用方已自行串行化（plan 的限时/可取消锁、podcast 的闸门）。
    std::mutex* mutex = nullptr;
    // 全局 api_gate 获取策略：
    //   kBlocking: 一直等（打卡/数学/宠物/播客列表）；
    //   kTimed:    最多等 gate_wait_ms，超时返回 gate_busy_error（英语）；
    //   kExternal: 调用方已持有（plan 的自有闸门、podcast ResolvePlayUrl 整段持闸）。
    enum class Gate {
        kBlocking,
        kTimed,
        kExternal,
    };
    Gate gate = Gate::kBlocking;
    int gate_wait_ms = 0;
    const char* gate_busy_error = kBusyError;
    // 分片轮询（plan 的长上传/可取消请求）：
    //   poll_ms > 0：socket 超时按 poll_ms 分片，每片检查取消回调与总超时（total_timeout_ms）；
    //   poll_ms == 0：普通阻塞读，超时交给底层 socket timeout。
    int poll_ms = 0;
    int total_timeout_ms = 0;
    const char* timeout_error = nullptr;
    bool (*cancelled)(void* ctx) = nullptr;
    void* cancel_ctx = nullptr;
    // 错误文案前缀用的服务名（"打卡" / "英语" / "数学" / "宠物" / "计划" / "播客"）。
    const char* service = "";
    // 错误映射策略（必须指向生命周期覆盖本次调用的对象）。
    const ErrorPolicy* policy = nullptr;
};

struct ApiResponse {
    bool ok = false;
    int status = 0;
    std::string body;
    std::string error;
    std::string code;  // 后端 {code} 字段（宠物页按 code 本地化）
};

// 发起一次设备 API 请求。
// 返回 true：HTTP 2xx，response.body 有效；
// 返回 false：网络/建连/读取/超时/取消失败，或非 2xx —— response.error 已按策略映射，
//            response.status/body/code 仍带回最后一次响应信息（status 未拿到时为 0）。
// 调用顺序与各 client 旧实现保持一致：串行锁 → 网络检查 → api_gate → CreateHttp → Open →
// 流式读取 → Close → 状态码判定/错误映射。
// Vercel 的 /api/device/v1/{plan,checkin,math}/* 是对 Supabase 函数的纯转发，
// 但实测会绕到 fra1 执行、再到新加坡的数据库，单次请求多花约 1.5 秒。
// 这三个模块的设备请求直接指向 Supabase 函数（鉴权仍是设备令牌，等价于转发），
// 大幅缩短计划/打卡/数学页面的加载时间。其余接口仍走 www.yi-edu.com。
inline std::string RewriteToDirectBackend(const std::string& url) {
    static constexpr const char* kDefaultBase = "https://www.yi-edu.com";
    static constexpr const char* kSbFunctions =
        "https://oemsbxavqkmtuyasxsba.supabase.co/functions/v1/";
    if (url.compare(0, std::strlen(kDefaultBase), kDefaultBase) != 0) {
        return url;
    }
    const std::string path = url.substr(std::strlen(kDefaultBase));
    struct Mapping {
        const char* prefix;   // 以 /api/device/v1/ 开头
        const char* fn;       // Supabase 函数名
    };
    static constexpr Mapping kMappings[] = {
        {"/api/device/v1/math/", "device-math"},
        {"/api/device/v1/plan/", "device-plan"},
        {"/api/device/v1/checkin/", "device-checkin"},
    };
    for (const auto& m : kMappings) {
        const size_t plen = std::strlen(m.prefix);
        if (path.compare(0, plen, m.prefix) == 0) {
            return std::string(kSbFunctions) + m.fn + "/" + path.substr(plen);
        }
    }
    return url;
}

// 后台预热（DeviceWarmup）用：为 true 时，kBlocking 请求改为最多等 200ms，
// 拿不到全局 HTTP 闸门就放弃本次预热，避免和用户正在打开的页面抢网络。
inline std::atomic<bool>& LowPriorityWarmup() {
    static std::atomic<bool> flag{false};
    return flag;
}

inline bool Call(ApiRequest& request, ApiResponse& response) {
    response = ApiResponse{};
    request.url = RewriteToDirectBackend(request.url);
    std::unique_lock<std::mutex> serialize_lock;
    if (request.mutex != nullptr) {
        serialize_lock = std::unique_lock<std::mutex>(*request.mutex);
    }

    auto network = Board::GetInstance().GetNetwork();
    if (network == nullptr) {
        response.error = kNetworkError;
        return false;
    }

    std::unique_lock<std::mutex> gate_lock(api_gate::Mutex(), std::defer_lock);
    api_gate::ScopedGate timed_gate;
    if (request.gate == ApiRequest::Gate::kBlocking &&
        LowPriorityWarmup().load(std::memory_order_relaxed)) {
        // 预热请求不阻塞用户操作：最多等 200ms，拿不到就跳过。
        if (!timed_gate.TryAcquire(200)) {
            return false;
        }
    } else if (request.gate == ApiRequest::Gate::kBlocking) {
        gate_lock.lock();
    } else if (request.gate == ApiRequest::Gate::kTimed) {
        if (!timed_gate.TryAcquire(request.gate_wait_ms)) {
            response.error = request.gate_busy_error != nullptr
                                 ? request.gate_busy_error
                                 : kBusyError;
            return false;
        }
    }

    auto http = network->CreateHttp(0);
    if (http == nullptr) {
        response.error = kCreateHttpError;
        return false;
    }

    const std::string service =
        request.service != nullptr ? request.service : "";
    const bool polled = request.poll_ms > 0;
    http->SetTimeout(polled ? request.poll_ms : request.timeout_ms);
    http->SetHeader("Accept", "application/json");
    http->SetHeader("User-Agent", SystemInfo::GetUserAgent());
    http->SetHeader("Connection", request.keep_alive ? "keep-alive" : "close");
    if (!request.token.empty()) {
        http->SetHeader("Authorization", "Bearer " + request.token);
    }
    if (request.content_type != nullptr && request.content_type[0] != '\0') {
        http->SetHeader("Content-Type", request.content_type);
    }
    if (!request.content.empty()) {
        http->SetContent(std::move(request.content));
    }

    auto cancelled = [&request]() -> bool {
        return request.cancelled != nullptr &&
               request.cancelled(request.cancel_ctx);
    };
    if (cancelled()) {
        response.error = kCancelledError;
        return false;
    }
    int64_t deadline_ms = 0;
    if (polled) {
        const int total = request.total_timeout_ms > 0
                              ? request.total_timeout_ms
                              : request.timeout_ms;
        deadline_ms = esp_timer_get_time() / 1000 + total;
    }
    if (!http->Open(request.method, request.url)) {
        response.error =
            cancelled() ? kCancelledError
                        : ("连接" + service + "服务失败");
        return false;
    }

    char chunk[2048];
    if (polled) {
        // 响应头 + 响应体均按 poll_ms 分片等待，每片之间检查取消与总超时。
        // 说明：Open()（建连+TLS+发送）本身不可中断，但之后的长等待可尽快退出。
        const char* timeout_error = request.timeout_error != nullptr
                                        ? request.timeout_error
                                        : kGenericTimeoutError;
        response.status = -1;
        for (;;) {
            if (cancelled()) {
                http->Close();
                response.error = kCancelledError;
                return false;
            }
            if (esp_timer_get_time() / 1000 >= deadline_ms) {
                http->Close();
                response.error = timeout_error;
                return false;
            }
            const int64_t started = esp_timer_get_time() / 1000;
            response.status = http->GetStatusCode();
            if (response.status >= 0) {
                break;
            }
            // 没等满一个轮询片就返回 -1，说明不是超时而是连接/解析错误。
            if (esp_timer_get_time() / 1000 - started < request.poll_ms / 2) {
                http->Close();
                response.error = "读取" + service + "服务响应失败";
                return false;
            }
        }
        response.body.clear();
        for (;;) {
            if (cancelled()) {
                http->Close();
                response.error = kCancelledError;
                return false;
            }
            if (esp_timer_get_time() / 1000 >= deadline_ms) {
                http->Close();
                response.error = timeout_error;
                return false;
            }
            const int64_t started = esp_timer_get_time() / 1000;
            const int read = http->Read(chunk, sizeof(chunk));
            if (read > 0) {
                response.body.append(chunk, static_cast<size_t>(read));
                if (request.max_body_bytes > 0 &&
                    response.body.size() > request.max_body_bytes) {
                    break;
                }
                continue;
            }
            if (read == 0) {
                break;
            }
            if (esp_timer_get_time() / 1000 - started < request.poll_ms / 2) {
                http->Close();
                response.error = "读取" + service + "服务响应失败";
                return false;
            }
        }
        http->Close();
    } else {
        response.status = http->GetStatusCode();
        response.body.clear();
        while (true) {
            const int read = http->Read(chunk, sizeof(chunk));
            if (read < 0) {
                http->Close();
                response.error = "读取" + service + "服务响应失败";
                return false;
            }
            if (read == 0) {
                break;
            }
            response.body.append(chunk, static_cast<size_t>(read));
            if (request.max_body_bytes > 0 &&
                response.body.size() > request.max_body_bytes) {
                break;
            }
        }
        http->Close();
    }

    if (response.status >= 200 && response.status < 300) {
        response.ok = true;
        return true;
    }
    const ErrorPolicy default_policy;
    MapHttpError(response.status, response.body,
                 request.policy != nullptr ? *request.policy : default_policy,
                 response.error, &response.code);
    return false;
}

}  // namespace device_api
