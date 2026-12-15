#include "pet_client.h"
#include "utils/device_api_client.h"

#include <cstring>
#include <memory>
#include <mutex>
#include <string>

#include "cJSON.h"
#include "esp_log.h"

namespace {

constexpr const char* TAG = "PetClient";
constexpr int kHttpTimeoutMs = 8000;
constexpr size_t kMaxResponseBytes = 512 * 1024;

std::mutex s_http_mutex;

// 业务码 → 中文（后端未带中文 error 时兜底；后端中文 error 优先）。
// code 本身仍通过 ApiResponse.code 返回给宠物页做本地化。
const device_api::CodeText kErrorCodes[] = {
    {"E_EGG_NOT_HATCHED", "宠物还在蛋里，请先孵化"},
    {"E_NOT_ENOUGH_FOOD_FOR_HATCH", "粮食不足，无法孵化"},
    {"E_ALREADY_HATCHED", "宠物已经孵化"},
    {"E_NO_FOOD", "粮食不足"},
    {"E_NOT_HUNGRY", "宠物还不饿"},
    {"E_PET_SAVE_FAILED", "保存宠物状态失败"},
};
const device_api::ErrorPolicy kErrorPolicy = {
    kErrorCodes,
    sizeof(kErrorCodes) / sizeof(kErrorCodes[0]),
    "宠物服务还没开通，稍后再试",
    nullptr,
};

bool ParsePet(const cJSON* root, PetState& state) {
    const cJSON* pet = cJSON_GetObjectItem(root, "pet");
    if (!cJSON_IsObject(pet)) {
        return false;
    }

    state.name = device_api::JsonString(pet, "name");
    state.food_balance = device_api::JsonInt(pet, "food_balance");
    state.max_food = device_api::JsonInt(pet, "max_food", nullptr, 99);
    state.satiety = device_api::JsonInt(pet, "satiety", nullptr, 70);
    state.mood = device_api::JsonString(pet, "mood");
    state.level = device_api::JsonInt(pet, "level", nullptr, 1);
    state.xp = device_api::JsonInt(pet, "xp");
    state.next_level_xp = device_api::JsonInt(pet, "next_level_xp");
    state.xp_to_next = device_api::JsonInt(pet, "xp_to_next");
    state.stage = device_api::JsonString(pet, "stage");
    state.hatched = device_api::JsonBool(pet, "hatched");
    state.dormant = device_api::JsonBool(pet, "dormant");
    state.hatch_food_required =
        device_api::JsonInt(pet, "hatch_food_required", nullptr, 3);
    state.today_earned = device_api::JsonInt(pet, "today_earned");
    state.daily_cap = device_api::JsonInt(pet, "daily_cap", nullptr, 20);
    state.reward_remembered =
        device_api::JsonInt(pet, "reward_remembered", nullptr, 2);
    state.reward_forgotten =
        device_api::JsonInt(pet, "reward_forgotten", nullptr, 1);
    if (state.stage.empty()) {
        state.stage = state.hatched ? "chick" : "egg";
    }
    return true;
}

bool HttpRequest(const char* method, const std::string& path,
                 const std::string& token, std::string content,
                 std::string& body, int& status, std::string& error,
                 std::string& code) {
    device_api::ApiRequest request;
    request.method = method;
    request.url = std::string(device_api::kDefaultApiBase) + path;
    request.token = token;
    request.content = std::move(content);
    if (!request.content.empty()) {
        request.content_type = "application/json";
    }
    request.timeout_ms = kHttpTimeoutMs;
    request.max_body_bytes = kMaxResponseBytes;
    request.mutex = &s_http_mutex;
    // 同一时刻只允许一条 TLS：播客/英语/宠物共享这把闸。
    request.gate = device_api::ApiRequest::Gate::kBlocking;
    request.service = "宠物";
    request.policy = &kErrorPolicy;

    device_api::ApiResponse response;
    const bool ok = device_api::Call(request, response);
    status = response.status;
    body = std::move(response.body);
    error = std::move(response.error);
    code = std::move(response.code);
    return ok;
}

std::string EmptyJsonObject() {
    cJSON* payload = cJSON_CreateObject();
    char* raw = cJSON_PrintUnformatted(payload);
    std::string content = raw != nullptr ? raw : "{}";
    cJSON_free(raw);
    cJSON_Delete(payload);
    return content;
}

bool RequestPet(const char* method, const std::string& path,
                PetState& state, std::string& error, std::string& code) {
    error.clear();
    code.clear();

    std::string token;
    if (!device_api::LoadDeviceToken(token, error)) {
        return false;
    }

    std::string body;
    int status = 0;
    const std::string content =
        std::strcmp(method, "POST") == 0 ? EmptyJsonObject() : "";
    if (!HttpRequest(method, path, token, content, body, status, error, code)) {
        ESP_LOGW(TAG, "pet request failed: %s", error.c_str());
        return false;
    }

    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr) {
        error = "宠物数据格式错误";
        return false;
    }
    const bool ok = ParsePet(root, state);
    cJSON_Delete(root);
    if (!ok) {
        error = "宠物数据字段缺失";
        return false;
    }
    return true;
}

}  // namespace

bool PetClient::Fetch(PetState& state, std::string& error) {
    std::string code;
    return RequestPet("GET", "/api/device/v1/pet", state, error, code);
}

bool PetClient::Feed(PetState& state, std::string& error, std::string& code) {
    return RequestPet("POST", "/api/device/v1/pet/feed", state, error, code);
}

bool PetClient::Hatch(PetState& state, std::string& error, std::string& code) {
    return RequestPet("POST", "/api/device/v1/pet/hatch", state, error, code);
}
