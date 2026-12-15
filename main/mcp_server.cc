/*
 * MCP Server Implementation
 * Reference: https://modelcontextprotocol.io/specification/2024-11-05
 */

#include "mcp_server.h"
#include "alarm_service.h"
#include <esp_log.h>
#include <esp_app_desc.h>
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <esp_pthread.h>

#include "application.h"
#include "display.h"
#include "oled_display.h"
#include "board.h"
#include "settings.h"
#include "lvgl_theme.h"
#include "lvgl_display.h"
#include "home_screen/home_screen.h"
#include "plan_screen/plan_client.h"

#define TAG "MCP"

namespace {
// PropertyList 没有 Has()，缺参数时 operator[] 会抛异常，这里统一包一层。
template <typename T>
bool TryGet(const PropertyList& props, const char* name, T* out) {
    try {
        *out = props[name].value<T>();
        return true;
    } catch (...) {
        return false;
    }
}

// 固件升级只允许明确的 https:// URL（且不能为空/带空白控制字符/缺少主机名）。
bool IsValidHttpsUrl(const std::string& url) {
    constexpr const char* kHttpsScheme = "https://";
    constexpr size_t kSchemeLen = 8;
    if (url.size() <= kSchemeLen || url.size() > 1024) {
        return false;
    }
    for (size_t i = 0; i < kSchemeLen; ++i) {
        if (std::tolower(static_cast<unsigned char>(url[i])) != kHttpsScheme[i]) {
            return false;
        }
    }
    // 拒绝空白/控制字符，避免 HTTP 头注入或 URL 解析歧义。
    for (unsigned char c : url) {
        if (c <= 0x20 || c == 0x7f) {
            return false;
        }
    }
    const size_t host_start = kSchemeLen;
    size_t host_end = url.find_first_of("/?#", host_start);
    if (host_end == std::string::npos) {
        host_end = url.size();
    }
    const std::string authority = url.substr(host_start, host_end - host_start);
    if (authority.empty() || authority.size() > 255) {
        return false;
    }
    // 不接受 userinfo（https://user@host），避免主机解析歧义。
    if (authority.find('@') != std::string::npos) {
        return false;
    }
    std::string host;
    std::string port;
    if (authority.front() == '[') {
        const size_t close = authority.find(']');
        if (close == std::string::npos || close <= 1) {
            return false;
        }
        host = authority.substr(1, close - 1);
        for (unsigned char c : host) {
            if (!std::isxdigit(c) && c != ':' && c != '.') {
                return false;
            }
        }
        if (close + 1 < authority.size()) {
            if (authority[close + 1] != ':') {
                return false;
            }
            port = authority.substr(close + 2);
        }
    } else {
        const size_t colon = authority.rfind(':');
        if (colon != std::string::npos) {
            host = authority.substr(0, colon);
            port = authority.substr(colon + 1);
        } else {
            host = authority;
        }
        if (host.empty()) {
            return false;
        }
        for (unsigned char c : host) {
            if (!std::isalnum(c) && c != '.' && c != '-' && c != '_') {
                return false;
            }
        }
    }
    if (host.empty() || host.front() == '.' || host.back() == '.') {
        return false;
    }
    if (authority.back() == ':') {
        return false;
    }
    if (!port.empty()) {
        if (port.size() > 5) {
            return false;
        }
        for (unsigned char c : port) {
            if (!std::isdigit(c)) {
                return false;
            }
        }
        const long port_value = strtol(port.c_str(), nullptr, 10);
        if (port_value < 1 || port_value > 65535) {
            return false;
        }
    }
    return true;
}
}  // namespace

McpServer::McpServer() {
}

McpServer::~McpServer() {
    for (auto tool : tools_) {
        delete tool;
    }
    tools_.clear();
}

