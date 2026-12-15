#include "device_warmup.h"

#include <string>
#include <vector>

#include "checkin_screen/checkin_client.h"
#include "checkin_screen/checkin_types.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "math_screen/math_client.h"
#include "math_screen/math_types.h"
#include "plan_screen/plan_client.h"
#include "plan_screen/plan_types.h"
#include "utils/device_api_client.h"

namespace {

constexpr const char* TAG = "DeviceWarmup";

bool NetworkReady() {
    esp_netif_t* netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (netif == nullptr) {
        return false;
    }
    esp_netif_ip_info_t info = {};
    return esp_netif_get_ip_info(netif, &info) == ESP_OK && info.ip.addr != 0;
}

bool s_warm_once_running = false;

void WarmupTask(void* /*arg*/) {
    // 等联网（最多 90 秒）
    for (int i = 0; i < 180 && !NetworkReady(); ++i) {
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    if (!NetworkReady()) {
        ESP_LOGW(TAG, "network not ready, skip warmup");
        vTaskDelete(nullptr);
        return;
    }
    // 再等 3 秒，避开开机瞬间的网络/鉴权初始化
    vTaskDelay(pdMS_TO_TICKS(6000));

    const std::string today = PlanClient::Today();

    {
        std::vector<CheckinTask> tasks;
        CheckinPeriod period;
        std::string error;
        device_api::LowPriorityWarmup().store(true);
        const bool ok = CheckinClient::Fetch(today, tasks, period, error);
        device_api::LowPriorityWarmup().store(false);
        ESP_LOGI(TAG, "warmup checkin: %s (%u tasks)", ok ? "ok" : "fail",
                 static_cast<unsigned>(tasks.size()));
    }
    vTaskDelay(pdMS_TO_TICKS(1200));
    {
        std::vector<PlanTask> tasks;
        std::string error;
        device_api::LowPriorityWarmup().store(true);
        const bool ok = PlanClient::Fetch("day", today, tasks, error);
        device_api::LowPriorityWarmup().store(false);
        ESP_LOGI(TAG, "warmup plan: %s (%u tasks)", ok ? "ok" : "fail",
                 static_cast<unsigned>(tasks.size()));
    }
    vTaskDelay(pdMS_TO_TICKS(1200));
    {
        std::vector<MathTask> tasks;
        std::string error;
        device_api::LowPriorityWarmup().store(true);
        const bool ok = MathClient::Fetch(today, tasks, error);
        device_api::LowPriorityWarmup().store(false);
        ESP_LOGI(TAG, "warmup math: %s (%u tasks)", ok ? "ok" : "fail",
                 static_cast<unsigned>(tasks.size()));
    }
    ESP_LOGI(TAG, "warmup done");
    vTaskDelete(nullptr);
}

}  // namespace

void DeviceWarmup::WarmOnce() {
    // 已经在跑就不重复
    if (s_warm_once_running) {
        return;
    }
    if (!NetworkReady()) {
        return;
    }
    s_warm_once_running = true;
    if (xTaskCreate(
            [](void* /*arg*/) {
                const std::string today = PlanClient::Today();
                device_api::LowPriorityWarmup().store(true);
                {
                    std::vector<CheckinTask> tasks;
                    CheckinPeriod period;
                    std::string error;
                    CheckinClient::Fetch(today, tasks, period, error);
                }
                {
                    std::vector<PlanTask> tasks;
                    std::string error;
                    PlanClient::Fetch("day", today, tasks, error);
                }
                {
                    std::vector<MathTask> tasks;
                    std::string error;
                    MathClient::Fetch(today, tasks, error);
                }
                device_api::LowPriorityWarmup().store(false);
                ESP_LOGI(TAG, "warm once done");
                s_warm_once_running = false;
                vTaskDelete(nullptr);
            },
            "warm_once", 8192, nullptr, 2, nullptr) != pdPASS) {
        s_warm_once_running = false;
        ESP_LOGW(TAG, "warm once task create failed");
    }
}

void DeviceWarmup::Start() {
    if (xTaskCreate(WarmupTask, "dev_warmup", 8192, nullptr, 2, nullptr) !=
        pdPASS) {
        ESP_LOGW(TAG, "warmup task create failed");
    }
}
