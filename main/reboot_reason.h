#ifndef REBOOT_REASON_H
#define REBOOT_REASON_H

// 记录"上一次是谁要求重启的"，并防止重启风暴。
//
// 背景：设备出现过"连上 WiFi 后自己重启几遍，之后又恢复正常"的情况。串口显示
// rst:0xc (SW_CPU_RESET)，属于软件主动重启。无论是服务器下发的 reboot、网络切换
// 还是升级流程，只要出现"短时间内连续重启"，都应该被拦住并留下证据。
//
// 提供两类能力：
// 1. RebootReason::Set / Last / LogAtBoot —— 记录原因到 NVS，开机打印
// 2. RebootStorm::OnBoot / NoteReboot / TickHealthy —— 连续快速重启计数与抑制

#include <string>

#include <esp_log.h>
#include <esp_timer.h>

#include "settings.h"

namespace RebootReason {

inline void Set(const char* reason) {
    Settings settings("sys", true);
    settings.SetString("last_reboot", (reason != nullptr) ? reason : "unknown");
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

namespace RebootStorm {

// 上次重启时设备已经运行了多久（毫秒）；小于阈值就认为"没活够就重启了"
constexpr int64_t kShortLifeMs = 120 * 1000;
// 连续短命重启达到这个次数后，抑制自动重启请求
constexpr int kMaxStreak = 3;
// 连续正常运行超过这个时间，认为已恢复健康，清零计数
constexpr int64_t kHealthyUptimeMs = 5 * 60 * 1000;

inline int LoadStreak() {
    Settings settings("sys", false);
    return settings.GetInt("boot_streak", 0);
}

// 开机时调用：如果上一次运行时间很短，则累加连续短命重启次数
inline void OnBoot() {
    Settings settings("sys", true);
    const int32_t last_uptime_ms = settings.GetInt("last_uptime_ms", 0);
    int32_t streak = settings.GetInt("boot_streak", 0);
    if (last_uptime_ms > 0 && last_uptime_ms < kShortLifeMs) {
        streak += 1;
    } else if (last_uptime_ms >= kShortLifeMs) {
        streak = 0;
    }
    settings.SetInt("boot_streak", streak);
    Settings::Flush(800);
    if (streak >= kMaxStreak) {
        ESP_LOGW("BOOT",
                 "reboot storm detected (streak=%d, last_uptime=%dms) — "
                 "auto reboots will be suppressed",
                 static_cast<int>(streak), static_cast<int>(last_uptime_ms));
    }
}

// 即将重启时调用：记下本次运行了多久，供下次开机判断
inline void NoteReboot() {
    Settings settings("sys", true);
    settings.SetInt("last_uptime_ms",
                    static_cast<int32_t>(esp_timer_get_time() / 1000));
    Settings::Flush(800);
}

// 当前是否应当抑制"自动类"重启请求
inline bool ShouldSuppress() { return LoadStreak() >= kMaxStreak; }

// 周期性调用（例如 1 分钟一次）：长时间正常运行后清零计数
inline void TickHealthy() {
    if (esp_timer_get_time() / 1000 < kHealthyUptimeMs) {
        return;
    }
    Settings settings("sys", false);
    if (settings.GetInt("boot_streak", 0) == 0 &&
        settings.GetInt("last_uptime_ms", 0) == 0) {
        return;
    }
    Settings write("sys", true);
    write.SetInt("boot_streak", 0);
    write.SetInt("last_uptime_ms", 0);
    Settings::Flush(800);
    ESP_LOGI("BOOT", "reboot storm counter cleared (uptime healthy)");
}

}  // namespace RebootStorm

#endif  // REBOOT_REASON_H
