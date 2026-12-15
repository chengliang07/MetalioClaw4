#include "application.h"
#include "reboot_reason.h"
#include "podcast_screen/podcast_player.h"
#include "utils/api_gate.h"
#include "board.h"
#include "display.h"
#include "system_info.h"
#include "audio_codec.h"
#include "mqtt_protocol.h"
#include "websocket_protocol.h"
#include "assets/lang_config.h"
#include "mcp_server.h"
#include "assets.h"
#include "settings.h"
#include <esp_netif_sntp.h>
#include <esp_wifi.h>

#include <cstring>
#include <atomic>
#include <esp_log.h>
#include <esp_heap_caps.h>
#include <cJSON.h>
#include <driver/gpio.h>
#include <arpa/inet.h>
#include <font_awesome.h>

#include <ssid_manager.h>
#include <inttypes.h>

void DiagLogEnableUdp(bool enable);

#if CONFIG_ESP_HOSTED_ENABLED
#include "esp_hosted.h"
#endif

// 回声诊断：播放 TTS 时运行通信 AFE 并打印 mic/ref/aec_out 能量，
// 但不上传音频、不触发 VAD 打断，用于确认参考通道是否有效。
// 自供 AEC 参考 + 双讲门限已验证可用，这里切换为生产行为：
// 播放 TTS 时仍运行通信 AFE，但正常上行语音，并据双讲门限触发打断。
constexpr bool kEchoDiagnostics = false;
constexpr bool kBargeInByVad = true;
// 自供 AEC 参考延迟：实测 40~100ms 效果最好，固定使用，不再轮换
constexpr int kSelfAecDelayMs = 40;
std::atomic<bool> g_barge_in_pending{false};
std::atomic<Application*> g_barge_in_app{nullptr};

#ifdef HAVE_LVGL
#include "ota_screen.h"
#include "home_screen.h"
#include "pet_screen/pet_screen.h"
#include "chat_screen/chat_screen.h"
#include "oral_screen/oral_screen.h"
#endif

#define TAG "Application"

namespace {
// 固件回滚保护：只有网络、OTA 校验和协议真正可用后才把当前固件标记为有效。
// MarkCurrentVersionValid() 内部只在 PENDING_VERIFY 时才真正落盘，可安全重复调用；
// 因此"启动完成 / 首次连接成功 / 首次打开音频通道"谁先到谁生效，失败的点之后还能再补。
void MarkFirmwareValid(const char* reason) {
    static std::mutex mutex;
    static std::atomic<bool> logged{false};
    std::lock_guard<std::mutex> lock(mutex);
    Ota ota;
    ota.MarkCurrentVersionValid();
    if (!logged.exchange(true, std::memory_order_acq_rel)) {
        ESP_LOGI(TAG, "firmware version validity confirmed (%s)", reason);
    }
}
}  // namespace

static const char* const STATE_STRINGS[] = {
    "unknown",
    "starting",
    "configuring",
    "idle",
    "connecting",
    "listening",
    "speaking",
    "upgrading",
    "activating",
    "audio_testing",
    "fatal_error",
    "invalid_state"
};

Application::Application() {
    event_group_ = xEventGroupCreate();
    // 本地打断事件需要从音频任务回投到主事件循环；从构造起就可用，
    // 这样口语页在从未进入 Speaking 状态前也能收到唤醒词/AfeWakeWord 的打断。
    g_barge_in_app.store(this, std::memory_order_release);

    // 回声保护(AEC)默认关；开机后由 ApplyInterruptPreferenceFromNvs() 按 NVS 恢复
    aec_mode_ = kAecOff;

    esp_timer_create_args_t clock_timer_args = {
        .callback = [](void* arg) {
            Application* app = (Application*)arg;
            xEventGroupSetBits(app->event_group_, MAIN_EVENT_CLOCK_TICK);
        },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "clock_timer",
        .skip_unhandled_events = true
    };
    esp_timer_create(&clock_timer_args, &clock_timer_handle_);
}

Application::~Application() {
    CancelVoiceUiHardRelease();
    if (voice_ui_start_retry_timer_ != nullptr) {
        esp_timer_stop(voice_ui_start_retry_timer_);
        esp_timer_delete(voice_ui_start_retry_timer_);
        voice_ui_start_retry_timer_ = nullptr;
    }
    if (voice_ui_release_timer_ != nullptr) {
        esp_timer_delete(voice_ui_release_timer_);
        voice_ui_release_timer_ = nullptr;
    }
    if (clock_timer_handle_ != nullptr) {
        esp_timer_stop(clock_timer_handle_);
        esp_timer_delete(clock_timer_handle_);
    }
    vEventGroupDelete(event_group_);
}

void Application::CheckAssetsVersion() {
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto& assets = Assets::GetInstance();


    if (!assets.partition_valid()) {
        ESP_LOGW(TAG, "Assets partition is disabled for board %s", BOARD_NAME);
        return;
    }
    
    Settings settings("assets", true);
    // Check if there is a new assets need to be downloaded
    std::string download_url = settings.GetString("download_url");

    if (!download_url.empty()) {
        settings.EraseKey("download_url");

        char message[256];
        snprintf(message, sizeof(message), Lang::Strings::FOUND_NEW_ASSETS, download_url.c_str());
        Alert(Lang::Strings::LOADING_ASSETS, message, "cloud_arrow_down", Lang::Sounds::OGG_UPGRADE);
        
        // Wait for the audio service to be idle for 3 seconds
        vTaskDelay(pdMS_TO_TICKS(3000));
        SetDeviceState(kDeviceStateUpgrading);
        board.SetPowerSaveMode(false);
        display->SetChatMessage("system", Lang::Strings::PLEASE_WAIT);

        bool success = assets.Download(download_url, [display](int progress, size_t speed) -> void {
            std::thread([display, progress, speed]() {
                char buffer[32];
                snprintf(buffer, sizeof(buffer), "%d%% %uKB/s", progress, speed / 1024);
                display->SetChatMessage("system", buffer);
            }).detach();
        });

        board.SetPowerSaveMode(true);
        vTaskDelay(pdMS_TO_TICKS(1000));

        if (!success) {
            Alert(Lang::Strings::ERROR, Lang::Strings::DOWNLOAD_ASSETS_FAILED, "circle_xmark", Lang::Sounds::OGG_EXCLAMATION);
            vTaskDelay(pdMS_TO_TICKS(2000));
            return;
        }
    }

    // Apply assets
    assets.Apply();
    display->SetChatMessage("system", "");
    display->SetEmotion("microchip_ai");
}

void Application::CheckNewVersion(Ota& ota) {
    const int MAX_RETRY = 3;
    int retry_count = 0;
    int retry_delay = 5; // 初始重试延迟为5秒

    auto& board = Board::GetInstance();
    while (true) {
        SetDeviceState(kDeviceStateActivating);
        auto display = board.GetDisplay();
        display->SetStatus(Lang::Strings::CHECKING_NEW_VERSION);

        esp_err_t err = ota.CheckVersion();
        if (err != ESP_OK) {
            retry_count++;
            if (retry_count >= MAX_RETRY) {
                ESP_LOGE(TAG, "Too many retries, exit version check");
                return;
            }

            char error_message[128];
            snprintf(error_message, sizeof(error_message), "code=%d, url=%s", err, ota.GetCheckVersionUrl().c_str());
            char buffer[256];
            snprintf(buffer, sizeof(buffer), Lang::Strings::CHECK_NEW_VERSION_FAILED, retry_delay, error_message);
            // Alert(Lang::Strings::ERROR, buffer, "cloud_slash", Lang::Sounds::OGG_EXCLAMATION);

            ESP_LOGW(TAG, "Check new version failed, retry in %d seconds (%d/%d)", retry_delay, retry_count, MAX_RETRY);
            for (int i = 0; i < retry_delay; i++) {
                vTaskDelay(pdMS_TO_TICKS(1000));
                if (device_state_ == kDeviceStateIdle) {
                    break;
                }
            }
            retry_delay = retry_delay >= 20 ? 20 : retry_delay * 2;
            continue;
        }
        retry_count = 0;
        retry_delay = 10; // 重置重试延迟时间

        if (ota.HasNewVersion()) {
            if (UpgradeFirmware(ota)) {
                return; // This line will never be reached after reboot
            }
            // If upgrade failed, continue to normal operation (don't break, just fall through)
        }

        // No new version; 版本有效性确认延后到 MarkFirmwareValid()（首次协议连接/启动完成后）。
        if (!ota.HasActivationCode() && !ota.HasActivationChallenge()) {
            xEventGroupSetBits(event_group_, MAIN_EVENT_CHECK_NEW_VERSION_DONE);
            // Exit the loop if done checking new version
            break;
        }

        while (activation_suspended_) {
            vTaskDelay(pdMS_TO_TICKS(500));
        }

        display->SetStatus(Lang::Strings::ACTIVATION);
        // Activation code is shown to the user and waiting for the user to input
        if (ota.HasActivationCode()) {
            ShowActivationCode(ota.GetActivationCode(), ota.GetActivationMessage());
        }

        // This will block the loop until the activation is done or timeout
        for (int i = 0; i < 10; ++i) {
            while (activation_suspended_) {
                vTaskDelay(pdMS_TO_TICKS(500));
            }
            ESP_LOGI(TAG, "Activating... %d/%d", i + 1, 10);
            esp_err_t err = ota.Activate();
            if (err == ESP_OK) {
                pending_activation_code_.clear();
#ifdef HAVE_LVGL
                HomeScreen::RefreshStatusBar();
#endif
                xEventGroupSetBits(event_group_, MAIN_EVENT_CHECK_NEW_VERSION_DONE);
                break;
            } else if (err == ESP_ERR_TIMEOUT) {
                vTaskDelay(pdMS_TO_TICKS(3000));
            } else {
                vTaskDelay(pdMS_TO_TICKS(10000));
            }
            if (device_state_ == kDeviceStateIdle) {
                break;
            }
        }
    }
}