void McpServer::AddCommonTools() {
    // *Important* To speed up the response time, we add the common tools to the beginning of
    // the tools list to utilize the prompt cache.
    // **重要** 为了提升响应速度，我们把常用的工具放在前面，利用 prompt cache 的特性。

    // Backup the original tools list and restore it after adding the common tools.
    auto original_tools = std::move(tools_);
    auto& board = Board::GetInstance();

    // Do not add custom tools here.
    // Custom tools must be added in the board's InitializeTools function.

    AddTool("self.get_device_status",
        "Provides the real-time information of the device, including the current status of the audio speaker, screen, battery, network, etc.\n"
        "Use this tool for: \n"
        "1. Answering questions about current condition (e.g. what is the current volume of the audio speaker?)\n"
        "2. As the first step to control the device (e.g. turn up / down the volume of the audio speaker, etc.)",
        PropertyList(),
        [&board](const PropertyList& properties) -> ReturnValue {
            return board.GetDeviceStatusJson();
        });

    AddTool("self.audio_speaker.set_volume", 
        "Set the volume of the audio speaker. If the current volume is unknown, you must call `self.get_device_status` tool first and then call this tool.",
        PropertyList({
            Property("volume", kPropertyTypeInteger, 0, 100)
        }), 
        [&board](const PropertyList& properties) -> ReturnValue {
            auto codec = board.GetAudioCodec();
            codec->SetOutputVolume(properties["volume"].value<int>());
            return true;
        });
    
    auto backlight = board.GetBacklight();
    if (backlight) {
        AddTool("self.screen.set_brightness",
            "Set the brightness of the screen.",
            PropertyList({
                Property("brightness", kPropertyTypeInteger, 0, 100)
            }),
            [backlight](const PropertyList& properties) -> ReturnValue {
                uint8_t brightness = static_cast<uint8_t>(properties["brightness"].value<int>());
                backlight->SetBrightness(brightness, true);
                return true;
            });
    }

#ifdef HAVE_LVGL
    auto display = board.GetDisplay();
    if (display && display->GetTheme() != nullptr) {
        AddTool("self.screen.set_theme",
            "Set the theme of the screen. The theme can be `light` or `dark`.",
            PropertyList({
                Property("theme", kPropertyTypeString)
            }),
            [display](const PropertyList& properties) -> ReturnValue {
                auto theme_name = properties["theme"].value<std::string>();
                auto& theme_manager = LvglThemeManager::GetInstance();
                auto theme = theme_manager.GetTheme(theme_name);
                if (theme != nullptr) {
                    display->SetTheme(theme);
                    return true;
                }
                return false;
            });

        // 学伴语音入口：打开一丢播客，返回时回到当前学伴页面。
        AddTool("self.app.open_podcast",
            "Open the Yidu Podcast (一丢播客) app on the device screen. "
            "Use this tool ONLY for podcasts (播客). "
            "电臺/广播/radio are a different app: use self.app.open_radio.",
            PropertyList(),
            [](const PropertyList& properties) -> ReturnValue {
                HomeScreen::RequestOpenPodcastFromCurrentScreen();
                return true;
            });

        // 计划丢：语音里让一丢记计划，直接写库并跳到计划页。
        AddTool("self.app.open_plan",
            "Open the Yidu Plan (计划丢) app on the device screen. "
            "Use this tool when the user wants to see or manage their daily plan.",
            PropertyList(),
            [](const PropertyList& properties) -> ReturnValue {
                HomeScreen::RequestOpenModuleById("plan");
                return true;
            });

        AddTool("self.plan.add_tasks",
            "Save plan items into the device's 计划丢 (daily todo list). "
            "ALWAYS call this tool when the user mentions their plan, todo, "
            "schedule, or tasks for today/tomorrow, even in casual chat "
            "(Chinese triggers: 计划、待办、任务、今天要做、帮我记一下、安排). "
            "Do not just reply; call the tool so the items are really saved.\n"
            "IMPORTANT: if the user did NOT mention a specific clock time "
            "(e.g. 几点/几分钟后/明天七点), use THIS tool and NOT self.alarm.set. "
            "Use self.alarm.set only when a concrete time is spoken.\n"
            "Args:\n"
            "  `tasks`: Plan item texts, one per line (\n separated). "
            "Split a long sentence into short items yourself (≤ 30 chars each).\n"
            "Return:\n"
            "  true when saved; the device opens 计划丢 automatically.",
            PropertyList({
                Property("tasks", kPropertyTypeString)
            }),
            [](const PropertyList& properties) -> ReturnValue {
                std::string raw = properties["tasks"].value<std::string>();
                // 中文顿号/分号也当作分隔符，统一换成换行再切。
                const char* separators[] = {"、", "；", ";"};
                for (const char* sep : separators) {
                    const std::string from(sep);
                    size_t pos = 0;
                    while ((pos = raw.find(from, pos)) != std::string::npos) {
                        raw.replace(pos, from.size(), "\n");
                        pos += 1;
                    }
                }
                std::vector<std::string> texts;
                size_t start = 0;
                while (start <= raw.size()) {
                    const size_t end = raw.find('\n', start);
                    std::string item = raw.substr(
                        start, end == std::string::npos ? std::string::npos
                                                        : end - start);
                    // 去掉首尾空白和回车
                    item.erase(std::remove(item.begin(), item.end(), '\r'),
                               item.end());
                    while (!item.empty() &&
                           (item.front() == ' ' || item.front() == '\t')) {
                        item.erase(item.begin());
                    }
                    while (!item.empty() &&
                           (item.back() == ' ' || item.back() == '\t')) {
                        item.pop_back();
                    }
                    if (!item.empty()) {
                        texts.push_back(item);
                    }
                    if (end == std::string::npos) {
                        break;
                    }
                    start = end + 1;
                }
                std::string error;
                if (!PlanClient::AddTasks(texts, error)) {
                    throw std::runtime_error(error);
                }
                // 保存成功直接进计划丢，学生马上能看到。
                HomeScreen::RequestOpenModuleById("plan");
                return true;
            });

        // 电台 / 打卡丢 / 数学丢：避免模型把「电台」当成播客。
        AddTool("self.app.open_radio",
            "Open the Radio (电台/广播/收音机) app on the device screen. "
            "Use this tool when the user asks for 电台, 广播, 收音机 or radio. "
            "Do NOT use self.app.open_podcast for these words.",
            PropertyList(),
            [](const PropertyList& properties) -> ReturnValue {
                HomeScreen::RequestOpenModuleById("radio");
                return true;
            });

        AddTool("self.app.open_checkin",
            "Open the Check-in (打卡丢) app: teacher-pushed daily check-in tasks.",
            PropertyList(),
            [](const PropertyList& properties) -> ReturnValue {
                HomeScreen::RequestOpenModuleById("checkin");
                return true;
            });

        AddTool("self.app.open_math",
            "Open the Math (数学丢) app: explain math problems out loud.",
            PropertyList(),
            [](const PropertyList& properties) -> ReturnValue {
                HomeScreen::RequestOpenModuleById("math");
                return true;
            });

        AddTool("self.app.open_pet",
            "Open the Yidu Pet (一丢宠物) app on the device screen. "
            "Use this tool when the user asks to see, feed, hatch, or check "
            "on their pet.",
            PropertyList(),
            [](const PropertyList& properties) -> ReturnValue {
                HomeScreen::RequestOpenPetFromCurrentScreen();
                return true;
            });
    }


    // ---- 闹钟 / 提醒 ----
    // 语音说"几分钟后提醒我"或"每天七点叫我" -> 大模型调用这些工具 -> 落到固件里的 AlarmService。
    // 提醒本身由固件在后台触发（本地提示音 + 屏幕卡片 + 震动），不依赖"一丢"页面。
    AddTool("self.alarm.set",
        "\u7ed9\u8bbe\u5907\u5b9a\u95f9\u949f\u6216\u63d0\u9192\u3002\u4e24\u79cd\u7528\u6cd5\uff1a\n"
        "1. \u76f8\u5bf9\u65f6\u95f4\uff1a\u4f20 minutes\uff08\u5982\u201c\u51e0\u5206\u949f\u540e\u201d\uff09\n"
        "2. \u7edd\u5bf9\u65f6\u95f4\uff1a\u4f20 hour \u548c minute\uff08\u5982\u201c\u660e\u5929\u65e9\u4e0a\u4e03\u70b9\u201d\uff09\uff0c"
        "daily=true \u8868\u793a\u6bcf\u5929\u91cd\u590d\u3002\n"
        "label \u662f\u63d0\u9192\u5185\u5bb9\uff08\u5982\u201c\u559d\u6c34\u201d\uff09\u3002\u8bbe\u7f6e\u6210\u529f\u540e\u8bf7\u544a\u8bc9\u7528\u6237\u5177\u4f53\u65f6\u95f4\u3002"
        "\u5176\u4f59\u53c2\u6570\u53ef\u7701\u7565\uff1bminutes \u4e0e hour \u4e8c\u9009\u4e00\u3002",
        PropertyList({
            // minutes / hour 二选一：都是可选参数，用默认值表达“未提供”。
            // hour=-1 表示未指定绝对时间；minutes 默认 0 表示不按相对时间。
            Property("minutes", kPropertyTypeInteger, 0, 0, 1440),
            Property("hour", kPropertyTypeInteger, -1, -1, 23),
            Property("minute", kPropertyTypeInteger, 0, 0, 59),
            Property("daily", kPropertyTypeBoolean, false),
            Property("label", kPropertyTypeString, std::string(""))
        }),
        [](const PropertyList& properties) -> ReturnValue {
            ESP_LOGI("AlarmTool", "A1 enter");
            auto& svc = AlarmService::Get();
            ESP_LOGI("AlarmTool", "A2 synced=%d", svc.TimeSynced() ? 1 : 0);
            if (!svc.TimeSynced()) {
                return std::string("\u8bbe\u5907\u8fd8\u6ca1\u5bf9\u65f6\uff08\u521a\u5f00\u673a\u6216\u65ad\u7f51\uff09\uff0c\u7a0d\u540e\u518d\u8bd5\u3002");
            }
            std::string label;
            TryGet(properties, "label", &label);
            int64_t at = 0;
            int id = -1;
            int minutes = 0;
            int hour = -1;
            int minute = 0;
            bool daily = false;
            TryGet(properties, "minutes", &minutes);
            TryGet(properties, "hour", &hour);
            TryGet(properties, "minute", &minute);
            TryGet(properties, "daily", &daily);
            ESP_LOGI("AlarmTool", "A3 parsed min=%d hour=%d label_len=%u", minutes,
                     hour, (unsigned)label.size());
            // hour >= 0 优先走绝对时间；否则 minutes > 0 走相对时间。
            // 两者都未提供时 id 保持 -1，走下面的参数错误提示。
            if (hour >= 0) {
                ESP_LOGI("AlarmTool", "A4 SetAtTime(%d:%d daily=%d)", hour,
                         minute, daily ? 1 : 0);
                id = svc.SetAtTime(hour, minute, daily, label, &at);
            } else if (minutes > 0) {
                ESP_LOGI("AlarmTool", "A4 call SetAfterMinutes(%d)", minutes);
                id = svc.SetAfterMinutes(minutes, label, &at);
            }
            if (id < 0) {
                return std::string("\u8bbe\u7f6e\u5931\u8d25\uff08\u53c2\u6570\u4e0d\u5bf9\u6216\u5df2\u6ee1 8 \u4e2a\uff09\u3002");
            }
            // 返回短字符串即可：工具回调跑在协议任务上，栈小、会话中内存也紧张
            char buf[64];
            std::snprintf(buf, sizeof(buf), "\u5df2\u5b9a\u597d\u95f9\u949f #%d\u3002", id);
            return std::string(buf);
        });

    AddTool("self.alarm.list",
        "\u5217\u51fa\u5f53\u524d\u6240\u6709\u95f9\u949f\u4e0e\u63d0\u9192\u3002",
        PropertyList(),
        [](const PropertyList&) -> ReturnValue {
            return AlarmService::Get().Describe();
        });

    AddTool("self.alarm.cancel",
        "\u53d6\u6d88\u95f9\u949f\u3002\u4f20 id \u53d6\u6d88\u6307\u5b9a\u95f9\u949f\uff1ball=true \u53d6\u6d88\u5168\u90e8\u3002"
        "id \u4e0e all \u81f3\u5c11\u4f20\u4e00\u4e2a\u3002",
        PropertyList({
            // id/all 都是可选参数；都不传时不默认取消全部，避免误删。
            Property("id", kPropertyTypeInteger, 0, 0, 999),
            Property("all", kPropertyTypeBoolean, false)
        }),
        [](const PropertyList& properties) -> ReturnValue {
            int id = 0;
            bool all = false;
            TryGet(properties, "id", &id);
            TryGet(properties, "all", &all);
            if (!all && id <= 0) {
                return std::string("\u8bf7\u63d0\u4f9b\u8981\u53d6\u6d88\u7684\u95f9\u949f id\uff0c\u6216\u4f20 all=true \u53d6\u6d88\u5168\u90e8\u3002");
            }
            int count = 0;
            AlarmService::Get().Cancel(all ? 0 : id, &count);
            char buf[96];
            std::snprintf(buf, sizeof(buf), "\u5df2\u53d6\u6d88 %d \u4e2a\u95f9\u949f\u3002", count);
            return std::string(buf);
        });

    auto camera = board.GetCamera();
    if (camera) {
        AddTool("self.camera.take_photo",
            "Take a photo and explain it. Use this tool after the user asks you to see something.\n"
            "Args:\n"
            "  `question`: The question that you want to ask about the photo.\n"
            "Return:\n"
            "  A JSON object that provides the photo information.",
            PropertyList({
                Property("question", kPropertyTypeString)
            }),
            [camera](const PropertyList& properties) -> ReturnValue {
                // Lower the priority to do the camera capture
                TaskPriorityReset priority_reset(1);

                if (!camera->Capture()) {
                    throw std::runtime_error("Failed to capture photo");
                }
                auto question = properties["question"].value<std::string>();
                return camera->Explain(question);
            });
    }
#endif

    // Restore the original tools list to the end of the tools list
    tools_.insert(tools_.end(), original_tools.begin(), original_tools.end());
}

