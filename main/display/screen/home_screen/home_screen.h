#pragma once

#include "lvgl.h"

class HomeScreen {
public:
    // Create a fullscreen "home" page on a 720x720 panel.
    // Lays out app icons in a 3x3 grid (phone-style) with the icon name
    // shown directly below each icon. Returns the created LVGL screen
    // object (parent = NULL).
    static lv_obj_t* Create();
    static void RefreshStatusBar();
    // 下次进入主屏时从第一页开始（用于主题切换等场景）。
    static void ResetToFirstPage();

    // PWR_KEY 长按后弹出 [重启 / 关机] 对话框（须在 LVGL 线程调用）。
    static void ShowPowerOptionsDialog();
    // 从当前屏幕打开播客，返回时回到同一个来源屏（学伴语音入口）。
    // 线程安全：内部投递到 LVGL 线程执行。
    static void RequestOpenModuleById(const char* id);
    static void RequestOpenPodcastFromCurrentScreen();
    static void RequestOpenEnglishFromCurrentScreen();
    static void RequestOpenOralFromCurrentScreen();
    static void RequestOpenPetFromCurrentScreen();
    // 子页面返回首页后清掉"当前模块"记录，保证语音打开模块/首页图标逻辑正常。
    static void ClearCurrentModuleId();
    // 开机就绪后自动进入一丢学伴（等价于点击首页图标）。
    static void RequestOpenChat();
    // 软件关机（UI / 空闲策略共用）。
    static void RequestSystemShutdown(const char* reason);

    // 无操作进入待机 / 累计关机时长（分钟），0 表示关闭。已迁移到 idle_power_policy。
    static int GetIdleShutdownMinutes();
    static void SetIdleShutdownMinutes(int minutes);
    static int GetIdleStandbyMinutes();
    static void SetIdleStandbyMinutes(int minutes);
};
