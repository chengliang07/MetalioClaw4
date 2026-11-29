#include "wifi_board.h"
#include "reboot_reason.h"
#include "utils/wifi_activity.h"

#include "application.h"
#include "assets/lang_config.h"
#include "display.h"
#include "settings.h"
#include "system_info.h"

#include <esp_log.h>
#include <esp_wifi.h>
#include <esp_network.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <font_awesome.h>
#include <ssid_manager.h>
#include <wifi_configuration_ap.h>
#include <wifi_station.h>
#include "afsk_demod.h"

static const char* TAG = "WifiBoard";

WifiBoard::WifiBoard() {
    Settings settings("wifi", true);
    wifi_config_mode_ = settings.GetInt("force_ap") == 1;
    if (wifi_config_mode_) {
        ESP_LOGI(TAG, "force_ap is set to 1, reset to 0");
        settings.SetInt("force_ap", 0);
    }
}

std::string WifiBoard::GetBoardType() { return "wifi"; }

void WifiBoard::EnterWifiConfigMode() {
    auto& application = Application::GetInstance();
    application.SetDeviceState(kDeviceStateWifiConfiguring);

    auto& wifi_ap = WifiConfigurationAp::GetInstance();
    wifi_ap.SetLanguage(Lang::CODE);
    wifi_ap.SetSsidPrefix("Xiaozhi");
    wifi_ap.Start();

    // Wait 1.5 seconds to display board information
    vTaskDelay(pdMS_TO_TICKS(1500));

    // Display WiFi configuration AP SSID and web server URL
    std::string hint = Lang::Strings::CONNECT_TO_HOTSPOT;
    hint += wifi_ap.GetSsid();
    hint += Lang::Strings::ACCESS_VIA_BROWSER;
    hint += wifi_ap.GetWebServerUrl();

    // Announce WiFi configuration prompt
    application.Alert(Lang::Strings::WIFI_CONFIG_MODE, hint.c_str(), "gear",
                      Lang::Sounds::OGG_WIFICONFIG);

#if CONFIG_USE_ACOUSTIC_WIFI_PROVISIONING
    auto display = Board::GetInstance().GetDisplay();
    auto codec = Board::GetInstance().GetAudioCodec();
    int channel = 1;
    if (codec) {
        channel = codec->input_channels();
    }
    ESP_LOGI(TAG, "Start receiving WiFi credentials from audio, input channels: %d", channel);
    audio_wifi_config::ReceiveWifiCredentialsFromAudio(&application, &wifi_ap, display, channel);
#endif

    // Wait forever until reset after configuration
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(10000));
    }
}