void Application::ShowActivationCode(const std::string& code, const std::string& message) {
    if (activation_suspended_) {
        return;
    }

    // OTA 激活：仅缓存验证码供状态栏展示，不 Alert、不播报数字音。
    pending_activation_code_ = code;
#ifdef HAVE_LVGL
    HomeScreen::RefreshStatusBar();
#endif
    ESP_LOGI(TAG, "Activation code ready for status bar (no TTS): %s (%s)",
             code.c_str(), message.c_str());
}

void Application::SetActivationSuspended(bool suspended) {
    activation_suspended_ = suspended;
    if (suspended) {
        DismissAlert();
        ESP_LOGI(TAG, "Activation suspended for stress test");
    } else {
        ESP_LOGI(TAG, "Activation resumed after stress test");
    }
}

bool Application::IsDeviceActivated() const {
    // starting / 联网 / OTA 中：尚未标记 boot_ready_
    if (!boot_ready_) {
        return false;
    }
    // 仍有激活码待绑定
    if (HasPendingActivation()) {
        return false;
    }
    // 激活流程进行中（含中途被切到其它态前的 activating）
    if (device_state_ == kDeviceStateActivating) {
        return false;
    }
    return true;
}

void Application::StopSystemAudioForStressTest() {
    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        protocol_->CloseAudioChannel();
    }

    if (device_state_ == kDeviceStateSpeaking) {
        AbortSpeaking(kAbortReasonNone);
    } else if (device_state_ == kDeviceStateListening && protocol_) {
        protocol_->SendStopListening();
    }

    audio_service_.EnableAudioTesting(false);
    audio_service_.EnableVoiceProcessing(false);
    audio_service_.EnableWakeWordDetection(false);
    audio_service_.ResetDecoder();

    for (int i = 0; i < 20 && !audio_service_.IsIdle(); ++i) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    if (device_state_ == kDeviceStateListening ||
        device_state_ == kDeviceStateSpeaking ||
        device_state_ == kDeviceStateConnecting) {
        SetDeviceState(kDeviceStateIdle);
    }

    DismissAlert();
    ESP_LOGI(TAG, "System audio stopped for stress test");
}

void Application::RestoreSystemAudioAfterStressTest() {
    // 唤醒词只属于语音 UI 会话；压力测试结束后由聊天/数字人页重新 SetVoiceUiDesired(true)。
    if (voice_ui_active_ && device_state_ == kDeviceStateIdle) {
        audio_service_.EnableWakeWordDetection(true);
    }
    ESP_LOGI(TAG, "System audio restored after stress test (voice_ui=%d)",
             voice_ui_active_ ? 1 : 0);
}

void Application::Alert(const char* status, const char* message, const char* emotion, const std::string_view& sound) {
    ESP_LOGW(TAG, "Alert [%s] %s: %s", emotion, status, message);
    auto display = Board::GetInstance().GetDisplay();
    display->SetStatus(status);
    display->SetEmotion(emotion);
    display->SetChatMessage("system", message);
    if (!sound.empty() && !activation_suspended_) {
        audio_service_.PlaySound(sound);
    }
}

void Application::DismissAlert() {
    if (device_state_ == kDeviceStateIdle) {
        auto display = Board::GetInstance().GetDisplay();
        display->SetStatus(Lang::Strings::STANDBY);
        display->SetEmotion("neutral");
        display->SetChatMessage("system", "");
    }
}

void Application::ToggleChatState() {
    if (device_state_ == kDeviceStateActivating) {
        // 激活中点按：回到 Idle，但不自动开唤醒词（需在语音 UI 会话内）。
        SetDeviceState(kDeviceStateIdle);
        return;
    } else if (device_state_ == kDeviceStateWifiConfiguring) {
        audio_service_.EnableAudioTesting(true);
        SetDeviceState(kDeviceStateAudioTesting);
        return;
    } else if (device_state_ == kDeviceStateAudioTesting) {
        audio_service_.EnableAudioTesting(false);
        SetDeviceState(kDeviceStateWifiConfiguring);
        return;
    }

    if (!voice_ui_active_) {
        ESP_LOGW(TAG, "ToggleChatState ignored: voice UI session inactive");
        return;
    }

    if (!protocol_) {
        ESP_LOGE(TAG, "Protocol not initialized");
        return;
    }

    if (device_state_ == kDeviceStateIdle) {
        Schedule([this]() {
            if (!voice_ui_active_ || !protocol_) {
                return;
            }
            if (!protocol_->IsAudioChannelOpened()) {
                SetDeviceState(kDeviceStateConnecting);
                if (!protocol_->OpenAudioChannel()) {
                    SetDeviceState(kDeviceStateIdle);
                    return;
                }
            }

            SetListeningMode(kListeningModeAutoStop);
        });
    } else if (device_state_ == kDeviceStateSpeaking) {
        Schedule([this]() {
            AbortSpeaking(kAbortReasonNone);
        });
    } else if (device_state_ == kDeviceStateListening) {
        Schedule([this]() {
            if (protocol_) {
                protocol_->CloseAudioChannel();
            }
        });
    }
}

void Application::StartListening() {
    if (device_state_ == kDeviceStateActivating) {
        SetDeviceState(kDeviceStateIdle);
        return;
    } else if (device_state_ == kDeviceStateWifiConfiguring) {
        audio_service_.EnableAudioTesting(true);
        SetDeviceState(kDeviceStateAudioTesting);
        return;
    }

    if (!voice_ui_active_) {
        ESP_LOGW(TAG, "StartListening ignored: voice UI session inactive");
        return;
    }

    if (!protocol_) {
        ESP_LOGE(TAG, "Protocol not initialized");
        return;
    }
    
    if (device_state_ == kDeviceStateIdle) {
        Schedule([this]() {
            if (!voice_ui_active_ || !protocol_) {
                return;
            }
            if (!protocol_->IsAudioChannelOpened()) {
                SetDeviceState(kDeviceStateConnecting);
                if (!protocol_->OpenAudioChannel()) {
                    SetDeviceState(kDeviceStateIdle);
                    return;
                }
            }

            SetListeningMode(kListeningModeManualStop);
        });
    } else if (device_state_ == kDeviceStateSpeaking) {
        Schedule([this]() {
            AbortSpeaking(kAbortReasonNone);
            SetListeningMode(kListeningModeManualStop);
        });
    }
}

void Application::StopListening() {
    if (device_state_ == kDeviceStateAudioTesting) {
        audio_service_.EnableAudioTesting(false);
        SetDeviceState(kDeviceStateWifiConfiguring);
        return;
    }

    const std::array<int, 3> valid_states = {
        kDeviceStateListening,
        kDeviceStateSpeaking,
        kDeviceStateIdle,
    };
    // If not valid, do nothing
    if (std::find(valid_states.begin(), valid_states.end(), device_state_) == valid_states.end()) {
        return;
    }

    Schedule([this]() {
        if (device_state_ == kDeviceStateListening) {
            protocol_->SendStopListening();
            SetDeviceState(kDeviceStateIdle);
        }
    });
}

void Application::Start() {
    auto& board = Board::GetInstance();
    SetDeviceState(kDeviceStateStarting);

    /* Setup the display */
    auto display = board.GetDisplay();

    // Print board name/version info
    display->SetChatMessage("system", SystemInfo::GetUserAgent().c_str());

    /* Setup the audio service */
    auto codec = board.GetAudioCodec();
    audio_service_.Initialize(codec);
    audio_service_.Start();

    AudioServiceCallbacks callbacks;
    callbacks.on_send_queue_available = [this]() {
        xEventGroupSetBits(event_group_, MAIN_EVENT_SEND_AUDIO);
    };
    callbacks.on_wake_word_detected = [this](const std::string& wake_word) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_WAKE_WORD_DETECTED);
    };
    callbacks.on_vad_change = [this](bool speaking) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_VAD_CHANGE);
    };
    audio_service_.SetCallbacks(callbacks);

    // OTA URL：NVS(wifi/ota_url) 为空则写入默认地址，非空则沿用 NVS
    {
        static constexpr const char* kDefaultOtaUrl = "https://api.tenclass.net/xiaozhi/ota/";
        Settings settings("wifi", true);
        std::string ota_url = settings.GetString("ota_url");
        if (ota_url.empty()) {
            ota_url = kDefaultOtaUrl;
            settings.SetString("ota_url", ota_url);
            ESP_LOGI(TAG, "OTA URL empty in NVS, wrote default: %s", ota_url.c_str());
        } else {
            ESP_LOGI(TAG, "OTA URL from NVS: %s", ota_url.c_str());
        }
    }

    // Start the main event loop task with priority 3
    xTaskCreate([](void* arg) {
        ((Application*)arg)->MainEventLoop();
        vTaskDelete(NULL);
    }, "main_event_loop", 2048 * 4, this, 3, &main_event_loop_task_handle_);

    /* Start the clock timer to update the status bar */
    esp_timer_start_periodic(clock_timer_handle_, 1000000);

    // 版本有效性确认（回滚保护）延后到网络/OTA 校验/协议真正可用之后，
    // 见 MarkFirmwareValid() 在 Start() 末尾与首次连接成功处的调用。
    Ota ota;

