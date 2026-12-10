#include "screenshot_server.h"

#include <cstdio>
#include <cstring>

#include "esp_log.h"
#include "esp_netif.h"
#include "esp_lv_adapter.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "home_screen/home_screen.h"
#include "pet_screen/pet_screen.h"
#include "lvgl.h"

namespace {

// 判断网络是否就绪：默认 netif 存在且已拿到 IP。
// 不能用 esp_netif_get_handle_from_ifkey("WIFI_STA_DEF")：
// 本机 WiFi 走 ESP32-C5 协处理器（esp_hosted），station 网卡的 key 不是这个名字，
// 用它会让轮询永远失败，截图服务永远不启动。
bool NetworkReady() {
    esp_netif_t* def = esp_netif_get_default_netif();
    if (def == nullptr) {
        return false;
    }
    esp_netif_ip_info_t ip = {};
    if (esp_netif_get_ip_info(def, &ip) != ESP_OK) {
        return false;
    }
    return ip.ip.addr != 0;
}




constexpr const char* TAG = "Screenshot";

int s_listen_fd = -1;
bool s_start_task_spawned = false;

void PutLE16(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
}

void PutLE32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFF);
}

// 发送整块数据，处理短写。
bool SendAll(int fd, const void* data, size_t len) {
    const auto* p = static_cast<const uint8_t*>(data);
    size_t sent = 0;
    while (sent < len) {
        const int n = send(fd, p + sent, len - sent, 0);
        if (n <= 0) {
            return false;
        }
        sent += static_cast<size_t>(n);
    }
    return true;
}

void SendText(int fd, int status, const char* status_text, const char* body) {
    char header[192];
    const int len = std::snprintf(
        header, sizeof(header),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: text/plain; charset=utf-8\r\n"
        "Content-Length: %u\r\n"
        "Connection: close\r\n\r\n",
        status, status_text, static_cast<unsigned>(std::strlen(body)));
    SendAll(fd, header, static_cast<size_t>(len));
    SendAll(fd, body, std::strlen(body));
}

// 抓当前屏幕并直接以 24bit BMP 流式返回（BMP 行是自下而上的）。
void ServeScreenshot(int fd) {
    if (esp_lv_adapter_lock(-1) != ESP_OK) {
        SendText(fd, 503, "Service Unavailable", "lvgl busy");
        return;
    }
    lv_draw_buf_t* shot =
        lv_snapshot_take(lv_screen_active(), LV_COLOR_FORMAT_RGB565);
    esp_lv_adapter_unlock();
    if (shot == nullptr) {
        SendText(fd, 500, "Internal Server Error", "snapshot failed");
        return;
    }

    const uint32_t w = shot->header.w;
    const uint32_t h = shot->header.h;
    const uint32_t stride = shot->header.stride;
    const uint32_t row_bytes = w * 3;
    const uint32_t pad = (4 - (row_bytes % 4)) % 4;
    const uint32_t image_size = (row_bytes + pad) * h;
    const uint32_t file_size = 54 + image_size;

    uint8_t header[54] = {};
    header[0] = 'B';
    header[1] = 'M';
    PutLE32(header + 2, file_size);
    PutLE32(header + 10, 54);
    PutLE32(header + 14, 40);
    PutLE32(header + 18, w);
    PutLE32(header + 22, h);  // 正数 = 自下而上
    PutLE16(header + 26, 1);
    PutLE16(header + 28, 24);
    PutLE32(header + 34, image_size);
    PutLE32(header + 38, 2835);
    PutLE32(header + 42, 2835);

    char http[192];
    const int http_len = std::snprintf(
        http, sizeof(http),
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: image/bmp\r\n"
        "Content-Length: %u\r\n"
        "Connection: close\r\n\r\n",
        static_cast<unsigned>(file_size));
    if (!SendAll(fd, http, static_cast<size_t>(http_len)) ||
        !SendAll(fd, header, sizeof(header))) {
        lv_draw_buf_destroy(shot);
        return;
    }

    static uint8_t line[720 * 3 + 4];
    const uint8_t pad_bytes[4] = {0, 0, 0, 0};
    for (uint32_t y = 0; y < h; ++y) {
        const uint32_t src_row = h - 1 - y;
        const auto* src = reinterpret_cast<const uint16_t*>(
            static_cast<const uint8_t*>(shot->data) + src_row * stride);
        for (uint32_t x = 0; x < w; ++x) {
            const uint16_t px = src[x];
            const uint8_t r = static_cast<uint8_t>(((px >> 11) & 0x1F) * 255 / 31);
            const uint8_t g = static_cast<uint8_t>(((px >> 5) & 0x3F) * 255 / 63);
            const uint8_t b = static_cast<uint8_t>((px & 0x1F) * 255 / 31);
            line[x * 3 + 0] = b;  // BMP 是 BGR
            line[x * 3 + 1] = g;
            line[x * 3 + 2] = r;
        }
        if (!SendAll(fd, line, row_bytes) ||
            !SendAll(fd, pad_bytes, pad)) {
            break;
        }
    }
    lv_draw_buf_destroy(shot);
    ESP_LOGI(TAG, "sent %ux%u screenshot", static_cast<unsigned>(w),
             static_cast<unsigned>(h));
}

