#pragma once

#include <string>

#include "lvgl.h"
#include "screen_util.h"

// ---------------------------------------------------------------------------
// RadioScreen
//
// 720x720 网络电台界面：HLS（m3u8）直播 + gmf_fft 频谱律动可视化。
//   - LOAD：暂停系统语音链路，启动 HLS 播放与频谱任务
//   - UNLOAD：停止播放并恢复唤醒词等系统音频
//   - 右上角 / 标题可打开台表，点击切换电台流
// ---------------------------------------------------------------------------
class RadioScreen {
public:
    // return_module_id：从哪个模块进来的（如 "pet"）。
    // 返回键优先回到该模块，空则回桌面。
    static lv_obj_t* Create(const std::string& return_module_id = std::string());
    static void LifecycleCallback(screen_lifecycle_event_t event);
};