// #if CONFIG_ESP_HOSTED_ENABLED
//     /* Boot-time probe: C5 ESP-Hosted slave (WiFi coprocessor) present? */
//     ESP_LOGI(TAG, "C5 hosted check: connecting to slave...");
//     if (esp_hosted_connect_to_slave() == ESP_OK) {
//         esp_hosted_coprocessor_fwver_t fwver{};
//         uint32_t chip_id = 0;
//         char target_name[32] = {0};
//         if (esp_hosted_get_coprocessor_fwversion(&fwver) == ESP_OK) {
//             ESP_LOGI(TAG,
//                      "C5 hosted check: OK — FW %" PRIu32 ".%" PRIu32 ".%" PRIu32
//                      " (rev=%" PRId32 ")",
//                      fwver.major1, fwver.minor1, fwver.patch1, fwver.revision);
//         } else {
//             ESP_LOGW(TAG, "C5 hosted check: transport up, but fwversion RPC failed");
//         }
//         if (esp_hosted_get_cp_info(&chip_id, target_name, sizeof(target_name)) == ESP_OK) {
//             ESP_LOGI(TAG, "C5 hosted check: chip_id=0x%" PRIx32 " target=%s",
//                      chip_id, target_name[0] ? target_name : "(n/a)");
//         }
//     } else {
//         ESP_LOGE(TAG,
//                  "C5 hosted check: FAIL — slave not reachable "
//                  "(no hosted FW / SDIO / reset?)");
//         PlaySound(Lang::Sounds::OGG_ERR_REG);
//     }
// #endif

    /* Wait for the network to be ready */
    board.StartNetwork();
    // lwIP 就绪后再启用 UDP 诊断通道（提前创建 socket 会导致启动崩溃）。
    // 默认关闭：它会把设备状态广播到局域网，并给每行日志加一次格式化 +
    // 三次子串扫描。需要无线抓日志时在 menuconfig 里打开。
#if CONFIG_DIAG_UDP_LOG
    DiagLogEnableUdp(true);