void HandleClient(int fd) {
    char request[256] = {};
    const int n = recv(fd, request, sizeof(request) - 1, 0);
    if (n <= 0) {
        return;
    }
    if (std::strncmp(request, "GET /menu", 9) == 0) {
        // 调试用：打开"一丢"的 6 个丢弹窗，便于截图验收
        PetScreen::DebugOpenMenu();
        SendText(fd, 200, "OK", "menu");
    } else if (std::strncmp(request, "GET /open", 9) == 0) {
        // 调试用：GET /open?id=checkin 切换页面，便于远程逐页截图验收 UI
        const char* q = std::strstr(request, "id=");
        if (q != nullptr) {
            char id[32] = {};
            size_t k = 0;
            q += 3;
            while (*q != '\0' && *q != ' ' && *q != '&' && *q != '\r' &&
                   k + 1 < sizeof(id)) {
                id[k++] = *q++;
            }
            if (k > 0) {
                ESP_LOGI(TAG, "debug open module: %s", id);
                HomeScreen::RequestOpenModuleById(id);
                SendText(fd, 200, "OK", "opening");
                return;
            }
        }
        SendText(fd, 400, "Bad Request", "usage: /open?id=<module>");
    } else if (std::strncmp(request, "GET /shot.bmp", 13) == 0) {
        ServeScreenshot(fd);
    } else if (std::strncmp(request, "GET / ", 6) == 0 ||
               std::strncmp(request, "GET /\r", 6) == 0 ||
               std::strncmp(request, "GET / ", 6) == 0) {
        ServeScreenshot(fd);
    } else {
        SendText(fd, 200, "OK",
                 "screenshot: GET /shot.bmp  (24-bit BMP of the current screen)");
    }
}

// 打印 WiFi 当前 IP，方便直接拼出截图 URL。
void LogDeviceIp() {
    esp_netif_t* netif = esp_netif_get_default_netif();
    if (netif == nullptr) {
        return;
    }
    esp_netif_ip_info_t info = {};
    if (esp_netif_get_ip_info(netif, &info) == ESP_OK &&
        info.ip.addr != 0) {
        ESP_LOGI(TAG, "screenshot: http://" IPSTR ":%d/shot.bmp",
                 IP2STR(&info.ip), 8080);
    }
}

void ServerTask(void* /*arg*/) {
    while (true) {
        struct sockaddr_in client = {};
        socklen_t len = sizeof(client);
        const int fd = accept(s_listen_fd, reinterpret_cast<struct sockaddr*>(
                                                &client), &len);
        if (fd < 0) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        LogDeviceIp();
        HandleClient(fd);
        close(fd);
    }
}


void StartSocket(int port) {
    if (s_listen_fd >= 0) {
        return;
    }
    s_listen_fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s_listen_fd < 0) {
        ESP_LOGE(TAG, "socket() failed");
        return;
    }
    int reuse = 1;
    setsockopt(s_listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    struct sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(static_cast<uint16_t>(port));
    if (bind(s_listen_fd, reinterpret_cast<struct sockaddr*>(&addr),
             sizeof(addr)) != 0 ||
        listen(s_listen_fd, 2) != 0) {
        ESP_LOGE(TAG, "bind/listen failed on port %d", port);
        close(s_listen_fd);
        s_listen_fd = -1;
        return;
    }
    xTaskCreate(ServerTask, "shot_srv", 6144, nullptr, 2, nullptr);
    ESP_LOGI(TAG, "screenshot server on port %d", port);
    LogDeviceIp();  // 启动即打印可访问 URL，方便直接打开
}

}  // namespace

// 截图服务只用于调试：必须等 lwIP/tcpip 就绪后再创建 socket。
// 否则 socket() 会在 tcpip_send_msg_wait_sem 里断言（Invalid mbox），
// 开机阶段触发会直接进入重启循环。
// 真机事故：2026-12-10 固件 7f2357a，main.cc 开机即调用 Start(8080) 触发该断言。
void ScreenshotServer::Start(int port) {
    if (s_listen_fd >= 0 || s_start_task_spawned) {
        return;
    }
    s_start_task_spawned = true;
    xTaskCreate(
        [](void* arg) {
            const int p = static_cast<int>(reinterpret_cast<intptr_t>(arg));
            for (int i = 0; i < 900; ++i) {  // 最多等 90 秒
                if (NetworkReady()) {
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(100));
            }
            vTaskDelay(pdMS_TO_TICKS(1000));  // 让 tcpip 线程稳定
            StartSocket(p);
            vTaskDelete(nullptr);
        },
        "shot_start", 4096,
        reinterpret_cast<void*>(static_cast<intptr_t>(port)), 3, nullptr);
}
