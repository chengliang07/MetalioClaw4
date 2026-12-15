#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "plan_types.h"

// 计划丢客户端：口述计划 → 云端拆解成待办；待办可勾选、删除、语音改写。
//
// 接口契约（沿用设备令牌）：
//   GET    {api_base}/api/device/v1/plan/tasks?period=day|week&date=YYYY-MM-DD
//          -> {"tasks":[{id,text,done,date,period}]}
//   POST   {api_base}/api/device/v1/plan/ingest?period=day|week&date=YYYY-MM-DD
//          -> {"tasks":[...]}   （云端把一段计划拆成多条待办）
//   POST   {api_base}/api/device/v1/plan/tasks/{id}/check   {"done":true|false}
//   DELETE {api_base}/api/device/v1/plan/tasks/{id}
//   POST   {api_base}/api/device/v1/plan/tasks/{id}/edit    Content-Type: audio/wav
//          -> {"task":{id,text,done,date,period}}
class PlanClient {
public:
    static bool Fetch(const std::string& period, const std::string& date,
                      std::vector<PlanTask>& tasks, std::string& error,
                      uint32_t cancel_token = 0);
    // 上传一段口述计划，成功时 out 里是拆解后的完整列表。
    static bool Ingest(const std::string& period, const std::string& date,
                       std::string wav, std::vector<PlanTask>& out,
                       std::string& error, uint32_t cancel_token = 0);
    // 直接按文本新增待办（MCP/语音对话里由大模型拆好后再调，省掉录音上传）。
    static bool AddTasks(const std::vector<std::string>& texts,
                         std::string& error, uint32_t cancel_token = 0);
    // 直接改文本（页面里用键盘改，不再走语音）
    static bool UpdateText(const std::string& id, const std::string& text,
                           std::string& error, uint32_t cancel_token = 0);
    static bool SetDone(const std::string& id, bool done, std::string& error,
                        uint32_t cancel_token = 0);
    static bool Remove(const std::string& id, std::string& error,
                       uint32_t cancel_token = 0);
    // 对着某条待办说怎么改，云端返回更新后的这条。
    static bool EditWithVoice(const std::string& id, std::string wav,
                              PlanTask& out, std::string& error,
                              uint32_t cancel_token = 0);
    // 直接把一段 WAV 丢给云端 ASR，拿回文字（不走一丢语音通道）。
    static bool Recognize(std::string wav, std::string& text,
                          std::string& error);
    static std::string Today();

    // 请求取消机制：页面离开或用户取消时，在途请求（语音拆条/改写/新增等
    // 长上传，以及带 token 的普通请求）应尽快中止。
    // 用法：发起请求的线程创建前先 BeginRequest() 拿 token，传给对应接口；
    // 取消方调用 CancelRequests()，所有已发出的 token 立即失效。
    // token 传 0（默认）表示该请求不可取消（供 device_warmup / MCP 等调用方）。
    static uint32_t BeginRequest();
    static void CancelRequests();
};