void McpServer::AddUserOnlyTools() {
    // System tools
    AddUserOnlyTool("self.get_system_info",
        "Get the system information",
        PropertyList(),
        [this](const PropertyList& properties) -> ReturnValue {
            auto& board = Board::GetInstance();
            return board.GetSystemInfoJson();
        });

    AddUserOnlyTool("self.reboot", "Reboot the system",
        PropertyList(),
        [this](const PropertyList& properties) -> ReturnValue {
            auto& app = Application::GetInstance();
            app.Schedule([&app]() {
                ESP_LOGW(TAG, "User requested reboot");
                vTaskDelay(pdMS_TO_TICKS(1000));

                app.Reboot("mcp_self_reboot");
            });
            return true;
        });

    // Firmware upgrade
    AddUserOnlyTool("self.upgrade_firmware",
        "Submit an asynchronous firmware upgrade from a specific https:// URL. "
        "The device downloads, installs, and reboots in the background; this call returns after the upgrade is submitted.",
        PropertyList({
            // url 是必填参数：此前误把描述文本当成了默认值。
            Property("url", kPropertyTypeString)
        }),
        [this](const PropertyList& properties) -> ReturnValue {
            auto url = properties["url"].value<std::string>();
            if (!IsValidHttpsUrl(url)) {
                ESP_LOGW(TAG, "Reject invalid firmware upgrade URL: %s", url.c_str());
                throw std::runtime_error(
                    "Invalid firmware URL: must be a non-empty valid https:// URL");
            }
            ESP_LOGI(TAG, "User requested firmware upgrade from URL: %s", url.c_str());
            
            auto& app = Application::GetInstance();
            app.Schedule([url, &app]() {
                auto ota = std::make_unique<Ota>();
                
                bool success = app.UpgradeFirmware(*ota, url);
                if (!success) {
                    ESP_LOGE(TAG, "Firmware upgrade failed");
                }
            });
            
            // 升级在主循环异步执行；明确告诉调用方已提交，而不是“已完成”。
            return std::string("\u5df2\u63d0\u4ea4\u5f02\u6b65\u5347\u7ea7");
        });

    // Display control
#ifdef HAVE_LVGL
    auto display = dynamic_cast<LvglDisplay*>(Board::GetInstance().GetDisplay());
    if (display) {
        AddUserOnlyTool("self.screen.get_info", "Information about the screen, including width, height, etc.",
            PropertyList(),
            [display](const PropertyList& properties) -> ReturnValue {
                cJSON *json = cJSON_CreateObject();
                cJSON_AddNumberToObject(json, "width", display->width());
                cJSON_AddNumberToObject(json, "height", display->height());
                if (dynamic_cast<OledDisplay*>(display)) {
                    cJSON_AddBoolToObject(json, "monochrome", true);
                } else {
                    cJSON_AddBoolToObject(json, "monochrome", false);
                }
                return json;
            });

#if CONFIG_LV_USE_SNAPSHOT
        AddUserOnlyTool("self.screen.snapshot", "Snapshot the screen and upload it to a specific URL",
            PropertyList({
                Property("url", kPropertyTypeString),
                Property("quality", kPropertyTypeInteger, 80, 1, 100)
            }),
            [display](const PropertyList& properties) -> ReturnValue {
                auto url = properties["url"].value<std::string>();
                auto quality = properties["quality"].value<int>();

                std::string jpeg_data;
                if (!display->SnapshotToJpeg(jpeg_data, quality)) {
                    throw std::runtime_error("Failed to snapshot screen");
                }

                ESP_LOGI(TAG, "Upload snapshot %u bytes to %s", jpeg_data.size(), url.c_str());
                
                // 构造multipart/form-data请求体
                std::string boundary = "----ESP32_SCREEN_SNAPSHOT_BOUNDARY";
                
                auto network = Board::GetInstance().GetNetwork();
                if (network == nullptr) {
                    throw std::runtime_error("Network is not ready");
                }
                auto http = network->CreateHttp(3);
                http->SetHeader("Content-Type", "multipart/form-data; boundary=" + boundary);
                if (!http->Open("POST", url)) {
                    throw std::runtime_error("Failed to open URL: " + url);
                }
                {
                    // 文件字段头部
                    std::string file_header;
                    file_header += "--" + boundary + "\r\n";
                    file_header += "Content-Disposition: form-data; name=\"file\"; filename=\"screenshot.jpg\"\r\n";
                    file_header += "Content-Type: image/jpeg\r\n";
                    file_header += "\r\n";
                    http->Write(file_header.c_str(), file_header.size());
                }

                // JPEG数据
                http->Write((const char*)jpeg_data.data(), jpeg_data.size());

                {
                    // multipart尾部
                    std::string multipart_footer;
                    multipart_footer += "\r\n--" + boundary + "--\r\n";
                    http->Write(multipart_footer.c_str(), multipart_footer.size());
                }
                http->Write("", 0);

                if (http->GetStatusCode() != 200) {
                    throw std::runtime_error("Unexpected status code: " + std::to_string(http->GetStatusCode()));
                }
                std::string result = http->ReadAll();
                http->Close();
                ESP_LOGI(TAG, "Snapshot screen result: %s", result.c_str());
                return true;
            });

        AddUserOnlyTool("self.screen.preview_image", "Preview an image on the screen",
            PropertyList({
                Property("url", kPropertyTypeString)
            }),
            [display](const PropertyList& properties) -> ReturnValue {
                auto url = properties["url"].value<std::string>();
                auto network = Board::GetInstance().GetNetwork();
                if (network == nullptr) {
                    throw std::runtime_error("Network is not ready");
                }
                auto http = network->CreateHttp(3);

                if (!http->Open("GET", url)) {
                    throw std::runtime_error("Failed to open URL: " + url);
                }
                int status_code = http->GetStatusCode();
                if (status_code != 200) {
                    throw std::runtime_error("Unexpected status code: " + std::to_string(status_code));
                }

                size_t content_length = http->GetBodyLength();
                char* data = (char*)heap_caps_malloc(content_length, MALLOC_CAP_8BIT);
                if (data == nullptr) {
                    throw std::runtime_error("Failed to allocate memory for image: " + url);
                }
                size_t total_read = 0;
                while (total_read < content_length) {
                    int ret = http->Read(data + total_read, content_length - total_read);
                    if (ret < 0) {
                        heap_caps_free(data);
                        throw std::runtime_error("Failed to download image: " + url);
                    }
                    if (ret == 0) {
                        break;
                    }
                    total_read += ret;
                }
                http->Close();

                auto image = std::make_unique<LvglAllocatedImage>(data, content_length);
                display->SetPreviewImage(std::move(image));
                return true;
            });
#endif // CONFIG_LV_USE_SNAPSHOT
    }
#endif // HAVE_LVGL

    // Assets download url
    auto& assets = Assets::GetInstance();
    if (assets.partition_valid()) {
        AddUserOnlyTool("self.assets.set_download_url", "Set the download url for the assets",
            PropertyList({
                Property("url", kPropertyTypeString)
            }),
            [](const PropertyList& properties) -> ReturnValue {
                auto url = properties["url"].value<std::string>();
                Settings settings("assets", true);
                settings.SetString("download_url", url);
                return true;
            });
    }
}

