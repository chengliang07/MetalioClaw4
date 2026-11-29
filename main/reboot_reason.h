#ifndef REBOOT_REASON_H
#define REBOOT_REASON_H

// 记录"上一次是谁要求重启的"，写进 NVS，开机时打印出来。
//
// 背景：设备出现过连上 WiFi 后反复重启的情况，串口显示 rst:0xc (SW_CPU_RESET)
// —— 属于软件主动重启，不是崩溃。能主动重启的代码只有四处，但如果重启发生时
// 没人在看串口，现场信息就丢了。这里在重启前把原因落到 NVS，下次开机第一行
// 日志就能看到 last_reboot=xxx，无需复现即可定位。

#include <string>

#include <esp_log.h>

#include "settings.h"

namespace RebootReason {

inline void Set(const char* reason) {
    Settings settings("sys", true);
    settings.SetString("last_reboot", (reason != nullptr) ? reason : "unknown");
    // 重启前必须落盘，否则这次写入会丢
    Settings::Flush(800);
}

inline const std::string& Last() {
    static std::string cached;
    Settings settings("sys", false);
    cached = settings.GetString("last_reboot", "none");
    return cached;
}

inline void LogAtBoot(int reset_reason) {
    ESP_LOGI("BOOT", "reset_reason=%d last_reboot=%s", reset_reason,
             Last().c_str());
}

}  // namespace RebootReason

#endif  // REBOOT_REASON_H
