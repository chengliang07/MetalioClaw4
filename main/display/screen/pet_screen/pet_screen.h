#pragma once

#include "lvgl.h"
#include "screen_util.h"

class PetScreen {
public:
    static lv_obj_t* Create(lv_obj_t* return_screen = nullptr);
    static void LifecycleCallback(screen_lifecycle_event_t event);

    // 语音对话：宠物页在前台时，聊天消息改投到宠物页字幕。
    // 由 LVAdapterDisplay::SetChatMessage 在持有 esp_lv_adapter 锁后调用。
    static bool IsActive();
    static void ShowUserText(const char* text);
    static void ShowAssistantText(const char* text);
    static void ClearText();
    // 在对话框里给一句提示（临时状态文案），供其它页面跳转过来时使用。
    static void ShowHint(const char* text);

    // 语音触发的动作：stomp / bow / turn / hop / wave / stretch / sleep /
    // heart / wink。任意线程可调用，内部投递到 LVGL 线程执行。
    static void PlayMotionById(const char* motion);

    // 调试用：打开"6 个丢"弹窗（远程截图验收 UI）
    static void DebugOpenMenu();
};
