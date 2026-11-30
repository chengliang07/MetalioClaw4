#pragma once

#include <string>

// 打卡丢：老师推送的一个打卡周期（默认本周一~周日）。
struct CheckinPeriod {
    bool valid = false;
    std::string start;  // 2026-11-30
    std::string end;    // 2026-12-06
    std::string label;  // 11月30日-12月6日
};

// 周期内的一条待办：设备端只查看 + 勾选，不新建/编辑/删除。
struct CheckinTask {
    std::string id;
    std::string text;
    bool done = false;
    std::string done_at;  // 2026-12-01T10:00:00+08:00，未完成时为空
};