void McpServer::AddTool(McpTool* tool) {
    // Prevent adding duplicate tools
    if (std::find_if(tools_.begin(), tools_.end(), [tool](const McpTool* t) { return t->name() == tool->name(); }) != tools_.end()) {
        ESP_LOGW(TAG, "Tool %s already added", tool->name().c_str());
        return;
    }

    ESP_LOGI(TAG, "Add tool: %s%s", tool->name().c_str(), tool->user_only() ? " [user]" : "");
    tools_.push_back(tool);
}

void McpServer::AddTool(const std::string& name, const std::string& description, const PropertyList& properties, std::function<ReturnValue(const PropertyList&)> callback) {
    AddTool(new McpTool(name, description, properties, callback));
}

void McpServer::AddUserOnlyTool(const std::string& name, const std::string& description, const PropertyList& properties, std::function<ReturnValue(const PropertyList&)> callback) {
    auto tool = new McpTool(name, description, properties, callback);
    tool->set_user_only(true);
    AddTool(tool);
}

void McpServer::ParseMessage(const std::string& message) {
    cJSON* json = cJSON_Parse(message.c_str());
    if (json == nullptr) {
        ESP_LOGE(TAG, "Failed to parse MCP message: %s", message.c_str());
        return;
    }
    ParseMessage(json);
    cJSON_Delete(json);
}

