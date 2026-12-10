#pragma once

// 调试用截图服务：局域网内 GET http://<device-ip>:8080/shot.bmp 可取当前屏幕。
// 只在开发调试时启动（main.cc 里按需调用），生产默认不启动。
class ScreenshotServer {
public:
    static void Start(int port = 8080);
};
