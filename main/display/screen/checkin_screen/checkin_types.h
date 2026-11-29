#pragma once

#include <string>

// 一条打卡任务：来自后台老师推送（Supabase + Vercel）。
struct CheckinTask {
    std::string id;
    std::string title;
    std::string module;  // english / oral / podcast / pet / math ...
    std::string date;    // 2026-11-30
    bool done = false;
};
