#pragma once

#include <cstdint>
#include <string>

#include "english_types.h"

// 提交结果分类：4xx 重试没有意义，5xx/网络错误才值得退避重试。
enum class EnglishSubmitOutcome : uint8_t {
    kOk = 0,
    kClientError,  // HTTP 4xx（或本地未配置）：丢弃并提示，不重试
    kRetryable,    // HTTP 5xx / 网络错误 / 读取失败：可退避重试
};

class EnglishClient {
public:
    static EnglishTaskList FetchTasks(std::string& error);
    static EnglishReview FetchReview(const std::string& task_id,
                                     std::string& error);
    // http_status（可选）返回最后一次 HTTP 状态码；未拿到响应（连接失败等）为 0。
    static EnglishSubmitOutcome SubmitResult(const std::string& task_id,
                                             const std::string& word_id,
                                             const std::string& result,
                                             std::string& error,
                                             int* http_status = nullptr);
    static EnglishReview LoadCachedReview(const std::string& task_id,
                                          std::string& error);
    static bool IsReviewCacheFresh(const std::string& task_id,
                                   int max_age_seconds);
};
