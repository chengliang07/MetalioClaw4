#pragma once

#include <string>
#include <vector>

#include "checkin_types.h"

// 打卡丢客户端：读取老师从后台（Supabase + Vercel）推送的打卡任务。
//
// 接口契约（与设备令牌同一套鉴权）：
//   GET  {api_base}/api/device/v1/checkin/tasks?date=YYYY-MM-DD
//        -> {"tasks":[{id,title,module,date,done}]}
//   POST {api_base}/api/device/v1/checkin/tasks/{id}/check
//        body {"done":true|false} -> {"ok":true}
//
// NVS namespace "podcast"：device_token 为设备 Bearer Token。
class CheckinClient {
public:
    static bool Fetch(std::string& date, std::vector<CheckinTask>& tasks,
                      std::string& error);
    static bool SetDone(const std::string& id, bool done, std::string& error);
    // 今天的本地日期 YYYY-MM-DD；时间没同步时返回空串。
    static std::string Today();
};
