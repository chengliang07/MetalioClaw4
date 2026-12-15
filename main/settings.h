#ifndef SETTINGS_H
#define SETTINGS_H

#include <string>
#include <functional>
#include <nvs_flash.h>

class Settings {
public:
    Settings(const std::string& ns, bool read_write = false);
    ~Settings();

    std::string GetString(const std::string& key, const std::string& default_value = "");
    void SetString(const std::string& key, const std::string& value);
    int32_t GetInt(const std::string& key, int32_t default_value = 0);
    void SetInt(const std::string& key, int32_t value);
    bool GetBool(const std::string& key, bool default_value = false);
    void SetBool(const std::string& key, bool value);
    void EraseKey(const std::string& key);
    void EraseAll();

    // 在内部 RAM 栈的专用任务上串行执行所有 NVS 写入。
    // 返回 false 表示队列满/写任务不可用，本次写入被丢弃（同时会打错误日志）。
    static bool EnqueueWrite(const std::string& ns,
                             const std::function<void(nvs_handle_t)>& fn);
    // 等排队的写入 + 正在执行的写入全部落盘（最多等 timeout_ms）。写完就立刻重启的路径
    // （例如 wifi_board 的 ResetWifiConfiguration）必须调用它。
    static bool Flush(uint32_t timeout_ms = 1000);

private:
    // 写入型对象不在构造时打开 NVS，避免在 LVGL 任务里触发 Flash 操作。
    nvs_handle_t Handle();

    std::string ns_;
    nvs_handle_t nvs_handle_ = 0;
    bool read_write_ = false;
};

#endif
