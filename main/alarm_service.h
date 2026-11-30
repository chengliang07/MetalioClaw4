#ifndef ALARM_SERVICE_H
#define ALARM_SERVICE_H

// 闹钟 / 提醒服务（固件级常驻，不依赖任何页面）
//
// 设计要点：
// - 由 app_main 在开机时启动，独立于"一丢"页面：页面没打开也能响
// - 声音/震动/屏幕卡片全部走本地能力，断网也能提醒
// - 时间来自 SNTP；没有对时的时候拒绝创建"几点几分"的闹钟，
//   避免出现"设了但永远不响"的假象
// - 支持一次性（N 分钟后）与每日重复两种
// - 任务通过 MCP 工具布置（语音 -> 大模型 -> 工具调用）

#include <cstdint>
#include <string>
#include <vector>

class AlarmService {
public:
    static AlarmService& Get();

    // 开机调用一次：装载 NVS 中的闹钟、启动每秒轮询、启动 SNTP 对时
    void Start();

    // 相对时间：minutes 分钟后提醒（一次性）。返回闹钟 id，失败返回 -1
    int SetAfterMinutes(int minutes, const std::string& label,
                        int64_t* trigger_epoch);

    // 绝对时间：每天 hour:minute 提醒（daily=true）或下一次 hour:minute（daily=false）
    int SetAtTime(int hour, int minute, bool daily, const std::string& label,
                  int64_t* trigger_epoch);

    // 取消：id>0 取消指定闹钟；id<=0 取消全部
    bool Cancel(int id, int* cancelled_count);

    // 供 MCP 返回给模型的自然语言描述
    std::string Describe() const;

    bool TimeSynced() const;

    // 在独立任务里执行的播报实现（解码 OGG 需要较大栈，不能放 esp_timer 回调里）
    static void FireNow(const std::string& label);

private:
    struct Alarm {
        int id = 0;
        int hour = 0;
        int minute = 0;
        bool daily = false;
        bool enabled = true;
        int64_t at_epoch = 0;   // 下一次触发的绝对时间（秒）
        std::string label;
        int32_t last_fired_day = -1;  // 每日闹钟去重：上次触发的"年月日"编号
    };

    void Load();
    void Save() const;
    void Tick();
    void Fire(const Alarm& alarm);
    static int64_t NowEpoch();
    static int DayIndex(int64_t epoch);
    static bool ComputeDailyNext(int hour, int minute, int64_t* out_epoch);
    void StartTimeSync();

    std::vector<Alarm> alarms_;
    int next_id_ = 1;
    bool started_ = false;
    bool sntp_started_ = false;
};

#endif  // ALARM_SERVICE_H
