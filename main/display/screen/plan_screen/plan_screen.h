#pragma once

#include "lvgl.h"
#include "screen_util.h"

// ---------------------------------------------------------------------------
// PlanScreen —— 计划丢
//
// 学生口述每天/每周的计划，云端 AI 拆成待办：
//   - 顶部：返回、标题、今日/本周切换
//   - 列表：勾选完成、删除、点条目进入编辑（可语音改写）
//   - 底部：说计划（录音 → 取消 / 确认上传）
// ---------------------------------------------------------------------------
class PlanScreen {
public:
    static lv_obj_t* Create(lv_obj_t* return_screen = nullptr);
    static void LifecycleCallback(screen_lifecycle_event_t event);
};