#endif

    // Update the status bar immediately to show the network state
    display->UpdateStatusBar(true);

   
    // Check for new assets version
    // CheckAssetsVersion();

    // Check for new firmware version or get the MQTT broker address
    // Ota ota;
    CheckNewVersion(ota);
    //加载唤醒词模型
    GetAudioService().SetModelsList(esp_srmodel_init("model"));
    GetAudioService().EnableWakeWordDetection(false);
    // 唤醒词引擎预热必须在 SetModelsList 之后：此前 wake_word_ 还是 nullptr，
    // PrewarmWakeWordEngine() 直接 return，预热从未生效。模型约 2.9MB PSRAM +
    // 内部 RAM，趁开机内存干净时提前分配，避免播客等页面用完后碎片化导致失败/卡死。
    GetAudioService().PrewarmWakeWordEngine();
    // 模型就绪后再同步回声保护(AEC)偏好，避免处理器尚未初始化
    ApplyInterruptPreferenceFromNvs();

    // Initialize the protocol
    display->SetStatus(Lang::Strings::LOADING_PROTOCOL);

    // Add MCP common tools before initializing the protocol
    auto& mcp_server = McpServer::GetInstance();
    mcp_server.AddCommonTools();
    mcp_server.AddUserOnlyTools();

    if (ota.HasMqttConfig()) {
        protocol_ = std::make_unique<MqttProtocol>();
    } else if (ota.HasWebsocketConfig()) {
        protocol_ = std::make_unique<WebsocketProtocol>();
    } else {
        ESP_LOGW(TAG, "No protocol specified in the OTA config, using MQTT");
        protocol_ = std::make_unique<MqttProtocol>();
    }

    protocol_->OnConnected([this]() {
        if (shutting_down_.load(std::memory_order_acquire)) {
            return;
        }
        DismissAlert();
        // MQTT 等首次连上服务端即视为协议可用，补做版本有效性确认（回滚保护）。
        MarkFirmwareValid("protocol connected");
    });

    protocol_->OnNetworkError([this](const std::string& message) {
        if (shutting_down_.load(std::memory_order_acquire)) {
            return;
        }
        last_error_message_ = message;
        xEventGroupSetBits(event_group_, MAIN_EVENT_ERROR);
    });
    protocol_->OnDisconnected([this]() {
        if (shutting_down_.load(std::memory_order_acquire)) {
            return;
        }
        // 通道中途断开时如果仍停在 listening，麦克风会一直往空通道推流，
        // 表现为“聆听中但说话没反应”。这里统一退回 idle，等自动重连。
        Schedule([this]() {
            if (device_state_ != kDeviceStateListening &&
                device_state_ != kDeviceStateSpeaking) {
                // 会话结束、服务器关通道：顺手给下一次唤醒预热。
                PrewarmAudioChannel();
                return;
            }
            auto display = Board::GetInstance().GetDisplay();
            display->SetChatMessage("system", "");
            abort_suppress_until_us_ = 0;
            aborted_ = false;
            SetDeviceState(kDeviceStateIdle);
            PrewarmAudioChannel();
        });
    });
    protocol_->OnIncomingAudio([this](std::unique_ptr<AudioStreamPacket> packet) {
        if (shutting_down_.load(std::memory_order_acquire)) {
            return;
        }
        if (aborted_) {
            // 抑制窗过期就恢复接收，避免 aborted_ 永久为真把下行音频全丢掉。
            if (esp_timer_get_time() >= abort_suppress_until_us_.load()) {
                aborted_ = false;
            } else {
                return;
            }
        }
        if (device_state_ == kDeviceStateSpeaking) {
            packet->generation = audio_service_.GetPlaybackGeneration();
            audio_service_.PushPacketToDecodeQueue(std::move(packet));
        }
    });
    protocol_->OnAudioChannelOpened([this, codec, &board]() {
        if (shutting_down_.load(std::memory_order_acquire)) {
            return;
        }
        board.SetPowerSaveMode(false);
        // 音频通道成功打开说明握手/协议链路健康；若 Start() 阶段协议未起来，这里兜底确认版本。
        MarkFirmwareValid("audio channel opened");
        if (protocol_->server_sample_rate() != codec->output_sample_rate()) {
            ESP_LOGW(TAG, "Server sample rate %d does not match device output sample rate %d, resampling may cause distortion",
                protocol_->server_sample_rate(), codec->output_sample_rate());
        }
    });
    protocol_->OnAudioChannelClosed([this, &board]() {
        if (shutting_down_.load(std::memory_order_acquire)) {
            return;
        }
        board.SetPowerSaveMode(true);
        Schedule([this]() {
            auto display = Board::GetInstance().GetDisplay();
            display->SetChatMessage("system", "");
            abort_suppress_until_us_ = 0;
            aborted_ = false;
            SetDeviceState(kDeviceStateIdle);
        });
    });
    protocol_->OnIncomingJson([this, display](const cJSON* root) {
        if (shutting_down_.load(std::memory_order_acquire)) {
            return;
        }
        // Parse JSON data
        auto type = cJSON_GetObjectItem(root, "type");
        if (!cJSON_IsString(type)) {
            ESP_LOGW(TAG, "Incoming JSON missing string type");
            return;
        }
        if (strcmp(type->valuestring, "tts") == 0) {
            auto state = cJSON_GetObjectItem(root, "state");
            if (!cJSON_IsString(state)) {
                ESP_LOGW(TAG, "tts message missing string state");
                return;
            }
            if (strcmp(state->valuestring, "start") == 0) {
                Schedule([this, display]() {
                    if (esp_timer_get_time() < abort_suppress_until_us_.load() &&
                        stale_starts_ignored_.fetch_add(1) == 0) {
                        // 本地打断后服务端可能还在发旧 TTS，只丢这一条迟到的 start；
                        // 之后再来的 start 视为新一轮回答，必须放行，否则用户
                        // 打断后紧接着的追问会静默无响应。
                        ESP_LOGW(TAG, "ignore stale tts start after abort");
                        return;
                    }
                    display->BeginAssistantRound();
                    aborted_ = false;
                    if (device_state_ == kDeviceStateIdle || device_state_ == kDeviceStateListening) {
                        SetDeviceState(kDeviceStateSpeaking);
                    }
                });
            } else if (strcmp(state->valuestring, "stop") == 0) {
                Schedule([this]() {
                    if (device_state_ == kDeviceStateSpeaking) {
                        if (listening_mode_ == kListeningModeManualStop) {
                            SetDeviceState(kDeviceStateIdle);
                        } else {
                            SetDeviceState(kDeviceStateListening);
                        }
                    }
                });
            } else if (strcmp(state->valuestring, "sentence_start") == 0) {
                auto text = cJSON_GetObjectItem(root, "text");
                if (cJSON_IsString(text)) {
                    ESP_LOGI(TAG, "<< %s", text->valuestring);
                    Schedule([this, display, message = std::string(text->valuestring)]() {
                        display->SetChatMessage("assistant", message.c_str());
                    });
                }
            }
        } else if (strcmp(type->valuestring, "stt") == 0) {
            auto text = cJSON_GetObjectItem(root, "text");
            if (cJSON_IsString(text)) {
                ESP_LOGI(TAG, ">> %s", text->valuestring);
                Schedule([this, display, message = std::string(text->valuestring)]() {
                    display->SetChatMessage("user", message.c_str());
                });
#ifdef HAVE_LVGL
                // 语音直达：只有完整说出「打开 XXX」这类指令才切页面。
                // 聊天里随便出现"游戏""相机"两个字不该把用户甩到别的应用。
                std::string user_text(text->valuestring);
                const bool negative =
                    user_text.find("不要") != std::string::npos ||
                    user_text.find("不用") != std::string::npos ||
                    user_text.find("不想") != std::string::npos ||
                    user_text.find("别") != std::string::npos ||
                    user_text.find("停止") != std::string::npos ||
                    user_text.find("关掉") != std::string::npos;

                // 1) 宠物动作指令：只在宠物页前台时生效。
                struct MotionKeyword {
                    const char* keyword;
                    const char* motion;
                };
                static const MotionKeyword kMotionKeywords[] = {
                    {"跺跺脚", "stomp"}, {"跺脚", "stomp"}, {"跺个脚", "stomp"},
                    {"跳一下", "hop"},   {"跳一跳", "hop"},
                    {"挥挥手", "wave"},  {"挥个手", "wave"},
                    {"伸懒腰", "stretch"},
                    {"睡一觉", "sleep"}, {"睡觉", "sleep"},
                    {"爱心眼", "heart"}, {"星星眼", "heart"},
                    {"眨个眼", "wink"},  {"眨眨眼", "wink"},
                };
                if (!negative && PetScreen::IsActive()) {
                    for (const auto& item : kMotionKeywords) {
                        if (user_text.find(item.keyword) != std::string::npos) {
                            ESP_LOGI(TAG, "local intent: pet motion %s",
                                     item.motion);
                            const std::string motion(item.motion);
                            Schedule([motion]() {
                                PetScreen::PlayMotionById(motion.c_str());
                            });
                            break;
                        }
                    }
                }

                // 2) 打开模块：动词 + 模块名，且模块名要紧跟动词。
                struct ModuleKeyword {
                    const char* keyword;
                    const char* module_id;
                };
                static const ModuleKeyword kModuleKeywords[] = {
                    {"计算器", "calculator"},
                    {"2048", "2048"},         {"游戏", "2048"},
                    {"相机", "camera"},       {"拍照", "camera"},      {"照相", "camera"},
                    {"网络配置", "wifi"},     {"配网", "wifi"},        {"联网设置", "wifi"},
                    {"存储卡", "sd"},         {"SD卡", "sd"},
                    {"主题", "theme"},
                    {"设置", "settings"},
                    {"一丢播客", "podcast"},  {"播客", "podcast"},     {"听播客", "podcast"},
                    {"一丢电台", "radio"},    {"电台", "radio"},        {"广播", "radio"},   {"收音机", "radio"},
                    {"一丢口语", "oral"},     {"口语", "oral"},        {"对话练习", "oral"},
                    {"一丢英语", "english"},  {"英语", "english"},     {"单词", "english"},
                    {"一丢宠物", "pet"},      {"宠物", "pet"},         {"陪陪我", "pet"},
                    {"打卡丢", "checkin"},   {"打卡", "checkin"},
                    {"数学丢", "math"},      {"数学", "math"},
                    {"计划丢", "plan"},      {"计划", "plan"},
                };
                static const char* kOpenVerbs[] = {
                    "帮我打开", "打开", "进入", "启动", "切到", "切换到"};
                static const char* kFillers[] = {"一下", "一个", "个", "下", "那个",
                                                 "这个"};
                const char* target_module = nullptr;
                if (!negative) {
                    for (const char* verb : kOpenVerbs) {
                        const size_t verb_pos = user_text.find(verb);
                        if (verb_pos == std::string::npos) {
                            continue;
                        }
                        std::string rest =
                            user_text.substr(verb_pos + std::strlen(verb));
                        bool changed = true;
                        while (changed) {
                            changed = false;
                            while (!rest.empty() &&
                                   (rest.front() == ' ' || rest.front() == '，' ||
                                    rest.front() == '、' || rest.front() == '“')) {
                                rest.erase(rest.begin());
                                changed = true;
                            }
                            for (const char* filler : kFillers) {
                                if (rest.rfind(filler, 0) == 0) {
                                    rest.erase(0, std::strlen(filler));
                                    changed = true;
                                }
                            }
                        }
                        const char* best = nullptr;
                        size_t best_len = 0;
                        for (const auto& item : kModuleKeywords) {
                            const size_t len = std::strlen(item.keyword);
                            if (len > best_len && rest.rfind(item.keyword, 0) == 0) {
                                best = item.module_id;
                                best_len = len;
                            }
                        }
                        if (best != nullptr) {
                            target_module = best;
                            break;
                        }
                    }
                }
                if (target_module != nullptr) {
                    const std::string module_id(target_module);
                    if (module_id == "pet" && PetScreen::IsActive()) {
                        ESP_LOGI(TAG, "local intent: already on pet");
                    } else {
                        Schedule([this, module_id]() {
                            ESP_LOGI(TAG, "local intent: open %s",
                                     module_id.c_str());
                            if (device_state_ == kDeviceStateSpeaking) {
                                AbortSpeaking(kAbortReasonNone);
                            } else if (protocol_ &&
                                       protocol_->IsAudioChannelOpened()) {
                                protocol_->SendStopListening();
                            }
                            HomeScreen::RequestOpenModuleById(
                                module_id.c_str());
                        });
                    }
                }
#endif
            }
        } else if (strcmp(type->valuestring, "abort") == 0) {
            // 服务端主动下发中断：停播放并切回聆听（对应方案中的 server→device abort）。
            ESP_LOGI(TAG, "server abort received");
            Schedule([this]() {
                if (device_state_ == kDeviceStateSpeaking) {
                    aborted_ = true;
                    // 服务端主动中断：丢掉尚未播放完的 TTS 队列并进入聆听。
                    audio_service_.ClearPlaybackQueue();
                    SetListeningMode(kListeningModeAutoStop);
                }
            });
        } else if (strcmp(type->valuestring, "llm") == 0) {
            auto emotion = cJSON_GetObjectItem(root, "emotion");
            if (cJSON_IsString(emotion)) {
                Schedule([this, display, emotion_str = std::string(emotion->valuestring)]() {
                    display->SetEmotion(emotion_str.c_str());
                });
            }
        } else if (strcmp(type->valuestring, "mcp") == 0) {
            auto payload = cJSON_GetObjectItem(root, "payload");
            if (cJSON_IsObject(payload)) {
                McpServer::GetInstance().ParseMessage(payload);
            }
        } else if (strcmp(type->valuestring, "system") == 0) {
            auto command = cJSON_GetObjectItem(root, "command");
            if (cJSON_IsString(command)) {
                ESP_LOGI(TAG, "System command: %s", command->valuestring);
                if (strcmp(command->valuestring, "reboot") == 0) {
                    // Do a reboot if user requests a OTA update
                    Schedule([this]() {
                        // 服务器下发的 reboot 指令（可能是设备端配置里的待执行命令）
                        Reboot("server_command_reboot");
                    });
                } else {
                    ESP_LOGW(TAG, "Unknown system command: %s", command->valuestring);
                }
            }
        } else if (strcmp(type->valuestring, "alert") == 0) {
            auto status = cJSON_GetObjectItem(root, "status");
            auto message = cJSON_GetObjectItem(root, "message");
            auto emotion = cJSON_GetObjectItem(root, "emotion");
            if (cJSON_IsString(status) && cJSON_IsString(message) && cJSON_IsString(emotion)) {
                Alert(status->valuestring, message->valuestring, emotion->valuestring, Lang::Sounds::OGG_VIBRATION);
            } else {
                ESP_LOGW(TAG, "Alert command requires status, message and emotion");
            }
#if CONFIG_RECEIVE_CUSTOM_MESSAGE
        } else if (strcmp(type->valuestring, "custom") == 0) {
            auto payload = cJSON_GetObjectItem(root, "payload");
            ESP_LOGI(TAG, "Received custom message: %s", cJSON_PrintUnformatted(root));
            if (cJSON_IsObject(payload)) {
                Schedule([this, display, payload_str = std::string(cJSON_PrintUnformatted(payload))]() {
                    display->SetChatMessage("system", payload_str.c_str());
                });
            } else {
                ESP_LOGW(TAG, "Invalid custom message format: missing payload");
            }
#endif
        } else {
            ESP_LOGW(TAG, "Unknown message type: %s", type->valuestring);
        }
    });
    bool protocol_started = protocol_->Start();

    SystemInfo::PrintHeapStats();
    // 启动流水线完成（联网/OTA/激活/协议）后才标记就绪；勿把 starting 或中途 Idle 当已激活
    boot_ready_ = true;
    SetDeviceState(kDeviceStateIdle);

    has_server_time_ = ota.HasServerTime();
    if (protocol_started) {
        // 网络已就绪、OTA 校验通过且协议已启动：健康运行，取消回滚保护。
        MarkFirmwareValid("startup healthy");
        std::string message = std::string(Lang::Strings::VERSION) + ota.GetCurrentVersion();
        display->ShowNotification(message.c_str());
        display->SetChatMessage("system", "");
        // Play the success sound to indicate the device is ready
        // audio_service_.PlaySound(Lang::Sounds::OGG_SUCCESS);
    }
}