void WifiBoard::StartNetwork() {
    // User can press BOOT button while starting to enter WiFi configuration mode
    // if (wifi_config_mode_) {
    //     EnterWifiConfigMode();
    //     return;
    // }

    // If no WiFi SSID is configured, enter WiFi configuration mode
    auto& ssid_manager = SsidManager::GetInstance();
    auto ssid_list = ssid_manager.GetSsidList();
    if (ssid_list.empty()) {
        // 以前这里 while(true) 死等：用户删光已保存 WiFi 后，WiFi 栈永远不启动，
        // 设置页扫描/连接全部失效（真机表现为"怎么点都扫不到"）。
        // 现在照常启动 station，让设置页可以扫描并配网。
        ESP_LOGI(TAG, "no saved ssid, still start station for scanning");
    }

    auto& wifi_station = WifiStation::GetInstance();
    wifi_station.OnScanBegin([this]() {
        auto display = Board::GetInstance().GetDisplay();
        display->ShowNotification(Lang::Strings::SCANNING_WIFI, 30000);
    });
    wifi_station.OnConnect([this](const std::string& ssid) {
        auto display = Board::GetInstance().GetDisplay();
        std::string notification = Lang::Strings::CONNECT_TO;
        notification += ssid;
        notification += "...";
        display->ShowNotification(notification.c_str(), 30000);
    });
    wifi_station.OnConnected([this](const std::string& ssid) {
        auto display = Board::GetInstance().GetDisplay();
        std::string notification = Lang::Strings::CONNECTED_TO;
        notification += ssid;
        display->ShowNotification(notification.c_str(), 30000);
    });
    wifi_station.Start();

    // 关键：关闭 WiFi 省电模式。
    // 真机对比（同一台设备、同一位置）：省电模式开(1)时只扫到 1 个 2.4G、RSSI -92、
    // 5G-only 扫描 0 个；关闭(0)后扫到 2 个、5G 出现、RSSI 改善到 -73。
    // hosted(P4+C5) 链路下省电模式会明显损伤扫描与接收；代价是功耗略增。
    {
        wifi_ps_type_t ps_before = WIFI_PS_MIN_MODEM;
        esp_wifi_get_ps(&ps_before);
        const esp_err_t ps_err = esp_wifi_set_ps(WIFI_PS_NONE);
        wifi_ps_type_t ps_after = WIFI_PS_MIN_MODEM;
        esp_wifi_get_ps(&ps_after);
        ESP_LOGI(TAG, "wifi ps %d -> %d (%s)", (int)ps_before, (int)ps_after,
                 esp_err_to_name(ps_err));
    }

    // 按上游做法：不设置国家码/频段，全部走驱动默认值。
    // 实测这台设备默认就能扫到 5G（历史日志里有 Channel 40 的 AP），
    // 反而是手工 set_country_code("CN") + set_band_mode(AUTO) 之后 5G 消失了。
    {
        wifi_band_mode_t band_now = WIFI_BAND_MODE_2G_ONLY;
        const esp_err_t band_err = esp_wifi_get_band_mode(&band_now);
        ESP_LOGI(TAG, "wifi band mode (default): err=%s value=%d",
                 esp_err_to_name(band_err), (int)band_now);
    }


    // 只读取并打印当前频段模式，不做强制设置：
    // 实测强制 WIFI_BAND_MODE_AUTO 后扫描会变慢且返回 0 个 AP（hosted 链路下不可靠）。
    {
        wifi_band_mode_t band_now = WIFI_BAND_MODE_2G_ONLY;
        const esp_err_t band_err = esp_wifi_get_band_mode(&band_now);
        ESP_LOGI(TAG, "wifi band mode read: err=%s value=%d",
                 esp_err_to_name(band_err), (int)band_now);
    }

    // Try to connect to WiFi, if failed, launch the WiFi configuration AP
    if (!wifi_station.WaitForConnected(60 * 1000)) {
        // 这里绝对不能 Stop()：WifiStation::Stop() 会 esp_wifi_stop()+esp_wifi_deinit()，
        // 而 lwIP 里可能还有待处理的 netif 消息，实测会 panic 在
        // esp_netif_stop_api（Load access fault）→ 设备陷入"约 3 分钟重启一次"。
        ESP_LOGW(TAG, "wifi connect timeout, entering persistent retry");
        auto display = Board::GetInstance().GetDisplay();
        if (display != nullptr) {
            display->ShowNotification("网络未连接，请到设置里重新配置 WiFi", 30000);
        }
        // 底层 WifiStation 的 MAX_RECONNECT_COUNT = 5，用完就彻底放弃，
        // 表现就是"用一会儿断网，之后再也不回来"。这里起一个常驻任务补 connect，
        // 只要还没连上就每 15 秒重试一次，永不放弃。
        static bool retry_task_started = false;
        if (!retry_task_started) {
            retry_task_started = true;
            // 不再创建定期重连任务：esp_wifi_connect() 会打断正在进行的扫描，
            // 导致扫描只能拿到前几个信道的结果（实测 5G 全部丢失、列表只剩 2~3 个）。
            // 重连交给 WifiStation 自身的重连机制（它有 reconnect_count 与扫描定时器）。
        }
        return;
    }
}

NetworkInterface* WifiBoard::GetNetwork() {
    static EspNetwork network;
    return &network;
}

const char* WifiBoard::GetNetworkStateIcon() {
    if (wifi_config_mode_) {
        return FONT_AWESOME_WIFI;
    }
    auto& wifi_station = WifiStation::GetInstance();
    if (!wifi_station.IsConnected()) {
        return FONT_AWESOME_WIFI_SLASH;
    }
    int8_t rssi = wifi_station.GetRssi();
    if (rssi >= -60) {
        return FONT_AWESOME_WIFI;
    } else if (rssi >= -70) {
        return FONT_AWESOME_WIFI_FAIR;
    } else {
        return FONT_AWESOME_WIFI_WEAK;
    }
}

std::string WifiBoard::GetBoardJson() {
    // Set the board type for OTA
    auto& wifi_station = WifiStation::GetInstance();
    std::string board_json = R"({)";
    board_json += R"("type":")" + std::string(BOARD_TYPE) + R"(",)";
    board_json += R"("name":")" + std::string(BOARD_NAME) + R"(",)";
    if (!wifi_config_mode_) {
        const std::string& ssid = wifi_station.GetSsid();
        if (!ssid.empty()) {
            board_json += R"("ssid":")" + ssid + R"(",)";
        }
        if (wifi_station.IsConnected()) {
            board_json += R"("rssi":)" + std::to_string(wifi_station.GetRssi()) + R"(,)";
            board_json += R"("channel":)" + std::to_string(wifi_station.GetChannel()) + R"(,)";
            board_json += R"("ip":")" + wifi_station.GetIpAddress() + R"(",)";
        }
    }
    board_json += R"("mac":")" + SystemInfo::GetMacAddress() + R"(")";
    board_json += R"(})";
    return board_json;
}