void McpServer::ParseCapabilities(const cJSON* capabilities) {
    auto vision = cJSON_GetObjectItem(capabilities, "vision");
    if (cJSON_IsObject(vision)) {
        auto url = cJSON_GetObjectItem(vision, "url");
        auto token = cJSON_GetObjectItem(vision, "token");
        if (cJSON_IsString(url)) {
            auto camera = Board::GetInstance().GetCamera();
            if (camera) {
                std::string url_str = std::string(url->valuestring);
                std::string token_str;
                if (cJSON_IsString(token)) {
                    token_str = std::string(token->valuestring);
                }
                camera->SetExplainUrl(url_str, token_str);
            }
        }
    }
}

void McpServer::ParseMessage(const cJSON* json) {
    // Check JSONRPC version
    auto version = cJSON_GetObjectItem(json, "jsonrpc");
    if (version == nullptr || !cJSON_IsString(version) || strcmp(version->valuestring, "2.0") != 0) {
        ESP_LOGE(TAG, "Invalid JSONRPC version: %s",
                 cJSON_IsString(version) ? version->valuestring : "null");
        return;
    }
    
    // Check method
    auto method = cJSON_GetObjectItem(json, "method");
    if (method == nullptr || !cJSON_IsString(method)) {
        ESP_LOGE(TAG, "Missing method");
        return;
    }
    
    auto method_str = std::string(method->valuestring);
    if (method_str.find("notifications") == 0) {
        return;
    }
    
    // Check params
    auto params = cJSON_GetObjectItem(json, "params");
    if (params != nullptr && !cJSON_IsObject(params)) {
        ESP_LOGE(TAG, "Invalid params for method: %s", method_str.c_str());
        return;
    }

    auto id = cJSON_GetObjectItem(json, "id");
    if (id == nullptr || !cJSON_IsNumber(id)) {
        ESP_LOGE(TAG, "Invalid id for method: %s", method_str.c_str());
        return;
    }
    auto id_int = id->valueint;
    
    if (method_str == "initialize") {
        if (cJSON_IsObject(params)) {
            auto capabilities = cJSON_GetObjectItem(params, "capabilities");
            if (cJSON_IsObject(capabilities)) {
                ParseCapabilities(capabilities);
            }
        }
        auto app_desc = esp_app_get_description();
        std::string message = "{\"protocolVersion\":\"2024-11-05\",\"capabilities\":{\"tools\":{}},\"serverInfo\":{\"name\":\"" BOARD_NAME "\",\"version\":\"";
        message += app_desc->version;
        message += "\"}}";
        ReplyResult(id_int, message);
    } else if (method_str == "tools/list") {
        std::string cursor_str = "";
        bool list_user_only_tools = false;
        if (params != nullptr) {
            auto cursor = cJSON_GetObjectItem(params, "cursor");
            if (cJSON_IsString(cursor)) {
                cursor_str = std::string(cursor->valuestring);
            }
            auto with_user_tools = cJSON_GetObjectItem(params, "withUserTools");
            if (cJSON_IsBool(with_user_tools)) {
                list_user_only_tools = with_user_tools->valueint == 1;
            }
        }
        GetToolsList(id_int, cursor_str, list_user_only_tools);
    } else if (method_str == "tools/call") {
        if (!cJSON_IsObject(params)) {
            ESP_LOGE(TAG, "tools/call: Missing params");
            ReplyError(id_int, "Missing params");
            return;
        }
        auto tool_name = cJSON_GetObjectItem(params, "name");
        if (!cJSON_IsString(tool_name)) {
            ESP_LOGE(TAG, "tools/call: Missing name");
            ReplyError(id_int, "Missing name");
            return;
        }
        auto tool_arguments = cJSON_GetObjectItem(params, "arguments");
        if (tool_arguments != nullptr && !cJSON_IsObject(tool_arguments)) {
            ESP_LOGE(TAG, "tools/call: Invalid arguments");
            ReplyError(id_int, "Invalid arguments");
            return;
        }
        // 远程 tools/call 一律不允许调用 user_only 工具。
        DoToolCall(id_int, std::string(tool_name->valuestring), tool_arguments,
                   /*allow_user_only=*/false);
    } else {
        ESP_LOGE(TAG, "Method not implemented: %s", method_str.c_str());
        ReplyError(id_int, "Method not implemented: " + method_str);
    }
}

