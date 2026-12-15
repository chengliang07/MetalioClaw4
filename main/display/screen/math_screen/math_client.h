#pragma once

#include <string>
#include <vector>

#include "math_types.h"

// 数学丢客户端：老师推送的讲题任务 + 学生录音上传 + 云端批改结果。
//
// 接口契约（沿用设备令牌）：
//   GET  {api_base}/api/device/v1/math/tasks?date=YYYY-MM-DD
//        -> {"tasks":[{id,title,problem,date,attempts,status,feedback}]}
//   POST {api_base}/api/device/v1/math/tasks/{id}/attempts
//        Content-Type: audio/wav，body 为 WAV 数据
//        -> {"attempt":2,"status":"grading"}
//   GET  {api_base}/api/device/v1/math/tasks/{id}/feedback
//        -> {"status":"grading|done","feedback":"...","attempts":2}
class MathClient {
public:
    static bool Fetch(const std::string& date, std::vector<MathTask>& tasks,
                      std::string& error);
    // 上传一段讲解录音；成功时 out.attempts 为服务端记的尝试次数。
    static bool UploadAttempt(const std::string& id, std::string wav,
                              MathTask& out, std::string& error);
    // 拉批改结果；status 为 "done" 时 feedback 有内容。
    static bool FetchFeedback(const std::string& id, MathTask& out,
                              std::string& error);
    static std::string Today();
    // 最近一次列表请求的调试摘要（HTTP 状态 + 响应片段），用于页面空列表时自证。
    static std::string LastDebug();
    // 后台补历史（include_past / 回翻昨天），失败不影响主列表。
    static bool FetchHistory(std::vector<MathTask>& tasks, std::string& error);

    // 同步读取上次成功拉取的题单缓存（NVS），供页面首屏立即渲染，
    // 之后再由 Fetch 在后台刷新。没有缓存时返回 false。
    static bool LoadCachedTasks(std::vector<MathTask>& tasks);
};
