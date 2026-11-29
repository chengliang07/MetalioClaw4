#pragma once

#include <string>

// 计划丢的一条待办：由学生口述计划后由云端 AI 拆解得到。
struct PlanTask {
    std::string id;
    std::string text;
    std::string date;    // 2026-11-30
    std::string period;  // day / week
    bool done = false;
};