// Add a async task to MainLoop
void Application::Schedule(std::function<void()> callback) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // 重启/销毁协议期间不再接收新任务，避免 teardown 之后仍有回调访问已释放对象。
        if (shutting_down_.load(std::memory_order_acquire)) {
            ESP_LOGD(TAG, "Schedule dropped: application is shutting down");
            return;
        }
        main_tasks_.push_back(std::move(callback));
    }
    xEventGroupSetBits(event_group_, MAIN_EVENT_SCHEDULE);
}

// The Main Event Loop controls the chat state and websocket connection
// If other tasks need to access the websocket or chat state,
// they should use Schedule to call this function
void Application::MainEventLoop() {
    while (true) {
        auto bits = xEventGroupWaitBits(event_group_, MAIN_EVENT_SCHEDULE |
            MAIN_EVENT_SEND_AUDIO |
            MAIN_EVENT_WAKE_WORD_DETECTED |
            MAIN_EVENT_VAD_CHANGE |
            MAIN_EVENT_BARGE_IN |
            MAIN_EVENT_CLOCK_TICK |
            MAIN_EVENT_ERROR, pdTRUE, pdFALSE, portMAX_DELAY);

        if (bits & MAIN_EVENT_ERROR) {
            SetDeviceState(kDeviceStateIdle);
            Alert(Lang::Strings::ERROR, last_error_message_.c_str(), "circle_xmark", Lang::Sounds::OGG_EXCLAMATION);
        }

        if (bits & MAIN_EVENT_SEND_AUDIO) {
            while (auto packet = audio_service_.PopPacketFromSendQueue()) {
                if (protocol_ && !protocol_->SendAudio(std::move(packet))) {
                    break;
                }
            }
        }

        if (bits & MAIN_EVENT_WAKE_WORD_DETECTED) {
            if (voice_ui_active_) {
                OnWakeWordDetected();
            }
        }

        if (bits & MAIN_EVENT_BARGE_IN) {
            const bool barge_in_pending =
                g_barge_in_pending.exchange(false, std::memory_order_relaxed);
            if (barge_in_pending) {
                OralScreen::RequestInterrupt();
            }
            if (barge_in_pending && device_state_ == kDeviceStateSpeaking &&
                aec_mode_ != kAecOff && kBargeInByVad) {
                ESP_LOGI(TAG, "local VAD barge-in, abort speaking");
                audio_service_.SetVoiceUploadMuted(false);
                // 只有经过 AEC 的唤醒词引擎（AfeWakeWord）的预录才是干净人声；
                // CustomWakeWord 缓存的是原始 mic，含播放期 TTS 回声，直接补发会污染 ASR。
                audio_service_.SetBargeInVad(false, nullptr, audio_service_.IsAfeWakeWord());
                audio_service_.AbortPlaybackGeneration();
                AbortSpeaking(kAbortReasonNone);
                SetListeningMode(kListeningModeAutoStop);
                if (protocol_) {
                    protocol_->SendStartListening(listening_mode_);
                }
            }
        }

        if (bits & MAIN_EVENT_VAD_CHANGE) {
            if (device_state_ == kDeviceStateListening) {
                auto led = Board::GetInstance().GetLed();
                led->OnStateChanged();
            } else if (kBargeInByVad &&
                       device_state_ == kDeviceStateSpeaking &&
                       aec_mode_ == kAecOnDeviceSide &&
                       audio_service_.IsAudioProcessorRunning() &&
                       esp_timer_get_time() >= barge_in_ready_at_us_ &&
                       audio_service_.IsVoiceDetected()) {
                // 本地 VAD 只会在 AEC 之后检测到外部语音时触发；
                // 立即停止本轮 TTS 并转入聆听，不再依赖服务端判断。
                ESP_LOGI(TAG, "barge-in detected, abort speaking");
                AbortSpeaking(kAbortReasonNone);
                SetListeningMode(kListeningModeAutoStop);
            }
        }

        if (bits & MAIN_EVENT_SCHEDULE) {
            std::unique_lock<std::mutex> lock(mutex_);
            auto tasks = std::move(main_tasks_);
            lock.unlock();
            for (auto& task : tasks) {
                task();
            }
        }

        if (bits & MAIN_EVENT_CLOCK_TICK) {
            clock_ticks_++;
            auto display = Board::GetInstance().GetDisplay();
            display->UpdateStatusBar();
        
            // Print the debug info every 10 seconds
            if (clock_ticks_ % 10 == 0) {
                // SystemInfo::PrintTaskCpuUsage(pdMS_TO_TICKS(1000));
                // SystemInfo::PrintTaskList();
                SystemInfo::PrintHeapStats();
            }
        }
    }
}