void McpServer::ReplyResult(int id, const std::string& result) {
    std::string payload = "{\"jsonrpc\":\"2.0\",\"id\":";
    payload += std::to_string(id) + ",\"result\":";
    payload += result;
    payload += "}";
    Application::GetInstance().SendMcpMessage(payload);
}

void McpServer::ReplyError(int id, const std::string& message) {
    // 用 cJSON 构造，避免 message 里的引号/反斜杠/换行破坏 JSON。
    cJSON* root = cJSON_CreateObject();
    if (root == nullptr) {
        ESP_LOGE(TAG, "ReplyError: failed to create JSON object");
        return;
    }
    cJSON_AddStringToObject(root, "jsonrpc", "2.0");
    cJSON_AddNumberToObject(root, "id", id);
    cJSON* error = cJSON_CreateObject();
    if (error == nullptr) {
        cJSON_Delete(root);
        ESP_LOGE(TAG, "ReplyError: failed to create error object");
        return;
    }
    cJSON_AddStringToObject(error, "message", message.c_str());
    cJSON_AddItemToObject(root, "error", error);
    char* json_str = cJSON_PrintUnformatted(root);
    if (json_str != nullptr) {
        Application::GetInstance().SendMcpMessage(json_str);
        cJSON_free(json_str);
    }
    cJSON_Delete(root);
}

