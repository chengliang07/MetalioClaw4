#pragma once

#include <string>
#include <vector>

#include "checkin_types.h"

// 打卡丢客户端：只做「拉当前周期待办 + 勾选完成」。
//
// 接口契约：
//   GET  {api_base}/api/device/v1/checkin/tasks?date=YYYY-MM-DD
//        -> {"period":{"start","end","label"} | null,
//            "tasks":[{id,text,done,done_at}]}
//   POST {api_base}/api/device/v1/checkin/tasks/{id}/check   {"done":true|false}
//        -> {"ok":true}
class CheckinClient {
public:
    static bool Fetch(const std::string& date, std::vector<CheckinTask>& tasks,
                      CheckinPeriod& period, std::string& error);
    static bool SetDone(const std::string& id, bool done, std::string& error);
    static std::string Today();
};