void Application::OnWakeWordDetected() {
    if (!voice_ui_active_ || !protocol_) {
        return;
    }

    if (device_state_ == kDeviceStateIdle) {
        audio_service_.EncodeWakeWord();

        if (!protocol_->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            if (!protocol_->OpenAudioChannel()) {
                if (voice_ui_active_) {
                    audio_service_.EnableWakeWordDetection(true);
                }
                SetDeviceState(kDeviceStateIdle);
                return;
            }
        }

        auto wake_word = audio_service_.GetLastWakeWord();
        ESP_LOGI(TAG, "Wake word detected: %s", wake_word.c_str());
#if CONFIG_SEND_WAKE_WORD_DATA
        // Encode and send the wake word data to the server
        while (auto packet = audio_service_.PopWakeWordPacket()) {
            protocol_->SendAudio(std::move(packet));
        }
        // Set the chat state to wake word detected
        protocol_->SendWakeWordDetected(wake_word);
        SetListeningMode(kListeningModeAutoStop);
#else
        SetListeningMode(kListeningModeAutoStop);
        // Play the pop up sound to indicate the wake word is detected
        audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);
#endif
    } else if (device_state_ == kDeviceStateSpeaking) {
        // 打断开启时，播放中听到唤醒词立即停止本轮回答并进入聆听。
        if (aec_mode_ != kAecOff) {
            ESP_LOGI(TAG, "wake word during speaking, interrupt");
            audio_service_.SetVoiceUploadMuted(false);
            // 同上：CustomWakeWord 无 AEC，预录里是 TTS 回声 + 唤醒词本身，
            // 补发会让服务端把回声转成用户语音；只对 AEC 唤醒词引擎补发预录。
            audio_service_.SetBargeInVad(false, nullptr, audio_service_.IsAfeWakeWord());
            audio_service_.AbortPlaybackGeneration();
            AbortSpeaking(kAbortReasonNone);
            SetListeningMode(kListeningModeAutoStop);
            if (protocol_) {
                protocol_->SendStartListening(listening_mode_);
            }
        }
    } else if (device_state_ == kDeviceStateActivating) {
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::AbortSpeaking(AbortReason reason) {
    ESP_LOGI(TAG, "Abort speaking");
    aborted_ = true;
    // 1.2s 足够挡住被中断那轮的残留 TTS 包；原来 2.5s 会把用户打断后
    // 很快就到达的新一轮回答也一起吞掉。
    abort_suppress_until_us_ = esp_timer_get_time() + 1200000;
    stale_starts_ignored_ = 0;
    // 真正打断必须立刻停掉尚未播完的 TTS（清空解码/播放队列并重置解码器）。
    // 正常播完的 tts stop 不走这里，所以不会截断尾音；打断路径（本地 VAD、
    // 唤醒词、按键、切页等）统一在此清队列。
    audio_service_.ClearPlaybackQueue();
    if (protocol_) {
        protocol_->SendAbortSpeaking(reason);
    }
}

void Application::SetListeningMode(ListeningMode mode) {
    listening_mode_ = mode;
    SetDeviceState(kDeviceStateListening);
}

void Application::SetDeviceState(DeviceState state) {
    if (device_state_ == state) {
        return;
    }
    
    clock_ticks_ = 0;
    auto previous_state = device_state_;
    device_state_ = state;

    // 语音会话优先：开始听说时停掉播客，避免同时开两套音频链路。
    if (state == kDeviceStateListening || state == kDeviceStateSpeaking) {
        if (!api_gate::IsVoiceActive()) {
            PodcastPlayer::Stop();
        }
        api_gate::BeginVoice();
    } else if (state == kDeviceStateIdle) {
        api_gate::EndVoice();
    }
    ESP_LOGI(TAG, "STATE: %s", STATE_STRINGS[device_state_]);

    // Send the state change event
    DeviceStateEventManager::GetInstance().PostStateChangeEvent(previous_state, state);

    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto led = board.GetLed();
    led->OnStateChanged();
    switch (state) {
        case kDeviceStateUnknown:
        case kDeviceStateIdle:
            display->SetStatus(Lang::Strings::STANDBY);
            display->SetEmotion("neutral");
            audio_service_.SetBargeInActive(false);
            audio_service_.SetBargeInVad(false, nullptr);
            // 回到待机前丢弃上一轮的预录，避免下次唤醒/打断时夹带旧音频。
            audio_service_.ClearBargeInPreroll();
            audio_service_.SetVoiceUploadMuted(false);
            audio_service_.SetSelfAecReference(false);
            audio_service_.EnableVoiceProcessing(false);
            // 唤醒词仅在聊天/数字人会话内开启；桌面必须 Release 掉 AFE。
            if (voice_ui_active_) {
                audio_service_.EnableWakeWordDetection(true);
            } else {
                audio_service_.EnableWakeWordDetection(false);
                audio_service_.ReleaseWakeWordEngine();
            }
            break;
        case kDeviceStateConnecting:
            display->SetStatus(Lang::Strings::CONNECTING);
            display->SetEmotion("neutral");
            display->SetChatMessage("system", "");
            break;
        case kDeviceStateListening: {
            display->SetStatus(Lang::Strings::LISTENING);
            display->SetEmotion("neutral");
            // 打断后进入聆听：继续保留通信 AFE 与自供参考，仅关闭打断门限；
            // 恢复正常上行与人声判定，等待用户说话。
            audio_service_.SetVoiceUploadMuted(false);
            audio_service_.SetBargeInVad(false, nullptr);
            audio_service_.SetSelfAecReference(false);
            audio_service_.SetBargeInActive(false);
            if (aec_mode_ == kAecOnDeviceSide) {
                audio_service_.GetAudioProcessor()->SetEchoGate(false);
            }

            // 从 Speaking（本地打断）进入 Listening 时 AFE 已在运行，
            // 仍需补发 listen start，否则服务端不会开始接收本轮语音。
            bool need_start_listening = (previous_state == kDeviceStateSpeaking);
            if (previous_state == kDeviceStateSpeaking ||
                !audio_service_.IsAudioProcessorRunning()) {
                need_start_listening = true;
                // 正常 TTS 播完（服务端下发 tts stop）从 Speaking 转入 Listening 时，
                // 播放队列里还排着最后一段尾音，ResetDecoder 会把尾音直接截断。
                // 因此从 Speaking 进入时不重置解码器；真正打断路径（AbortSpeaking /
                // 服务端 abort / 唤醒词打断）已在切换状态前清空播放队列。
                audio_service_.EnableVoiceProcessing(
                    true, /*reset_decoder=*/previous_state != kDeviceStateSpeaking);
                audio_service_.EnableWakeWordDetection(false);
            }
            // 进入聆听后丢弃上一段播放期/唤醒期的预录（等唤醒词已停，避免清完又被补几帧），
            // 防止下一轮打断时把旧音频补发出去。
            audio_service_.ClearBargeInPreroll();
            if (need_start_listening && protocol_) {
                protocol_->SendStartListening(listening_mode_);
            }
            break;
        }
        case kDeviceStateSpeaking:
            display->SetStatus(Lang::Strings::SPEAKING);

            // 该模组的 AEC 参考通道无法消掉外放回声，通信 AFE 的 VAD 会把
            // 自己的声音当成用户语音，导致每句话都被自己打断。
            // 因此播放 TTS 时只保留唤醒词引擎（带 AEC）：
            // 用户说“你好一丢”即可打断，且不会被任意回声误触发。
            if (aec_mode_ != kAecOff) {
                // 本机 AEC 参考通道无效（ref 恒为 0），全双工上行必然把扬声器
                // 回声送给服务端并触发误打断。因此播放 TTS 时不上行麦克风，
                // 但唤醒词 AFE 同样依赖 R 通道做 AEC；把实际播放 PCM 注入参考
                // 通道，外放时说“你好一丢”才能被检测到并打断本轮回答。
                audio_service_.SetVoiceUploadMuted(true);
                audio_service_.SetSelfAecReference(true);
                audio_service_.SetSelfAecDelayMs(kSelfAecDelayMs);
                audio_service_.GetAudioProcessor()->SetEchoGate(false);
                // 播放期即“打断窗口”。当前半双工模式下通信 AFE 已停、上行静音，
                // OnOutput 的本地预录（上限 300ms）不会真正填数据；置位主要是让
                // ClearBargeInPreroll/SetBargeInActive 的预录状态保持一致，若以后
                // 恢复播放期通信 AFE 双讲，这里可直接生效。
                audio_service_.SetBargeInActive(true);
                barge_in_ready_at_us_ = esp_timer_get_time() + 1200000;
                audio_service_.EnableVoiceProcessing(false);
                audio_service_.EnableWakeWordDetection(true);
                if (kBargeInByVad) {
                    g_barge_in_pending.store(false, std::memory_order_relaxed);
                    g_barge_in_app.store(this, std::memory_order_release);
                    audio_service_.SetBargeInVad(true, nullptr);
                }
            } else {
                audio_service_.SetVoiceUploadMuted(false);
                audio_service_.SetSelfAecReference(false);
                audio_service_.GetAudioProcessor()->SetEchoGate(false);
                audio_service_.SetBargeInActive(false);
                audio_service_.EnableVoiceProcessing(false);
                audio_service_.EnableWakeWordDetection(false);
                audio_service_.SetBargeInVad(false, nullptr);
            }
            break;
        default:
            // Do nothing
            break;
    }

#ifdef HAVE_LVGL
    ChatScreen::RefreshDeviceState();
#endif
}

// 真正的串行收尾：只在主循环（或主循环投递的任务）里执行，
// 保证 protocol_ / audio_service_ 的销毁不会与主循环其它任务并发。
void Application::RunRebootTeardown(const std::string& reason) {
    ESP_LOGI(TAG, "Rebooting... (reason=%s)", reason.c_str());
    ESP_LOGW(TAG, "REBOOT_REASON=application_reboot");
    RebootReason::Set(reason.c_str());
    // 重启前关背光，避免过渡花屏/蓝屏；不写 NVS，下次启动仍按原亮度恢复。
    if (Backlight* bl = Board::GetInstance().GetBacklight()) {
        bl->SetBrightness(0, false);
    }
    // 销毁协议前清空待执行的主循环任务，避免协议释放后仍有任务访问 protocol_。
    {
        std::lock_guard<std::mutex> lock(mutex_);
        main_tasks_.clear();
    }
    // Disconnect the audio channel
    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        protocol_->CloseAudioChannel();
    }
    protocol_.reset();
    audio_service_.Stop();

    // 等待背光渐暗（SetBrightness 约 5ms/级）后再重启
    vTaskDelay(pdMS_TO_TICKS(1200));
    // 重启前把网络栈和 NVS 写队列停干净。
    // 真机崩溃现场（2026-12-10 添加 WiFi 后）：
    //   network config done -> Rebooting -> esp_restart
    //   -> Cache_WriteBack_All 里 Store access fault, MTVAL=0x3ff1009c
    // 本机代码跑在 PSRAM XIP 上（CONFIG_SPIRAM_XIP_FROM_PSRAM=y），
    // 刚连上 WiFi 时 WiFi 栈/PBUF 仍活跃，cache 回写会撞到异常映射。
    {
        wifi_mode_t mode = WIFI_MODE_NULL;
        if (esp_wifi_get_mode(&mode) == ESP_OK && mode != WIFI_MODE_NULL) {
            esp_wifi_disconnect();
            vTaskDelay(pdMS_TO_TICKS(120));
            esp_wifi_stop();
            ESP_LOGI(TAG, "wifi stopped before restart");
        }
    }
    esp_netif_sntp_deinit();
    Settings::Flush(2000);

    esp_restart();
}