void McpServer::GetToolsList(int id, const std::string& cursor, bool list_user_only_tools) {
    const int max_payload_size = 8000;
    std::string json = "{\"tools\":[";
    
    bool found_cursor = cursor.empty();
    auto it = tools_.begin();
    std::string next_cursor = "";
    
    while (it != tools_.end()) {
        // 如果我们还没有找到起始位置，继续搜索
        if (!found_cursor) {
            if ((*it)->name() == cursor) {
                found_cursor = true;
            } else {
                ++it;
                continue;
            }
        }

        if (!list_user_only_tools && (*it)->user_only()) {
            ++it;
            continue;
        }
        
        // 添加tool前检查大小
        std::string tool_json = (*it)->to_json() + ",";
        if (json.length() + tool_json.length() + 30 > max_payload_size) {
            // 如果添加这个tool会超出大小限制，设置next_cursor并退出循环
            next_cursor = (*it)->name();
            break;
        }
        
        json += tool_json;
        ++it;
    }
    
    if (json.back() == ',') {
        json.pop_back();
    }
    
    if (json.back() == '[' && !tools_.empty()) {
        // 如果没有添加任何tool，返回错误
        ESP_LOGE(TAG, "tools/list: Failed to add tool %s because of payload size limit", next_cursor.c_str());
        ReplyError(id, "Failed to add tool " + next_cursor + " because of payload size limit");
        return;
    }

    if (next_cursor.empty()) {
        json += "]}";
    } else {
        json += "],\"nextCursor\":\"" + next_cursor + "\"}";
    }
    
    ReplyResult(id, json);
}

