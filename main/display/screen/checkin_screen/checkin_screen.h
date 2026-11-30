#pragma once

#include "lvgl.h"
#include "screen_util.h"

// ---------------------------------------------------------------------------
// CheckinScreen —— 打卡丢
//
// 展示后台老师推送的打卡任务：
//   - 顶部返回 + 标题 + 刷新
//   - 每条任务一行：勾选圈、任务标题、日期 + 所属模块
//   - 点勾选圈切换完成状态（写回后台）
//   - 点这一行其余区域直接跳到任务对应的模块
// ---------------------------------------------------------------------------
class CheckinScreen {
public:
    static lv_obj_t* Create(lv_obj_t* return_screen = nullptr);
    static void LifecycleCallback(screen_lifecycle_event_t event);
};