void Application::Reboot(const char* reason) {
    const char* reason_ptr = (reason != nullptr) ? reason : "application_reboot";
    const std::string reason_str(reason_ptr);

    bool already_committed = false;
    {
        std::unique_lock<std::mutex> lock(reboot_mutex_);
        if (reboot_committed_) {
            already_committed = true;
        } else {
            // 远程驱动的重启在"连续短命重启"期间直接忽略，避免风暴
            // （真机现象：连上 WiFi 后自己重启几遍才恢复）。
            const bool remote_driven =
                (std::strcmp(reason_ptr, "server_command_reboot") == 0 ||
                 std::strcmp(reason_ptr, "mcp_self_reboot") == 0);
            if (remote_driven && RebootStorm::ShouldSuppress()) {
                ESP_LOGW(TAG, "reboot suppressed (reason=%s, storm guard active)",
                         reason_ptr);
                return;
            }
            RebootStorm::NoteReboot();
            reboot_committed_ = true;
            // 先置原子关闭标志：协议回调/新 Schedule 立即失效，主循环随后串行收尾。
            shutting_down_.store(true, std::memory_order_release);
        }
    }

    if (already_committed) {
        // 另一个任务已经提交重启。若当前就在主循环，必须由主循环接管收尾，
        // 否则主循环在这里等待而投递的 teardown 无人执行，会卡死。
        if (main_event_loop_task_handle_ == nullptr ||
            xTaskGetCurrentTaskHandle() == main_event_loop_task_handle_) {
            ESP_LOGW(TAG, "Reboot already committed, main loop takes over teardown (reason=%s)",
                     reason_ptr);
            RunRebootTeardown(reason_str);
            return;
        }
        // 非主循环任务不能继续执行后续业务逻辑，等主循环完成重启。
        ESP_LOGW(TAG, "Reboot already in progress, waiting for restart (reason=%s)",
                 reason_ptr);
        while (true) {
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    }

    if (main_event_loop_task_handle_ == nullptr ||
        xTaskGetCurrentTaskHandle() == main_event_loop_task_handle_) {
        // 主循环自身发起的重启：同线程直接串行 teardown。
        RunRebootTeardown(reason_str);
        return;
    }

    // 非主循环线程（网络切换 worker、启动期 OTA 等）不能直接 protocol_.reset()，
    // 投递到主循环执行 teardown；当前任务阻塞等待重启，避免继续使用即将销毁的对象。
    ESP_LOGI(TAG, "Reboot requested from non-main task, dispatch teardown to main loop");
    {
        std::lock_guard<std::mutex> lock(mutex_);
        main_tasks_.push_back([this, reason_str]() {
            RunRebootTeardown(reason_str);
        });
    }
    xEventGroupSetBits(event_group_, MAIN_EVENT_SCHEDULE);
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

bool Application::UpgradeFirmware(Ota& ota, const std::string& url) {
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();

    std::string upgrade_url = url.empty() ? ota.GetFirmwareUrl() : url;
    std::string version_info = url.empty() ? ota.GetFirmwareVersion() : "(Manual upgrade)";

    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        ESP_LOGI(TAG, "Closing audio channel before firmware upgrade");
        protocol_->CloseAudioChannel();
    }
    ESP_LOGI(TAG, "Starting firmware upgrade from URL: %s", upgrade_url.c_str());

    SetDeviceState(kDeviceStateUpgrading);

#ifdef HAVE_LVGL
    std::string version_line = std::string(Lang::Strings::NEW_VERSION) + version_info;
    OtaScreen::Show(version_line.c_str());
#else
    Alert(Lang::Strings::OTA_UPGRADE, Lang::Strings::UPGRADING, "download", Lang::Sounds::OGG_UPGRADE);
    vTaskDelay(pdMS_TO_TICKS(1000));
    std::string message = std::string(Lang::Strings::NEW_VERSION) + version_info;
    display->SetChatMessage("system", message.c_str());
#endif

    board.SetPowerSaveMode(false);
    audio_service_.Stop();
    vTaskDelay(pdMS_TO_TICKS(300));

    bool upgrade_success = ota.StartUpgradeFromUrl(upgrade_url, [](int progress, size_t downloaded, size_t total, size_t speed) {
#ifdef HAVE_LVGL
        OtaScreen::Update(progress, downloaded, total, speed);
#else
        (void)progress;
        (void)downloaded;
        (void)total;
        (void)speed;
#endif
    });

    if (!upgrade_success) {
        ESP_LOGE(TAG, "Firmware upgrade failed, restarting audio service and continuing operation...");
#ifdef HAVE_LVGL
        OtaScreen::Dismiss();
#endif
        audio_service_.Start();
        board.SetPowerSaveMode(true);
        Alert(Lang::Strings::ERROR, Lang::Strings::UPGRADE_FAILED, "circle_xmark", Lang::Sounds::OGG_EXCLAMATION);
        vTaskDelay(pdMS_TO_TICKS(3000));
        return false;
    }

    ESP_LOGI(TAG, "Firmware upgrade successful, rebooting...");
#ifdef HAVE_LVGL
    OtaScreen::SetStatusMessage("升级成功，即将重启...");
#else
    display->SetChatMessage("system", "Upgrade successful, rebooting...");
#endif
    vTaskDelay(pdMS_TO_TICKS(1000));
    Reboot("ota_upgrade_done");
    return true;
}

void Application::WakeWordInvoke(const std::string& wake_word) {
    if (!voice_ui_active_ || !protocol_) {
        return;
    }

    if (device_state_ == kDeviceStateIdle) {
        audio_service_.EncodeWakeWord();

        if (!protocol_->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            if (!protocol_->OpenAudioChannel()) {
                if (voice_ui_active_) {
                    audio_service_.EnableWakeWordDetection(true);
                }
                SetDeviceState(kDeviceStateIdle);
                return;
            }
        }

        ESP_LOGI(TAG, "Wake word detected: %s", wake_word.c_str());
#if CONFIG_USE_AFE_WAKE_WORD || CONFIG_USE_CUSTOM_WAKE_WORD
        // Encode and send the wake word data to the server
        while (auto packet = audio_service_.PopWakeWordPacket()) {
            protocol_->SendAudio(std::move(packet));
        }
        // Set the chat state to wake word detected
        protocol_->SendWakeWordDetected(wake_word);
        SetListeningMode(kListeningModeAutoStop);
#else
        SetListeningMode(kListeningModeAutoStop);
        // Play the pop up sound to indicate the wake word is detected
        audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);
#endif
    } else if (device_state_ == kDeviceStateSpeaking) {
        Schedule([this]() {
            AbortSpeaking(kAbortReasonNone);
        });
    } else if (device_state_ == kDeviceStateListening) {   
        Schedule([this]() {
            if (protocol_) {
                protocol_->CloseAudioChannel();
            }
        });
    }
}

bool Application::CanEnterSleepMode() {
    if (device_state_ != kDeviceStateIdle) {
        return false;
    }

    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        return false;
    }

    if (!audio_service_.IsIdle()) {
        return false;
    }

    // Now it is safe to enter sleep mode
    return true;
}

void Application::SendMcpMessage(const std::string& payload) {
    if (protocol_ == nullptr) {
        return;
    }

    // Make sure you are using main thread to send MCP message
    if (xTaskGetCurrentTaskHandle() == main_event_loop_task_handle_) {
        protocol_->SendMcpMessage(payload);
    } else {
        Schedule([this, payload = std::move(payload)]() {
            protocol_->SendMcpMessage(payload);
        });
    }
}

void Application::SetAecMode(AecMode mode) {
    if (mode != kAecOff && mode != kAecOnDeviceSide && mode != kAecOnServerSide) {
        ESP_LOGW(TAG, "unsupported AecMode %d, fallback Off", static_cast<int>(mode));
        mode = kAecOff;
    }

    aec_mode_ = mode;
    {
        // NVS 键最长 15 字符；interrupt 记忆「是否开启回声保护」
        Settings settings("audio", true);
        settings.SetBool("interrupt", aec_mode_ != kAecOff);
    }
    // 只更新偏好，不在播放/聆听中重建 AFE；下一轮 EnableVoiceProcessing
    // 会读取该偏好并应用。
    if (!audio_service_.IsAudioProcessorRunning()) {
        audio_service_.EnableDeviceAec(aec_mode_ == kAecOnDeviceSide);
    }

    Schedule([this]() {
        auto& board = Board::GetInstance();
        auto display = board.GetDisplay();
        // 点击瞬间不创建/销毁 AFE：空闲态两套 AFE 同时常驻会硬复位。
        // 偏好由下一次 EnableVoiceProcessing 时同步到通信 AFE。
        if (aec_mode_ != kAecOff) {
            display->ShowNotification(Lang::Strings::RTC_MODE_ON);
        } else {
            display->ShowNotification(Lang::Strings::RTC_MODE_OFF);
        }

        // 切换偏好后关闭长连接，下一轮重新建立聆听会话。
        if (protocol_ && protocol_->IsAudioChannelOpened()) {
            protocol_->CloseAudioChannel();
        }
    });
}

void Application::ApplyInterruptPreferenceFromNvs() {
    Settings settings("audio", true);
    // 播放期间的“打断”依赖唤醒词 AFE：把实际播放 PCM 注入 R 参考通道，
    // 说“你好一丢”即可停 TTS 并进入聆听；不做麦克风持续上行。
    // 2.0.96 一次性迁移：旧版可能把 interrupt 存成 false，首次启动强制恢复。
    Settings migration("firmware", true);
    if (!migration.GetBool("interrupt_v296", false)) {
        settings.SetBool("interrupt", true);
        migration.SetBool("interrupt_v296", true);
    }
    const bool interrupt_on = settings.GetBool("interrupt", true);
    aec_mode_ = interrupt_on ? kAecOnDeviceSide : kAecOff;
    audio_service_.EnableDeviceAec(aec_mode_ == kAecOnDeviceSide);
    ESP_LOGI(TAG, "interrupt preference: %s (wake-word AEC)", interrupt_on ? "on" : "off");
}

void Application::PlaySound(const std::string_view& sound) {
    if (activation_suspended_) {
        return;
    }
    audio_service_.PlaySound(sound);
}

void Application::SoftStopVoiceAudioPaths() {
    audio_service_.SetBargeInActive(false);
    audio_service_.EnableWakeWordDetection(false);
    audio_service_.EnableVoiceProcessing(false);
    audio_service_.ReleaseVoiceProcessor();
}