void WifiBoard::SetPowerSaveMode(bool enabled) {
    // WiFi 省电模式在 hosted(P4+C5) 链路上会明显损伤扫描与接收
    // （实测 RSSI -92 -> -73、5G 从扫不到到能扫到），因此这里不再开启，
    // 只允许关闭。audio_service 会在空闲时调 SetPowerSaveMode(true)，必需拦住。
    (void)enabled;
    esp_wifi_set_ps(WIFI_PS_NONE);
}

void WifiBoard::ResetWifiConfiguration() {
    ESP_LOGW(TAG, "REBOOT_REASON=reset_wifi_config");
    RebootReason::Set("reset_wifi_config");
    // Set a flag and reboot the device to enter the network configuration mode
    {
        Settings settings("wifi", true);
        settings.SetInt("force_ap", 1);
    }
    // 写入是异步排队的：重启前必须等它落盘，否则可能丢掉这个标志，
    // 表现为“点了配网但重启后还是老网络”。
    Settings::Flush(1500);
    GetDisplay()->ShowNotification(Lang::Strings::ENTERING_WIFI_CONFIG_MODE);
    vTaskDelay(pdMS_TO_TICKS(1000));
    // Reboot the device
    esp_restart();
}

std::string WifiBoard::GetDeviceStatusJson() {
    /*
     * Return device status JSON
     *
     * The returned JSON structure is as follows:
     * {
     *     "audio_speaker": {
     *         "volume": 70
     *     },
     *     "screen": {
     *         "brightness": 100,
     *         "theme": "light"
     *     },
     *     "battery": {
     *         "level": 50,
     *         "charging": true
     *     },
     *     "network": {
     *         "type": "wifi",
     *         "ssid": "Xiaozhi",
     *         "rssi": -60
     *     },
     *     "chip": {
     *         "temperature": 25
     *     }
     * }
     */
    auto& board = Board::GetInstance();
    auto root = cJSON_CreateObject();

    // Audio speaker
    auto audio_speaker = cJSON_CreateObject();
    auto audio_codec = board.GetAudioCodec();
    if (audio_codec) {
        cJSON_AddNumberToObject(audio_speaker, "volume", audio_codec->output_volume());
    }
    cJSON_AddItemToObject(root, "audio_speaker", audio_speaker);

    // Screen brightness
    auto backlight = board.GetBacklight();
    auto screen = cJSON_CreateObject();
    if (backlight) {
        cJSON_AddNumberToObject(screen, "brightness", backlight->brightness());
    }
    auto display = board.GetDisplay();
    if (display && display->height() > 64) {  // For LCD display only
        auto theme = display->GetTheme();
        if (theme != nullptr) {
            cJSON_AddStringToObject(screen, "theme", theme->name().c_str());
        }
    }
    cJSON_AddItemToObject(root, "screen", screen);

    // Battery
    int battery_level = 0;
    bool charging = false;
    bool discharging = false;
    if (board.GetBatteryLevel(battery_level, charging, discharging)) {
        cJSON* battery = cJSON_CreateObject();
        cJSON_AddNumberToObject(battery, "level", battery_level);
        cJSON_AddBoolToObject(battery, "charging", charging);
        cJSON_AddItemToObject(root, "battery", battery);
    }

    // Network
    auto network = cJSON_CreateObject();
    auto& wifi_station = WifiStation::GetInstance();
    cJSON_AddStringToObject(network, "type", "wifi");
    const std::string& ssid = wifi_station.GetSsid();
    if (!ssid.empty()) {
        cJSON_AddStringToObject(network, "ssid", ssid.c_str());
    }
    if (wifi_station.IsConnected()) {
        int rssi = wifi_station.GetRssi();
        if (rssi >= -60) {
            cJSON_AddStringToObject(network, "signal", "strong");
        } else if (rssi >= -70) {
            cJSON_AddStringToObject(network, "signal", "medium");
        } else {
            cJSON_AddStringToObject(network, "signal", "weak");
        }
    } else {
        cJSON_AddStringToObject(network, "signal", "disconnected");
    }
    cJSON_AddItemToObject(root, "network", network);

    // Chip
    float esp32temp = 0.0f;
    if (board.GetTemperature(esp32temp)) {
        auto chip = cJSON_CreateObject();
        cJSON_AddNumberToObject(chip, "temperature", esp32temp);
        cJSON_AddItemToObject(root, "chip", chip);
    }

    auto json_str = cJSON_PrintUnformatted(root);
    std::string json(json_str);
    cJSON_free(json_str);
    cJSON_Delete(root);
    return json;
}
