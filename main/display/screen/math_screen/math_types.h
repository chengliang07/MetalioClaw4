#pragma once

#include <string>

// 一道数学讲题任务：老师从后台推送，学生用费曼法讲解并录音上传。
struct MathTask {
    std::string id;
    std::string title;
    std::string problem;
    std::string date;      // 2026-11-30
    std::string status;    // pending / grading / done
    std::string feedback;  // 云端批改文字
    int attempts = 0;      // 已经讲过几次（最多 3）
};