void Application::TearDownVoiceAudioPaths(bool release_wake_word) {
    SoftStopVoiceAudioPaths();
    if (release_wake_word) {
        audio_service_.ReleaseWakeWordEngine();
    }
}

void Application::CancelVoiceUiHardRelease() {
    if (voice_ui_release_timer_ != nullptr) {
        esp_timer_stop(voice_ui_release_timer_);
    }
}

void Application::ScheduleVoiceUiHardRelease(uint32_t epoch) {
    CancelVoiceUiHardRelease();
    voice_ui_pending_release_epoch_ = epoch;

    if (voice_ui_release_timer_ == nullptr) {
        esp_timer_create_args_t args = {
            .callback =
                [](void* arg) {
                    auto* app = static_cast<Application*>(arg);
                    const uint32_t epoch = app->voice_ui_pending_release_epoch_;
                    app->Schedule([app, epoch]() {
                        if (app->voice_ui_desired_ || app->voice_ui_epoch_ != epoch) {
                            return;
                        }
                        ESP_LOGI(TAG, "voice UI delayed hard release (epoch=%" PRIu32 ")", epoch);
                        app->ApplyVoiceUiStop();
                    });
                },
            .arg = this,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "voice_ui_rel",
            .skip_unhandled_events = true,
        };
        esp_timer_create(&args, &voice_ui_release_timer_);
    }

    // 停 Feed 后短暂保留 AFE：快速再进语音页可复用，并让旧屏内存先释放。
    constexpr uint64_t kReleaseDelayUs = 1200 * 1000;
    esp_timer_start_once(voice_ui_release_timer_, kReleaseDelayUs);
}

void Application::ScheduleVoiceUiStartRetry(uint32_t epoch) {
    voice_ui_pending_retry_epoch_ = epoch;
    if (voice_ui_start_retry_timer_ == nullptr) {
        esp_timer_create_args_t args = {
            .callback =
                [](void* arg) {
                    auto* app = static_cast<Application*>(arg);
                    const uint32_t epoch = app->voice_ui_pending_retry_epoch_;
                    app->Schedule([app, epoch]() {
                        if (!app->voice_ui_desired_ || app->voice_ui_epoch_ != epoch) {
                            return;
                        }
                        app->ApplyVoiceUiStart();
                    });
                },
            .arg = this,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "voice_ui_retry",
            .skip_unhandled_events = true,
        };
        esp_timer_create(&args, &voice_ui_start_retry_timer_);
    } else {
        esp_timer_stop(voice_ui_start_retry_timer_);
    }
    esp_timer_start_once(voice_ui_start_retry_timer_, 200 * 1000);
}

bool Application::TryEnableWakeWordForVoiceUi() {
    if (audio_service_.IsWakeWordEngineReady()) {
        audio_service_.EnableWakeWordDetection(true);
        PrewarmAudioChannel();
        return audio_service_.IsWakeWordEngineReady();
    }

    const size_t free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    const size_t free_psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    // WakeNet AFE 创建失败时可能返回非空坏句柄并在卷积中 Load fault；堆过低则推迟。
    constexpr size_t kMinInternal = 48 * 1024;
    constexpr size_t kMinPsram = 256 * 1024;
    if (free_internal < kMinInternal || free_psram < kMinPsram) {
        ESP_LOGW(TAG,
                 "Defer wake word init (internal=%uKB psram=%uKB)",
                 (unsigned)(free_internal / 1024), (unsigned)(free_psram / 1024));
        return false;
    }

    audio_service_.EnableWakeWordDetection(true);
    if (!audio_service_.IsWakeWordEngineReady()) {
        ESP_LOGW(TAG, "Wake word init failed, will retry");
        return false;
    }
    PrewarmAudioChannel();
    return true;
}

// 待机时提前把 WebSocket 通道握好，唤醒词命中后直接开始传音频，
// 省掉 3~5 秒的 DNS + TCP + TLS 握手。
void Application::PrewarmAudioChannel() {
    if (!voice_ui_active_ || protocol_ == nullptr ||
        protocol_->IsAudioChannelOpened()) {
        return;
    }
    // 失败重试要限速，避免服务器一直拒绝时形成重连风暴。
    static int64_t last_attempt_us = 0;
    const int64_t now_us = esp_timer_get_time();
    if (last_attempt_us != 0 && now_us - last_attempt_us < 5000000) {
        return;
    }
    last_attempt_us = now_us;
    Schedule([this]() {
        if (!voice_ui_active_ || protocol_ == nullptr ||
            protocol_->IsAudioChannelOpened() ||
            device_state_ != kDeviceStateIdle) {
            return;
        }
        ESP_LOGI(TAG, "prewarm: opening audio channel");
        if (!protocol_->OpenAudioChannel()) {
            ESP_LOGW(TAG, "prewarm: open failed");
        }
    });
}

void Application::SetVoiceUiDesired(bool desired) {
    if (voice_ui_desired_ == desired) {
        ESP_LOGD(TAG, "voice UI desired unchanged (%d)", desired ? 1 : 0);
        if (desired) {
            abort_suppress_until_us_ = 0;
            aborted_ = false;
            Schedule([this]() { SyncVoiceUiSession(); });
        }
        return;
    }
    voice_ui_desired_ = desired;
    ++voice_ui_epoch_;
    const uint32_t epoch = voice_ui_epoch_;
    ESP_LOGI(TAG, "voice UI desired -> %d (epoch=%" PRIu32 ")", desired ? 1 : 0, epoch);

    if (!desired) {
        // 立刻软停（降 CPU），硬 destroy 延后；若很快再进页则取消 destroy。
        voice_ui_active_ = false;
        SoftStopVoiceAudioPaths();
        if (voice_ui_start_retry_timer_ != nullptr) {
            esp_timer_stop(voice_ui_start_retry_timer_);
        }
        ScheduleVoiceUiHardRelease(epoch);
        Schedule([this]() { SyncVoiceUiSession(); });
        return;
    }

    CancelVoiceUiHardRelease();
    abort_suppress_until_us_ = 0;
    aborted_ = false;
    Schedule([this]() { SyncVoiceUiSession(); });
}

void Application::ParkVoiceUiProtocol() {
    if (device_state_ == kDeviceStateListening && protocol_) {
        protocol_->CloseAudioChannel();
    } else if (device_state_ == kDeviceStateSpeaking) {
        AbortSpeaking(kAbortReasonNone);
        if (protocol_ && protocol_->IsAudioChannelOpened()) {
            protocol_->CloseAudioChannel();
        }
    } else if (protocol_ && protocol_->IsAudioChannelOpened()) {
        protocol_->CloseAudioChannel();
    }

    if (device_state_ == kDeviceStateListening ||
        device_state_ == kDeviceStateSpeaking ||
        device_state_ == kDeviceStateConnecting) {
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::SyncVoiceUiSession() {
    if (voice_ui_desired_) {
        ApplyVoiceUiStart();
        // Start 中途又 leave：禁止留下唤醒词
        if (!voice_ui_desired_) {
            SoftStopVoiceAudioPaths();
            voice_ui_active_ = false;
            ScheduleVoiceUiHardRelease(voice_ui_epoch_);
        }
    } else {
        // 硬释放交给延迟定时器；这里只停协议，避免抵消 debounce
        voice_ui_active_ = false;
        SoftStopVoiceAudioPaths();
        ParkVoiceUiProtocol();
    }
}

void Application::ApplyVoiceUiStart() {
    if (!voice_ui_desired_) {
        SoftStopVoiceAudioPaths();
        voice_ui_active_ = false;
        ESP_LOGI(TAG, "ApplyVoiceUiStart skipped (desired=0)");
        return;
    }

    const uint32_t epoch = voice_ui_epoch_;

    if (voice_ui_active_) {
        if (device_state_ == kDeviceStateIdle) {
            audio_service_.EnableVoiceProcessing(false);
            if (!TryEnableWakeWordForVoiceUi()) {
                ScheduleVoiceUiStartRetry(epoch);
                return;
            }
        }
        ESP_LOGI(TAG, "voice UI already active");
        return;
    }

    ESP_LOGI(TAG, "ApplyVoiceUiStart");
    voice_ui_active_ = true;

    if (device_state_ == kDeviceStateIdle) {
        audio_service_.EnableVoiceProcessing(false);
        if (!TryEnableWakeWordForVoiceUi()) {
            voice_ui_active_ = false;
            ScheduleVoiceUiStartRetry(epoch);
            return;
        }
        if (!voice_ui_desired_) {
            SoftStopVoiceAudioPaths();
            voice_ui_active_ = false;
            return;
        }
        auto display = Board::GetInstance().GetDisplay();
        display->SetStatus(Lang::Strings::STANDBY);
        display->SetEmotion("neutral");
    } else if (device_state_ != kDeviceStateActivating &&
               device_state_ != kDeviceStateStarting &&
               device_state_ != kDeviceStateWifiConfiguring &&
               device_state_ != kDeviceStateAudioTesting &&
               device_state_ != kDeviceStateUpgrading) {
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::ApplyVoiceUiStop() {
    voice_ui_active_ = false;
    TearDownVoiceAudioPaths(true);
    ParkVoiceUiProtocol();
    SoftStopVoiceAudioPaths();
    ESP_LOGI(TAG, "ApplyVoiceUiStop: AFE destroyed, protocol parked");
}