void McpServer::DoToolCall(int id, const std::string& tool_name,
                           const cJSON* tool_arguments, bool allow_user_only) {
    auto tool_iter = std::find_if(tools_.begin(), tools_.end(), 
                                 [&tool_name](const McpTool* tool) { 
                                     return tool->name() == tool_name; 
                                 });
    
    if (tool_iter == tools_.end()) {
        ESP_LOGE(TAG, "tools/call: Unknown tool: %s", tool_name.c_str());
        ReplyError(id, "Unknown tool: " + tool_name);
        return;
    }

    // user_only 工具（重启/升级/截屏等）只允许本地受信路径显式放行调用；
    // 远程 MCP 消息即使知道工具名也不能直接触发。
    if ((*tool_iter)->user_only() && !allow_user_only) {
        ESP_LOGW(TAG, "tools/call: reject user-only tool '%s' from remote call",
                 tool_name.c_str());
        ReplyError(id, "Tool is user-only and cannot be called remotely: " + tool_name);
        return;
    }

    PropertyList arguments = (*tool_iter)->properties();
    try {
        for (auto& argument : arguments) {
            bool found = false;
            if (cJSON_IsObject(tool_arguments)) {
                auto value = cJSON_GetObjectItem(tool_arguments, argument.name().c_str());
                if (argument.type() == kPropertyTypeBoolean && cJSON_IsBool(value)) {
                    argument.set_value<bool>(value->valueint == 1);
                    found = true;
                } else if (argument.type() == kPropertyTypeInteger && cJSON_IsNumber(value)) {
                    argument.set_value<int>(value->valueint);
                    found = true;
                } else if (argument.type() == kPropertyTypeString && cJSON_IsString(value)) {
                    argument.set_value<std::string>(value->valuestring);
                    found = true;
                }
            }

            if (!argument.has_default_value() && !found) {
                ESP_LOGE(TAG, "tools/call: Missing valid argument: %s", argument.name().c_str());
                ReplyError(id, "Missing valid argument: " + argument.name());
                return;
            }
        }
    } catch (const std::exception& e) {
        ESP_LOGE(TAG, "tools/call: %s", e.what());
        ReplyError(id, e.what());
        return;
    }

    // Use main thread to call the tool
    auto& app = Application::GetInstance();
    app.Schedule([this, id, tool_iter, arguments = std::move(arguments)]() {
        try {
            ReplyResult(id, (*tool_iter)->Call(arguments));
        } catch (const std::exception& e) {
            ESP_LOGE(TAG, "tools/call: %s", e.what());
            ReplyError(id, e.what());
        }
    });
}
