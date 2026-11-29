#pragma once

#include "lvgl.h"
#include "screen_util.h"

// ---------------------------------------------------------------------------
// MathScreen —— 数学丢（费曼讲题）
//
//   1. 列表：老师推送的讲题任务，显示日期、已讲次数、批改状态
//   2. 详情：题目 + 老师反馈 + 录音按钮
//   3. 录音：点「开始讲题」录，点「停止」结束，可取消或确认上传
//   4. 批改：上传后等云端反馈，反馈文字直接显示在页面上
//   5. 每道题最多讲 3 次，讲完可再讲一次
// ---------------------------------------------------------------------------
class MathScreen {
public:
    static lv_obj_t* Create(lv_obj_t* return_screen = nullptr);
    static void LifecycleCallback(screen_lifecycle_event_t event);
};
