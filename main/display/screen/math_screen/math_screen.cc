#include "math_screen.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cmath>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "application.h"
#include "audio_service.h"
#include "board.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "home_screen/home_screen.h"
#include "i18n.h"
#include "math_client.h"
#include "math_types.h"

LV_FONT_DECLARE(font_puhui_20_4);
LV_FONT_DECLARE(font_puhui_30_4);

namespace {

constexpr const char* TAG = "MathScreen";

constexpr int32_t kPanelSize = 720;
constexpr int kSampleRate = 16000;
constexpr int kSamplesPerFrame = kSampleRate * 60 / 1000;
constexpr int kBytesPerSample = 2;
constexpr int kMaxRecordSeconds = 60;
constexpr size_t kMaxRecordBytes =
    static_cast<size_t>(kSampleRate) * kBytesPerSample * kMaxRecordSeconds;
constexpr int kMinRecordMs = 800;
constexpr int kMaxAttempts = 3;
constexpr int kGradingPollMs = 1000;
constexpr int kGradingTimeoutMs = 90000;

constexpr uint32_t kColorBg = 0x0B1020;
constexpr uint32_t kColorCard = 0x16203A;
constexpr uint32_t kColorText = 0xF8FAFC;
constexpr uint32_t kColorSubtle = 0x94A3B8;
constexpr uint32_t kColorAccent = 0x60A5FA;
constexpr uint32_t kColorRecord = 0xDC2626;
constexpr uint32_t kColorDone = 0x34D399;

enum class Phase : uint8_t {
    List,
    Detail,
    Recording,
    Preview,
    Grading,
    Done,
};


// 双声道麦克风返回的是 L/R 交错数据，直接当单声道写进 WAV 会导致播放慢一倍，
// 这里只保留左声道（与 AI 生图页一致）。
void KeepLeftChannelOnly(std::vector<int16_t>& samples) {
    if (samples.size() < 2) {
        return;
    }
    const size_t mono_count = samples.size() / 2;
    for (size_t i = 0, j = 0; i < mono_count; ++i, j += 2) {
        samples[i] = samples[j];
    }
    samples.resize(mono_count);
}

void KEEP_LEFT_CHANNEL_ANCHOR() {}

struct Ui {
    lv_obj_t* screen = nullptr;
    lv_obj_t* list_page = nullptr;
    lv_obj_t* list = nullptr;
    lv_obj_t* list_status = nullptr;
    lv_obj_t* detail_page = nullptr;
    lv_obj_t* detail_title = nullptr;
    lv_obj_t* problem = nullptr;
    lv_obj_t* feedback = nullptr;
    lv_obj_t* attempts = nullptr;
    lv_obj_t* status = nullptr;
    lv_obj_t* record_btn = nullptr;
    lv_obj_t* cancel_btn = nullptr;
    lv_obj_t* upload_btn = nullptr;
    lv_obj_t* rec_time = nullptr;   // 录音时长 / 阶段提示
    lv_obj_t* replay_btn = nullptr; // 重听刚才的录音
    lv_obj_t* level_bar = nullptr;  // 录音电平
    lv_timer_t* tick = nullptr;     // 录音/上传进度定时器
};

Ui s_ui;
lv_obj_t* s_return_screen = nullptr;
std::vector<MathTask> s_tasks;
size_t s_current = 0;
Phase s_phase = Phase::List;
std::string s_wav;
std::atomic<bool> s_active{false};
std::atomic<bool> s_stop_recording{false};
std::atomic<uint32_t> s_session{0};
std::atomic<bool> s_fetch_busy{false};
// 列表请求代号：重试/重复触发时递增，PostFetch 只接受最新一次请求的结果。
std::atomic<uint32_t> s_fetch_gen{0};
// 列表请求看门狗：卡住就把 busy 放开，别让页面一直停在「正在加载…」
lv_timer_t* s_fetch_watch = nullptr;
uint32_t s_fetch_start_ms = 0;
std::atomic<bool> s_upload_busy{false};
// 上传/批改阶段：worker 只写这个原子枚举，显示文案由 LVGL 线程生成，
// 避免跨线程读写 std::string。
enum class UploadStage : uint8_t { Idle, Uploading, Grading };
std::atomic<UploadStage> s_upload_stage{UploadStage::Idle};
// 后台上传/批改中的题目 id（仅 LVGL 线程访问）：返回列表时据此标记"批改中"。
std::string s_upload_task_id;
std::string s_bg_grading_id;
// 列表最近一次加载失败、当前展示的是缓存/旧列表（仅 LVGL 线程访问）。
bool s_list_offline = false;
// 详情页打开期间到达的列表结果先挂起，回到列表再刷新，避免 s_current 指向漂移。
bool s_list_refresh_pending = false;

void BuildList();
// 今天的任务排前面，其余按日期倒序（历史任务也要能看到）。
void SortTasks();
void ShowDetail(size_t index);
void ShowList();
void RefreshDetailText();
void RefreshDetail();
void ApplyPhase(Phase phase);
void StartFetch();
void StartHistoryFetch();
void OnFetchWatch(lv_timer_t* timer);
void StartRecording();
void StopRecording();
void StartUpload();
void CancelPreview();
void OnTaskClicked(lv_event_t* event);

void SetListStatus(const char* text) {
    if (s_ui.list_status != nullptr) {
        lv_label_set_text(s_ui.list_status, text != nullptr ? text : "");
    }
}

void SetStatus(const char* text) {
    if (s_ui.status != nullptr) {
        lv_label_set_text(s_ui.status, text != nullptr ? text : "");
    }
}

lv_obj_t* MakeButton(lv_obj_t* parent, int32_t x, int32_t y, int32_t w,
                     int32_t h, const char* text, uint32_t color,
                     lv_event_cb_t cb) {
    lv_obj_t* btn = lv_button_create(parent);
    lv_obj_set_pos(btn, x, y);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_radius(btn, 20, LV_PART_MAIN);
    lv_obj_set_style_bg_color(btn, lv_color_hex(color), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0xFFFFFF),
                              LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(btn, LV_OPA_20, LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_set_style_shadow_width(btn, 0, LV_PART_MAIN);
    lv_obj_set_style_border_width(btn, 0, LV_PART_MAIN);
    screen_swipe_back_ignore(btn, true);
    if (cb != nullptr) {
        lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, nullptr);
    }
    lv_obj_t* label = lv_label_create(btn);
    lv_label_set_text(label, text != nullptr ? text : "");
    lv_obj_set_style_text_font(label, &font_puhui_20_4, LV_PART_MAIN);
    lv_obj_set_style_text_color(label, lv_color_hex(0xFFFFFF), LV_PART_MAIN);
    lv_obj_center(label);
    return btn;
}

void SetButtonLabel(lv_obj_t* btn, const char* text) {
    if (btn == nullptr) {
        return;
    }
    lv_obj_t* label = lv_obj_get_child(btn, 0);
    if (label != nullptr) {
        lv_label_set_text(label, text);
    }
}

void SetButtonHidden(lv_obj_t* btn, bool hidden) {
    if (btn == nullptr) {
        return;
    }
    if (hidden) {
        lv_obj_add_flag(btn, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_remove_flag(btn, LV_OBJ_FLAG_HIDDEN);
    }
}

void SetButtonColor(lv_obj_t* btn, uint32_t color) {
    if (btn == nullptr) {
        return;
    }
    lv_obj_set_style_bg_color(btn, lv_color_hex(color), LV_PART_MAIN);
}


// 录音/上传的实时反馈：时长、电平、阶段提示
uint32_t s_phase_start_ms = 0;
bool s_upload_phase = false;

void SetRecTimeText(const char* text) {
    if (s_ui.rec_time != nullptr) {
        lv_label_set_text(s_ui.rec_time, text != nullptr ? text : "");
    }
}

void OnPhaseTick(lv_timer_t* /*timer*/) {
    if (!s_active.load(std::memory_order_relaxed)) {
        return;
    }
    const uint32_t elapsed = lv_tick_elaps(s_phase_start_ms) / 1000;
    char buf[48];
    if (!s_upload_phase) {
        std::snprintf(buf, sizeof(buf), "%s %02u:%02u / %02u:%02u",
                      I18n::T("已录"), static_cast<unsigned>(elapsed / 60),
                      static_cast<unsigned>(elapsed % 60),
                      static_cast<unsigned>(kMaxRecordSeconds / 60),
                      static_cast<unsigned>(kMaxRecordSeconds % 60));
        SetRecTimeText(buf);
        if (elapsed >= static_cast<uint32_t>(kMaxRecordSeconds)) {
            s_stop_recording.store(true, std::memory_order_release);
        }
        return;
    }
    std::snprintf(buf, sizeof(buf), "%s %us", I18n::T("已等待"),
                  static_cast<unsigned>(elapsed));
    if (s_ui.status != nullptr) {
        const char* stage_text = I18n::T("正在上传…");
        if (s_upload_stage.load(std::memory_order_relaxed) ==
            UploadStage::Grading) {
            stage_text = I18n::T("老师正在批改（约 10-30 秒）…");
        }
        char line[96];
        std::snprintf(line, sizeof(line), "%s %s",
                      stage_text, buf);
        lv_label_set_text(s_ui.status, line);
    }
}

void PostLevel(int percent) {
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    lv_async_call(
        [](void* arg) {
            const int value = static_cast<int>(reinterpret_cast<intptr_t>(arg));
            if (s_ui.level_bar != nullptr) {
                lv_bar_set_value(s_ui.level_bar, value, LV_ANIM_OFF);
            }
        },
        reinterpret_cast<void*>(static_cast<intptr_t>(percent)));
}

void StartPhaseTick(bool upload) {
    s_upload_phase = upload;
    s_phase_start_ms = lv_tick_get();
    if (s_ui.tick == nullptr) {
        s_ui.tick = lv_timer_create(OnPhaseTick, 250, nullptr);
    }
}

void StopPhaseTick() {
    if (s_ui.tick != nullptr) {
        lv_timer_delete(s_ui.tick);
        s_ui.tick = nullptr;
    }
    s_upload_stage.store(UploadStage::Idle, std::memory_order_release);
}

void ApplyPhase(Phase phase) {
    s_phase = phase;
    switch (phase) {
        case Phase::Recording:
            SetButtonHidden(s_ui.record_btn, false);
            lv_obj_remove_state(s_ui.record_btn, LV_STATE_DISABLED);
            SetButtonColor(s_ui.record_btn, kColorRecord);
            SetButtonLabel(s_ui.record_btn, I18n::T("停止录音"));
            SetButtonHidden(s_ui.cancel_btn, true);
            SetButtonHidden(s_ui.upload_btn, true);
            SetButtonHidden(s_ui.replay_btn, true);
            SetButtonHidden(s_ui.level_bar, false);
            StartPhaseTick(false);
            break;
        case Phase::Preview:
            StopPhaseTick();
            SetButtonHidden(s_ui.level_bar, true);
            SetButtonHidden(s_ui.record_btn, true);
            SetButtonHidden(s_ui.cancel_btn, false);
            SetButtonHidden(s_ui.upload_btn, false);
            SetButtonHidden(s_ui.replay_btn, false);
            break;
        case Phase::Grading:
            SetButtonHidden(s_ui.level_bar, true);
            SetButtonHidden(s_ui.record_btn, false);
            lv_obj_add_state(s_ui.record_btn, LV_STATE_DISABLED);
            SetButtonColor(s_ui.record_btn, 0x475569);
            SetButtonLabel(s_ui.record_btn, I18n::T("批改中…"));
            SetButtonHidden(s_ui.cancel_btn, true);
            SetButtonHidden(s_ui.upload_btn, true);
            SetButtonHidden(s_ui.replay_btn, true);
            StartPhaseTick(true);
            break;
        case Phase::Done: {
            StopPhaseTick();
            SetButtonHidden(s_ui.level_bar, true);
            SetRecTimeText("");
            if (s_current >= s_tasks.size()) {
                break;
            }
            const MathTask& task = s_tasks[s_current];
            lv_obj_remove_state(s_ui.record_btn, LV_STATE_DISABLED);
            SetButtonHidden(s_ui.cancel_btn, true);
            SetButtonHidden(s_ui.upload_btn, true);
            SetButtonHidden(s_ui.replay_btn, true);
            if (task.attempts >= kMaxAttempts) {
                SetButtonHidden(s_ui.record_btn, true);
            } else {
                SetButtonHidden(s_ui.record_btn, false);
                SetButtonColor(s_ui.record_btn, kColorAccent);
                SetButtonLabel(s_ui.record_btn, I18n::T("再讲一次"));
            }
            break;
        }
        case Phase::Detail:
        case Phase::List:
        default:
            StopPhaseTick();
            SetButtonHidden(s_ui.level_bar, true);
            SetRecTimeText("");
            lv_obj_remove_state(s_ui.record_btn, LV_STATE_DISABLED);
            SetButtonHidden(s_ui.cancel_btn, true);
            SetButtonHidden(s_ui.upload_btn, true);
            SetButtonHidden(s_ui.replay_btn, true);
            SetButtonHidden(s_ui.record_btn, false);
            SetButtonColor(s_ui.record_btn, kColorRecord);
            SetButtonLabel(s_ui.record_btn, I18n::T("开始讲题"));
            break;
    }
}

// ---------------------------------------------------------------------------
// 列表
// ---------------------------------------------------------------------------
void SortTasks() {
    if (s_tasks.size() < 2) {
        return;
    }
    const std::string today = MathClient::Today();
    std::stable_sort(s_tasks.begin(), s_tasks.end(),
                     [&today](const MathTask& a, const MathTask& b) {
                         const bool a_today = !today.empty() && a.date == today;
                         const bool b_today = !today.empty() && b.date == today;
                         if (a_today != b_today) {
                             return a_today;
                         }
                         return a.date > b.date;
                     });
}

void BuildList() {
    if (s_ui.list == nullptr) {
        return;
    }
    lv_obj_clean(s_ui.list);

    if (s_tasks.empty()) {
        // 空状态只写状态栏文案，不在 flex 列表里塞 align 出来的控件。
        SetListStatus(I18n::T("今天还没有数学讲题任务"));
        return;
    }

    for (size_t i = 0; i < s_tasks.size(); ++i) {
        const MathTask& task = s_tasks[i];
        lv_obj_t* card = lv_button_create(s_ui.list);
        lv_obj_remove_style_all(card);
        lv_obj_set_size(card, 664, 104);
        lv_obj_set_style_bg_color(card, lv_color_hex(kColorCard), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(card, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_bg_color(card, lv_color_hex(0xFFFFFF),
                                  LV_PART_MAIN | LV_STATE_PRESSED);
        lv_obj_set_style_bg_opa(card, LV_OPA_20,
                                LV_PART_MAIN | LV_STATE_PRESSED);
        lv_obj_set_style_radius(card, 20, LV_PART_MAIN);
        lv_obj_set_style_border_width(card, 1, LV_PART_MAIN);
        lv_obj_set_style_border_color(card, lv_color_hex(0x233252),
                                      LV_PART_MAIN);
        lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_event_cb(card, OnTaskClicked, LV_EVENT_CLICKED,
                            reinterpret_cast<void*>(static_cast<uintptr_t>(i)));

        lv_obj_t* title = lv_label_create(card);
        lv_label_set_text(title, task.title.c_str());
        lv_label_set_long_mode(title, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_pos(title, 24, 22);
        lv_obj_set_size(title, 560, 30);
        lv_obj_set_style_text_font(title, &font_puhui_20_4, LV_PART_MAIN);
        lv_obj_set_style_text_color(title, lv_color_hex(kColorText),
                                    LV_PART_MAIN);
        lv_obj_remove_flag(title, LV_OBJ_FLAG_CLICKABLE);

        char meta[96];
        const char* date_text =
            task.date.empty() ? I18n::T("今天") : task.date.c_str();
        // 后台上传/批改中的题目即使本地 status 还没更新，也显示"批改中"。
        const bool grading_now =
            task.status == "grading" ||
            (!s_bg_grading_id.empty() && task.id == s_bg_grading_id);
        const char* state_text = I18n::T("待讲题");
        if (task.status == "done") {
            state_text = I18n::T("已批改");
        } else if (grading_now) {
            state_text = I18n::T("批改中");
        }
        std::snprintf(meta, sizeof(meta), "%s · %s · %d/%d", date_text,
                      state_text, task.attempts, kMaxAttempts);
        lv_obj_t* meta_label = lv_label_create(card);
        lv_label_set_text(meta_label, meta);
        lv_obj_set_pos(meta_label, 24, 62);
        lv_obj_set_style_text_font(meta_label, &font_puhui_20_4,
                                   LV_PART_MAIN);
        lv_obj_set_style_text_color(
            meta_label,
            lv_color_hex(task.status == "done"
                             ? kColorDone
                             : (grading_now ? kColorAccent : kColorSubtle)),
            LV_PART_MAIN);
        lv_obj_remove_flag(meta_label, LV_OBJ_FLAG_CLICKABLE);
    }
}

int ClampAttempts(int attempts) {
    if (attempts < 0) {
        return 0;
    }
    return attempts > kMaxAttempts ? kMaxAttempts : attempts;
}

// 详情页的唯一刷新入口：次数、文案、按钮状态一起更新，避免"已讲满"与 x/3 打架。
void RefreshDetail() {
    if (s_current >= s_tasks.size()) {
        return;
    }
    s_tasks[s_current].attempts = ClampAttempts(s_tasks[s_current].attempts);
    RefreshDetailText();
    if (s_tasks[s_current].attempts >= kMaxAttempts) {
        SetStatus(I18n::T("这道题已经讲满 3 次"));
    } else if (s_tasks[s_current].status == "grading") {
        SetStatus(I18n::T("上次录音还在批改中，可以再讲一次"));
    } else {
        SetStatus(I18n::T("点「开始讲题」，把思路讲清楚"));
    }
}

void RefreshDetailText() {
    if (s_current >= s_tasks.size()) {
        return;
    }
    const MathTask& task = s_tasks[s_current];
    if (s_ui.detail_title != nullptr) {
        lv_label_set_text(s_ui.detail_title, task.title.c_str());
    }
    if (s_ui.problem != nullptr) {
        lv_label_set_text(s_ui.problem,
                          task.problem.empty() ? I18n::T("（题目内容为空）")
                                               : task.problem.c_str());
    }
    if (s_ui.feedback != nullptr) {
        if (task.feedback.empty()) {
            lv_label_set_text(s_ui.feedback,
                              I18n::T("讲完上传后，这里会出现老师的批改反馈"));
            lv_obj_set_style_text_color(s_ui.feedback,
                                        lv_color_hex(kColorSubtle),
                                        LV_PART_MAIN);
        } else {
            lv_label_set_text(s_ui.feedback, task.feedback.c_str());
            lv_obj_set_style_text_color(s_ui.feedback,
                                        lv_color_hex(kColorText),
                                        LV_PART_MAIN);
        }
    }
    if (s_ui.attempts != nullptr) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%s %d/%d", I18n::T("已讲次数"),
                      task.attempts, kMaxAttempts);
        lv_label_set_text(s_ui.attempts, buf);
    }
}

void ShowDetail(size_t index) {
    if (index >= s_tasks.size()) {
        return;
    }
    s_current = index;
    s_wav.clear();
    RefreshDetail();
    ApplyPhase(Phase::Detail);
    if (s_ui.list_page != nullptr) {
        lv_obj_add_flag(s_ui.list_page, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_ui.detail_page != nullptr) {
        lv_obj_remove_flag(s_ui.detail_page, LV_OBJ_FLAG_HIDDEN);
    }
}

void ShowList() {
    s_stop_recording.store(true, std::memory_order_release);
    // 返回列表/取消录音时把阶段计时器停掉，避免后台定时器继续改隐藏详情页。
    StopPhaseTick();
    SetRecTimeText("");
    s_wav.clear();
    s_phase = Phase::List;
    // 后台上传/批改还没结束就返回列表：把对应题目标成"批改中"并提示，
    // 结果回来后会按题目 id 更新列表（见 PostUpload）。
    const bool bg_grading =
        s_upload_busy.load(std::memory_order_relaxed) &&
        !s_upload_task_id.empty();
    if (bg_grading) {
        s_bg_grading_id = s_upload_task_id;
    }
    if (s_ui.detail_page != nullptr) {
        lv_obj_add_flag(s_ui.detail_page, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_ui.list_page != nullptr) {
        lv_obj_remove_flag(s_ui.list_page, LV_OBJ_FLAG_HIDDEN);
    }
    BuildList();
    if (bg_grading) {
        SetListStatus(I18n::T("后台批改中，完成后会更新列表"));
    }
    // 详情页期间被挂起的刷新请求，回到列表后补发。
    if (s_list_refresh_pending &&
        !s_fetch_busy.load(std::memory_order_relaxed)) {
        s_list_refresh_pending = false;
        StartFetch();
    }
}

// ---------------------------------------------------------------------------
// 拉任务列表
// ---------------------------------------------------------------------------
struct FetchResult {
    uint32_t session = 0;
    uint32_t generation = 0;
    bool ok = false;
    std::string error;
    std::vector<MathTask> tasks;
};

void PostFetch(FetchResult* result) {
    if (lv_async_call(
            [](void* data) {
                std::unique_ptr<FetchResult> resolved(
                    static_cast<FetchResult*>(data));
                if (resolved->session !=
                        s_session.load(std::memory_order_relaxed) ||
                    resolved->generation !=
                        s_fetch_gen.load(std::memory_order_relaxed)) {
                    return;
                }
                s_fetch_busy.store(false, std::memory_order_release);
                if (!resolved->ok) {
                    // 失败保留旧列表；内存列表为空时用 Fetch 回填的缓存兜底。
                    if (s_tasks.empty() && !resolved->tasks.empty()) {
                        s_tasks = std::move(resolved->tasks);
                        SortTasks();
                        BuildList();
                    }
                    s_list_offline = !s_tasks.empty();
                    // 未绑定/未授权不是网络抖动，直接显示原因（列表照旧保留）。
                    const bool account_issue =
                        resolved->error.find("未绑定") != std::string::npos ||
                        resolved->error.find("未授权") != std::string::npos;
                    if (account_issue) {
                        SetListStatus(resolved->error.c_str());
                    } else if (s_list_offline) {
                        SetListStatus(
                            I18n::T("离线缓存 · 网络异常，点刷新重试"));
                    } else {
                        SetListStatus(I18n::T("网络异常，点刷新重试"));
                    }
                    ESP_LOGW(TAG, "fetch failed: %s (tasks=%u)",
                             resolved->error.c_str(),
                             static_cast<unsigned>(s_tasks.size()));
                    return;
                }
                // 详情页开着时不能整表替换 s_tasks（s_current 会指到别的题），
                // 先挂起，回到列表再刷新。
                if (s_phase != Phase::List) {
                    s_list_refresh_pending = true;
                    return;
                }
                s_list_refresh_pending = false;
                s_list_offline = false;
                s_tasks = std::move(resolved->tasks);
                SortTasks();
                BuildList();
                // 页面只显示中文；原始响应摘要只进日志，不给学生看。
                SetListStatus(s_tasks.empty()
                                  ? I18n::T("今天还没有数学讲题任务")
                                  : "");
                // 主列表已经出图，历史随后台请求补进来。
                StartHistoryFetch();
            },
            result) != LV_RESULT_OK) {
        s_fetch_busy.store(false, std::memory_order_release);
        delete result;
    }
}

void OnFetchWatch(lv_timer_t* /*timer*/) {
    if (!s_active.load(std::memory_order_relaxed)) {
        return;
    }
    if (!s_fetch_busy.load(std::memory_order_relaxed)) {
        return;
    }
    const uint32_t elapsed = lv_tick_elaps(s_fetch_start_ms);
    if (elapsed > 15000) {
        ESP_LOGW(TAG, "fetch watchdog: stuck %ums, release", elapsed);
        s_fetch_busy.store(false, std::memory_order_release);
        SetListStatus(I18n::T("网络有点慢，点刷新重试"));
    } else if (elapsed > 8000) {
        SetListStatus(I18n::T("网络有点慢，正在重试…"));
    }
}

struct HistoryResult {
    uint32_t session = 0;
    bool ok = false;
    std::vector<MathTask> tasks;
};

void PostHistory(HistoryResult* result) {
    if (lv_async_call(
            [](void* data) {
                std::unique_ptr<HistoryResult> resolved(
                    static_cast<HistoryResult*>(data));
                if (resolved->session !=
                    s_session.load(std::memory_order_relaxed)) {
                    return;
                }
                if (!resolved->ok || resolved->tasks.empty()) {
                    return;
                }
                // 用户已经进了详情：不替换列表，避免 s_current 指向漂移。
                if (s_phase != Phase::List) {
                    return;
                }
                s_list_offline = false;
                s_tasks = std::move(resolved->tasks);
                SortTasks();
                BuildList();
                if (!s_tasks.empty()) {
                    SetListStatus("");
                }
            },
            result) != LV_RESULT_OK) {
        delete result;
    }
}

// 历史在后台补，主列表不等它，进页面才快。
void StartHistoryFetch() {
    auto* context = new HistoryResult{};
    context->session = s_session.load(std::memory_order_relaxed);
    if (xTaskCreate(
            [](void* arg) {
                auto* result = static_cast<HistoryResult*>(arg);
                std::string error;
                result->ok = MathClient::FetchHistory(result->tasks, error);
                PostHistory(result);
                vTaskDelete(nullptr);
            },
            "math_history", 8192, context, 2, nullptr) != pdPASS) {
        delete context;
    }
}

void StartFetch() {
    if (s_fetch_busy.exchange(true)) {
        // 上一次还卡着：超过 15 秒就强制放开重试，否则永远刷不出来。
        if (lv_tick_elaps(s_fetch_start_ms) < 15000) {
            return;
        }
        ESP_LOGW(TAG, "fetch stuck >15s, retry anyway");
        s_fetch_busy.store(false, std::memory_order_release);
        s_fetch_busy.store(true, std::memory_order_release);
    }
    s_fetch_start_ms = lv_tick_get();
    if (s_tasks.empty()) {
        SetListStatus(I18n::T("正在加载…"));
    } else if (s_phase == Phase::List) {
        SetListStatus(I18n::T("正在刷新…"));
    }
    auto* context = new FetchResult{};
    context->session = s_session.load(std::memory_order_relaxed);
    context->generation =
        s_fetch_gen.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (xTaskCreate(
            [](void* arg) {
                auto* result = static_cast<FetchResult*>(arg);
                result->ok = MathClient::Fetch(MathClient::Today(),
                                               result->tasks, result->error);
                PostFetch(result);
                vTaskDelete(nullptr);
            },
            "math_fetch", 8192, context, 4, nullptr) != pdPASS) {
        s_fetch_busy.store(false, std::memory_order_release);
        delete context;
        SetListStatus(I18n::T("讲题请求启动失败"));
    }
}

// ---------------------------------------------------------------------------
// 录音
// ---------------------------------------------------------------------------
struct RecordResult {
    uint32_t session = 0;
    size_t index = 0;
    std::string id;
    bool ok = false;
    std::string error;
    std::string wav;
    int duration_ms = 0;
};

void FillWavHeader(uint8_t* hdr, uint32_t data_bytes) {
    const uint32_t sample_rate = kSampleRate;
    const uint16_t channels = 1;
    const uint16_t bits = 16;
    const uint32_t byte_rate = sample_rate * channels * bits / 8;
    const uint16_t block_align = channels * bits / 8;
    const uint32_t riff_size = 36 + data_bytes;
    auto put32 = [](uint8_t* p, uint32_t v) {
        p[0] = v & 0xFF;
        p[1] = (v >> 8) & 0xFF;
        p[2] = (v >> 16) & 0xFF;
        p[3] = (v >> 24) & 0xFF;
    };
    auto put16 = [](uint8_t* p, uint16_t v) {
        p[0] = v & 0xFF;
        p[1] = (v >> 8) & 0xFF;
    };
    std::memcpy(hdr, "RIFF", 4);
    put32(hdr + 4, riff_size);
    std::memcpy(hdr + 8, "WAVE", 4);
    std::memcpy(hdr + 12, "fmt ", 4);
    put32(hdr + 16, 16);
    put16(hdr + 20, 1);
    put16(hdr + 22, channels);
    put32(hdr + 24, sample_rate);
    put32(hdr + 28, byte_rate);
    put16(hdr + 32, block_align);
    put16(hdr + 34, bits);
    std::memcpy(hdr + 36, "data", 4);
    put32(hdr + 40, data_bytes);
}

void PostRecord(RecordResult* result) {
    if (lv_async_call(
            [](void* data) {
                std::unique_ptr<RecordResult> resolved(
                    static_cast<RecordResult*>(data));
                if (resolved->session !=
                    s_session.load(std::memory_order_relaxed)) {
                    return;
                }
                // 已返回列表 / 切到别的题 / 重新进了详情：旧录音结果丢弃，
                // 不要套到当前题上。
                if (s_phase != Phase::Recording ||
                    resolved->index != s_current ||
                    s_current >= s_tasks.size() ||
                    s_tasks[s_current].id != resolved->id) {
                    return;
                }
                if (!resolved->ok) {
                    ApplyPhase(Phase::Detail);
                    SetStatus(resolved->error.c_str());
                    return;
                }
                s_wav = std::move(resolved->wav);
                ApplyPhase(Phase::Preview);
                char buf[64];
                std::snprintf(buf, sizeof(buf), "%s %d.%d s",
                              I18n::T("已录"), resolved->duration_ms / 1000,
                              (resolved->duration_ms / 100) % 10);
                SetStatus(buf);
            },
            result) != LV_RESULT_OK) {
        delete result;
    }
}

void StartRecording() {
    if (s_current >= s_tasks.size()) {
        return;
    }
    ApplyPhase(Phase::Recording);
    SetStatus(I18n::T("正在录音，讲完点「停止」"));
    s_stop_recording.store(false, std::memory_order_release);

    auto* context = new RecordResult{};
    context->session = s_session.load(std::memory_order_relaxed);
    context->index = s_current;
    context->id = s_tasks[s_current].id;

    if (xTaskCreate(
            [](void* arg) {
                auto* result = static_cast<RecordResult*>(arg);
                auto& as = Application::GetInstance().GetAudioService();
                void* raw = heap_caps_malloc(kMaxRecordBytes,
                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                if (raw == nullptr) {
                    raw = heap_caps_malloc(kMaxRecordBytes, MALLOC_CAP_8BIT);
                }
                if (raw == nullptr) {
                    result->error = I18n::T("内存不足，无法录音");
                    PostRecord(result);
                    vTaskDelete(nullptr);
                    return;
                }
                auto* buffer = static_cast<uint8_t*>(raw);

                // 录音期间关掉唤醒词，避免自己把自己叫醒。
                const bool wake_was_running = as.IsWakeWordRunning();
                if (wake_was_running) {
                    as.EnableWakeWordDetection(false);
                    vTaskDelay(pdMS_TO_TICKS(100));
                }

                size_t written = 0;
                std::vector<int16_t> frame;
                frame.reserve(kSamplesPerFrame);
                const int64_t start_us = esp_timer_get_time();
                while (!s_stop_recording.load(std::memory_order_acquire) &&
                       s_active.load(std::memory_order_relaxed) &&
                       s_session.load(std::memory_order_relaxed) ==
                           result->session) {
                    if (!as.ReadAudioData(frame, kSampleRate,
                                          kSamplesPerFrame)) {
                        vTaskDelay(pdMS_TO_TICKS(5));
                        continue;
                    }
                    AudioCodec* codec =
                        Board::GetInstance().GetAudioCodec();
                    if (codec != nullptr &&
                        codec->input_channels() == 2) {
                        KeepLeftChannelOnly(frame);
                    }
                    const size_t bytes = frame.size() * sizeof(int16_t);
                    if (written + bytes > kMaxRecordBytes) {
                        break;
                    }
                    std::memcpy(buffer + written, frame.data(), bytes);
                    written += bytes;
                    // 实时电平：每帧算一次 RMS，UI 显示动态条
                    {
                        int64_t sum = 0;
                        for (int16_t sample : frame) {
                            sum += static_cast<int64_t>(sample) * sample;
                        }
                        const int rms = frame.empty()
                                            ? 0
                                            : static_cast<int>(std::sqrt(
                                                  static_cast<double>(sum) /
                                                  static_cast<double>(
                                                      frame.size())));
                        PostLevel(rms / 300);
                    }
                    if ((esp_timer_get_time() - start_us) / 1000 >=
                        kMaxRecordSeconds * 1000) {
                        break;
                    }
                }

                if (wake_was_running &&
                    Application::GetInstance().IsVoiceUiActive()) {
                    as.EnableWakeWordDetection(true);
                }

                result->duration_ms =
                    static_cast<int>((esp_timer_get_time() - start_us) / 1000);
                if (result->duration_ms < kMinRecordMs || written < 4096) {
                    heap_caps_free(buffer);
                    result->error = I18n::T("录音太短，再讲一次");
                    PostRecord(result);
                    vTaskDelete(nullptr);
                    return;
                }

                uint8_t header[44];
                FillWavHeader(header, static_cast<uint32_t>(written));
                result->wav.reserve(sizeof(header) + written);
                result->wav.assign(reinterpret_cast<const char*>(header),
                                   sizeof(header));
                result->wav.append(reinterpret_cast<const char*>(buffer),
                                   written);
                heap_caps_free(buffer);
                result->ok = true;
                PostRecord(result);
                vTaskDelete(nullptr);
            },
            "math_record", 8192, context, 4, nullptr) != pdPASS) {
        delete context;
        ApplyPhase(Phase::Detail);
        SetStatus(I18n::T("录音启动失败"));
    }
}

void StopRecording() {
    s_stop_recording.store(true, std::memory_order_release);
    SetStatus(I18n::T("正在保存录音…"));
}

void CancelPreview() {
    StopPhaseTick();
    SetRecTimeText("");
    s_wav.clear();
    ApplyPhase(Phase::Detail);
    SetStatus(I18n::T("已取消这次录音"));
}

// ---------------------------------------------------------------------------
// 上传 + 等批改
// ---------------------------------------------------------------------------
struct UploadResult {
    uint32_t session = 0;
    size_t index = 0;
    std::string id;
    std::string wav;
    bool ok = false;
    std::string error;
    MathTask task;
};

void PostUpload(UploadResult* result) {
    if (lv_async_call(
            [](void* data) {
                std::unique_ptr<UploadResult> resolved(
                    static_cast<UploadResult*>(data));
                if (resolved->session !=
                    s_session.load(std::memory_order_relaxed)) {
                    return;
                }
                s_upload_busy.store(false, std::memory_order_release);
                s_upload_task_id.clear();
                s_bg_grading_id.clear();
                StopPhaseTick();
                SetRecTimeText("");

                // 先按 id 在最新列表里定位题目：列表可能已被历史刷新替换/重排，
                // 不能直接拿发起上传时的下标去套当前题。
                size_t idx = s_tasks.size();
                for (size_t i = 0; i < s_tasks.size(); ++i) {
                    if (!resolved->id.empty() &&
                        s_tasks[i].id == resolved->id) {
                        idx = i;
                        break;
                    }
                }
                const bool on_detail = s_phase != Phase::List;
                // 只有当前详情页仍停在发起上传的那道题（id + 下标都匹配）时，
                // 才允许更新详情与阶段；否则只更新 s_tasks。
                const bool same_task =
                    idx < s_tasks.size() && idx == resolved->index &&
                    idx == s_current && s_tasks[idx].id == resolved->id;

                if (!resolved->ok) {
                    if (same_task && on_detail) {
                        if (s_phase == Phase::Recording) {
                            return;  // 正在重录，别打断当前阶段
                        }
                        // 上传失败：录音留着，学生可以直接再点一次上传。
                        if (!resolved->wav.empty()) {
                            s_wav = resolved->wav;
                        }
                        ApplyPhase(Phase::Preview);
                        SetStatus(resolved->error.c_str());
                        SetRecTimeText(resolved->error.c_str());
                    } else if (!on_detail) {
                        BuildList();
                        SetListStatus(I18n::T("上一题上传失败，点刷新重试"));
                    } else if (s_phase != Phase::Recording &&
                               s_phase != Phase::Preview) {
                        SetStatus(I18n::T("上一题上传失败"));
                    }
                    return;
                }

                if (idx >= s_tasks.size()) {
                    // 题目已不在列表（老师撤回等），不套用到任何当前题。
                    if (on_detail) {
                        SetStatus(I18n::T("上一题已批改完成"));
                    } else {
                        SetListStatus(I18n::T("上一题已批改完成"));
                    }
                    return;
                }
                {
                    MathTask& task = s_tasks[idx];
                    const std::string keep_id = task.id;
                    const std::string keep_title = task.title;
                    const std::string keep_problem = task.problem;
                    const std::string keep_date = task.date;
                    task = resolved->task;
                    if (task.id.empty()) {
                        task.id = keep_id;
                    }
                    if (task.title.empty()) {
                        task.title = keep_title;
                    }
                    if (task.problem.empty()) {
                        task.problem = keep_problem;
                    }
                    if (task.date.empty()) {
                        task.date = keep_date;
                    }
                }

                if (same_task && on_detail &&
                    s_phase != Phase::Recording && s_phase != Phase::Preview) {
                    RefreshDetail();
                    ApplyPhase(Phase::Done);
                    const MathTask& updated = s_tasks[idx];
                    if (!updated.feedback.empty()) {
                        SetStatus(I18n::T("批改完成，看看老师的建议"));
                    } else if (updated.status == "grading") {
                        SetStatus(I18n::T("已上传，批改中，稍后再看"));
                    } else {
                        SetStatus(I18n::T("已上传，等老师批改"));
                    }
                    return;
                }

                // 结果不属于当前正在看的题：只更新列表数据，不套用详情/阶段。
                if (!on_detail) {
                    BuildList();
                    SetListStatus(I18n::T("上一题已批改完成"));
                } else if (same_task) {
                    // 同一题正在重录/重传：刷新已落库的数据，不打断当前阶段。
                    RefreshDetailText();
                } else if (s_phase != Phase::Recording &&
                           s_phase != Phase::Preview) {
                    SetStatus(I18n::T("上一题已批改完成"));
                }
            },
            result) != LV_RESULT_OK) {
        s_upload_busy.store(false, std::memory_order_release);
        s_upload_task_id.clear();
        s_bg_grading_id.clear();
        delete result;
    }
}

void StartUpload() {
    if (s_wav.empty() || s_current >= s_tasks.size()) {
        SetStatus(I18n::T("没有可上传的录音"));
        return;
    }
    if (s_upload_busy.exchange(true)) {
        return;
    }
    s_upload_task_id = s_tasks[s_current].id;
    s_upload_stage.store(UploadStage::Uploading, std::memory_order_release);
    ApplyPhase(Phase::Grading);
    SetStatus(I18n::T("正在上传录音…"));

    auto* context = new UploadResult{};
    context->session = s_session.load(std::memory_order_relaxed);
    context->index = s_current;
    context->id = s_upload_task_id;
    context->wav = std::move(s_wav);
    context->task = s_tasks[s_current];

    if (xTaskCreate(
            [](void* arg) {
                auto* result = static_cast<UploadResult*>(arg);
                // 阶段只写原子枚举，文案由 LVGL 线程生成（worker 不碰 UI 字符串）。
                // 传副本：失败时把原始录音还给页面重传。
                if (!MathClient::UploadAttempt(result->id, result->wav,
                                               result->task, result->error)) {
                    PostUpload(result);
                    vTaskDelete(nullptr);
                    return;
                }
                // 页面已卸载/重进（session 变了）时不要写全局阶段，避免旧 worker
                // 把新页面的"正在上传"误标成"正在批改"。
                if (s_session.load(std::memory_order_relaxed) ==
                    result->session) {
                    s_upload_stage.store(UploadStage::Grading,
                                         std::memory_order_release);
                }
                // 上传成功后轮询批改结果，最多等 90 秒。
                const int64_t start_us = esp_timer_get_time();
                while (s_active.load(std::memory_order_relaxed) &&
                       s_session.load(std::memory_order_relaxed) ==
                           result->session &&
                       (esp_timer_get_time() - start_us) / 1000 <
                           kGradingTimeoutMs) {
                    vTaskDelay(pdMS_TO_TICKS(kGradingPollMs));
                    if (!s_active.load(std::memory_order_relaxed) ||
                        s_session.load(std::memory_order_relaxed) !=
                            result->session) {
                        break;
                    }
                    MathTask latest = result->task;
                    std::string poll_error;
                    if (MathClient::FetchFeedback(result->id, latest,
                                                  poll_error)) {
                        result->task = latest;
                        if (latest.status == "done" &&
                            !latest.feedback.empty()) {
                            break;
                        }
                    }
                }
                result->ok = true;
                PostUpload(result);
                vTaskDelete(nullptr);
            },
            "math_upload", 8192, context, 4, nullptr) != pdPASS) {
        s_upload_busy.store(false, std::memory_order_release);
        s_upload_task_id.clear();
        s_upload_stage.store(UploadStage::Idle, std::memory_order_release);
        // 任务没起来：把录音还给页面，别丢掉刚录好的内容。
        s_wav = std::move(context->wav);
        delete context;
        ApplyPhase(Phase::Preview);
        SetStatus(I18n::T("上传启动失败"));
    }
}

// ---------------------------------------------------------------------------
// 事件
// ---------------------------------------------------------------------------
void OnReplayClicked(lv_event_t* /*event*/) {
    if (s_wav.size() <= 44) {
        SetStatus(I18n::T("没有可重听的录音"));
        return;
    }
    const auto* samples = reinterpret_cast<const int16_t*>(s_wav.data() + 44);
    const size_t count = (s_wav.size() - 44) / sizeof(int16_t);
    Application::GetInstance().GetAudioService().PlayPcm(samples, count,
                                                         kSampleRate);
    SetStatus(I18n::T("正在重听…"));
}

void OnRecordClicked(lv_event_t* /*event*/) {
    if (s_phase == Phase::Recording) {
        StopRecording();
        return;
    }
    if (s_phase == Phase::Grading) {
        return;
    }
    if (s_current < s_tasks.size() &&
        s_tasks[s_current].attempts >= kMaxAttempts) {
        SetStatus(I18n::T("这道题已经讲满 3 次"));
        return;
    }
    StartRecording();
}

void OnCancelClicked(lv_event_t* /*event*/) {
    CancelPreview();
}

void OnUploadClicked(lv_event_t* /*event*/) {
    StartUpload();
}

void OnRefreshClicked(lv_event_t* /*event*/) {
    StartFetch();
}

void OnBackClicked(lv_event_t* /*event*/) {
    ESP_LOGI(TAG, "back: return_screen=%p phase=%d",
             static_cast<void*>(s_return_screen), static_cast<int>(s_phase));
    if (s_phase != Phase::List && s_ui.detail_page != nullptr &&
        !lv_obj_has_flag(s_ui.detail_page, LV_OBJ_FLAG_HIDDEN)) {
        s_stop_recording.store(true, std::memory_order_release);
        ShowList();
        return;
    }
    StopPhaseTick();
    s_session.fetch_add(1, std::memory_order_acq_rel);
    s_active.store(false, std::memory_order_release);
    lv_obj_t* old_screen = lv_screen_active();
    lv_obj_t* target = s_return_screen;
    s_return_screen = nullptr;
    if (target == nullptr || target == old_screen ||
        !lv_obj_is_valid(target)) {
        target = HomeScreen::Create();
    }
    lv_screen_load(target);
    if (old_screen != nullptr && old_screen != target) {
        lv_obj_delete_async(old_screen);
    }
}

void OnTaskClicked(lv_event_t* event) {
    ShowDetail(reinterpret_cast<uintptr_t>(lv_event_get_user_data(event)));
}

void OnScreenUnloaded(lv_event_t* event) {
    lv_obj_t* target = static_cast<lv_obj_t*>(lv_event_get_target(event));
    if (target != s_ui.screen) {
        return;
    }
    s_stop_recording.store(true, std::memory_order_release);
    s_active.store(false, std::memory_order_release);
    s_session.fetch_add(1, std::memory_order_acq_rel);
    s_fetch_busy.store(false, std::memory_order_release);
    s_upload_busy.store(false, std::memory_order_release);
    StopPhaseTick();
    s_upload_stage.store(UploadStage::Idle, std::memory_order_release);
    s_upload_task_id.clear();
    s_bg_grading_id.clear();
    s_list_refresh_pending = false;
    if (s_fetch_watch != nullptr) {
        lv_timer_delete(s_fetch_watch);
        s_fetch_watch = nullptr;
    }
}

void OnScreenDeleted(lv_event_t* event) {
    lv_obj_t* target = static_cast<lv_obj_t*>(lv_event_get_target(event));
    if (target != s_ui.screen) {
        return;
    }
    s_stop_recording.store(true, std::memory_order_release);
    s_active.store(false, std::memory_order_release);
    s_session.fetch_add(1, std::memory_order_acq_rel);
    StopPhaseTick();
    s_upload_stage.store(UploadStage::Idle, std::memory_order_release);
    s_upload_task_id.clear();
    s_bg_grading_id.clear();
    s_list_refresh_pending = false;
    if (s_fetch_watch != nullptr) {
        lv_timer_delete(s_fetch_watch);
        s_fetch_watch = nullptr;
    }
    s_wav.clear();
    s_ui = Ui{};
}

lv_obj_t* MakeCard(lv_obj_t* parent, int32_t x, int32_t y, int32_t w,
                   int32_t h) {
    lv_obj_t* card = lv_obj_create(parent);
    lv_obj_remove_style_all(card);
    lv_obj_set_pos(card, x, y);
    lv_obj_set_size(card, w, h);
    lv_obj_set_style_bg_color(card, lv_color_hex(kColorCard), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(card, 18, LV_PART_MAIN);
    lv_obj_set_style_border_width(card, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(card, lv_color_hex(0x233252), LV_PART_MAIN);
    lv_obj_set_style_pad_all(card, 14, LV_PART_MAIN);
    lv_obj_set_scroll_dir(card, LV_DIR_VER);
    return card;
}

}  // namespace

lv_obj_t* MathScreen::Create(lv_obj_t* return_screen) {
    lv_obj_t* screen = lv_obj_create(nullptr);
    lv_obj_set_size(screen, kPanelSize, kPanelSize);
    lv_obj_set_style_bg_color(screen, lv_color_hex(kColorBg), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_pad_all(screen, 0, LV_PART_MAIN);
    lv_obj_set_style_border_width(screen, 0, LV_PART_MAIN);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);

    s_ui = Ui{};
    s_ui.screen = screen;
    s_return_screen = return_screen;
    s_phase = Phase::List;
    ESP_LOGI(TAG, "create: begin");

    lv_obj_t* back = MakeButton(screen, 20, 18, 64, 64, "", 0x1E2A45,
                                OnBackClicked);
    lv_obj_set_style_radius(back, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_t* back_icon = lv_image_create(back);
    lv_image_set_src(back_icon, "A:ic_app_back.spng");
    lv_obj_remove_flag(back_icon, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_center(back_icon);

    lv_obj_t* title = lv_label_create(screen);
    lv_label_set_text(title, I18n::T("数学丢"));
    lv_obj_set_style_text_font(title, &font_puhui_30_4, LV_PART_MAIN);
    lv_obj_set_style_text_color(title, lv_color_hex(kColorText),
                                LV_PART_MAIN);
    // 统一：标题左对齐，与返回键垂直居中（AGENTS 720x720 规则）
    lv_obj_set_pos(title, 100, 32);
    screen_make_input_passive(title);

    MakeButton(screen, 596, 24, 104, 52, I18n::T("刷新"), 0x1E2A45,
               OnRefreshClicked);

    ESP_LOGI(TAG, "create: header done");

    // ---- 列表页 ----
    s_ui.list_page = lv_obj_create(screen);
    lv_obj_remove_style_all(s_ui.list_page);
    lv_obj_set_pos(s_ui.list_page, 0, 108);
    lv_obj_set_size(s_ui.list_page, kPanelSize, 544);
    lv_obj_set_style_bg_opa(s_ui.list_page, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_remove_flag(s_ui.list_page, LV_OBJ_FLAG_SCROLLABLE);

    s_ui.list = lv_obj_create(s_ui.list_page);
    lv_obj_remove_style_all(s_ui.list);
    lv_obj_set_pos(s_ui.list, 28, 0);
    lv_obj_set_size(s_ui.list, 664, 520);
    lv_obj_set_style_bg_opa(s_ui.list, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_pad_row(s_ui.list, 12, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_ui.list, 0, LV_PART_MAIN);
    lv_obj_set_flex_flow(s_ui.list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scrollbar_mode(s_ui.list, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_scroll_dir(s_ui.list, LV_DIR_VER);

    s_ui.list_status = lv_label_create(s_ui.list_page);
    lv_label_set_text(s_ui.list_status, "");
    lv_obj_set_width(s_ui.list_status, 660);
    lv_label_set_long_mode(s_ui.list_status, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_font(s_ui.list_status, &font_puhui_20_4,
                               LV_PART_MAIN);
    lv_obj_set_style_text_color(s_ui.list_status, lv_color_hex(kColorSubtle),
                                LV_PART_MAIN);
    lv_obj_set_style_text_align(s_ui.list_status, LV_TEXT_ALIGN_CENTER,
                                LV_PART_MAIN);
    lv_obj_align(s_ui.list_status, LV_ALIGN_TOP_MID, 0, 236);
    screen_make_input_passive(s_ui.list_status);

    ESP_LOGI(TAG, "create: list done");

    // ---- 详情页 ----
    s_ui.detail_page = lv_obj_create(screen);
    lv_obj_remove_style_all(s_ui.detail_page);
    lv_obj_set_pos(s_ui.detail_page, 0, 108);
    lv_obj_set_size(s_ui.detail_page, kPanelSize, 604);
    lv_obj_set_style_bg_opa(s_ui.detail_page, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_remove_flag(s_ui.detail_page, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_ui.detail_page, LV_OBJ_FLAG_HIDDEN);

    s_ui.detail_title = lv_label_create(s_ui.detail_page);
    lv_label_set_text(s_ui.detail_title, "");
    lv_obj_set_pos(s_ui.detail_title, 30, 0);
    lv_obj_set_size(s_ui.detail_title, 660, 34);
    lv_label_set_long_mode(s_ui.detail_title, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_font(s_ui.detail_title, &font_puhui_20_4,
                               LV_PART_MAIN);
    lv_obj_set_style_text_color(s_ui.detail_title, lv_color_hex(kColorText),
                                LV_PART_MAIN);
    screen_make_input_passive(s_ui.detail_title);

    lv_obj_t* problem_card = MakeCard(s_ui.detail_page, 30, 36, 660, 132);
    s_ui.problem = lv_label_create(problem_card);
    lv_label_set_text(s_ui.problem, "");
    lv_obj_set_width(s_ui.problem, 620);
    lv_label_set_long_mode(s_ui.problem, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_style_text_font(s_ui.problem, &font_puhui_20_4, LV_PART_MAIN);
    lv_obj_set_style_text_color(s_ui.problem, lv_color_hex(kColorText),
                                LV_PART_MAIN);
    screen_make_input_passive(s_ui.problem);

    lv_obj_t* feedback_card = MakeCard(s_ui.detail_page, 30, 178, 660, 168);
    s_ui.feedback = lv_label_create(feedback_card);
    lv_label_set_text(s_ui.feedback, "");
    lv_obj_set_width(s_ui.feedback, 620);
    lv_label_set_long_mode(s_ui.feedback, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_style_text_font(s_ui.feedback, &font_puhui_20_4,
                               LV_PART_MAIN);
    lv_obj_set_style_text_color(s_ui.feedback, lv_color_hex(kColorSubtle),
                                LV_PART_MAIN);
    screen_make_input_passive(s_ui.feedback);

    s_ui.attempts = lv_label_create(s_ui.detail_page);
    lv_label_set_text(s_ui.attempts, "");
    lv_obj_set_pos(s_ui.attempts, 30, 354);
    lv_obj_set_style_text_font(s_ui.attempts, &font_puhui_20_4,
                               LV_PART_MAIN);
    lv_obj_set_style_text_color(s_ui.attempts, lv_color_hex(kColorSubtle),
                                LV_PART_MAIN);
    screen_make_input_passive(s_ui.attempts);

    s_ui.rec_time = lv_label_create(s_ui.detail_page);
    lv_label_set_text(s_ui.rec_time, "");
    lv_obj_set_pos(s_ui.rec_time, 30, 382);
    lv_obj_set_width(s_ui.rec_time, 660);
    lv_obj_set_style_text_font(s_ui.rec_time, &font_puhui_20_4, LV_PART_MAIN);
    lv_obj_set_style_text_color(s_ui.rec_time, lv_color_hex(kColorSubtle),
                                LV_PART_MAIN);
    lv_obj_set_style_text_align(s_ui.rec_time, LV_TEXT_ALIGN_CENTER,
                                LV_PART_MAIN);
    screen_make_input_passive(s_ui.rec_time);

    s_ui.record_btn = MakeButton(s_ui.detail_page, 250, 408, 220, 88,
                                 I18n::T("开始讲题"), kColorRecord,
                                 OnRecordClicked);
    s_ui.cancel_btn = MakeButton(s_ui.detail_page, 40, 526, 196, 66,
                                 I18n::T("取消重录"), 0x334155,
                                 OnCancelClicked);
    s_ui.replay_btn = MakeButton(s_ui.detail_page, 262, 526, 196, 66,
                                 I18n::T("重听"), 0x2563EB, OnReplayClicked);
    s_ui.upload_btn = MakeButton(s_ui.detail_page, 484, 526, 196, 66,
                                 I18n::T("确认上传"), kColorAccent,
                                 OnUploadClicked);
    SetButtonHidden(s_ui.cancel_btn, true);
    SetButtonHidden(s_ui.upload_btn, true);
    SetButtonHidden(s_ui.replay_btn, true);

    s_ui.level_bar = lv_bar_create(s_ui.detail_page);
    lv_obj_set_pos(s_ui.level_bar, 150, 502);
    lv_obj_set_size(s_ui.level_bar, 420, 18);
    lv_bar_set_range(s_ui.level_bar, 0, 100);
    lv_obj_set_style_bg_color(s_ui.level_bar, lv_color_hex(0x233252),
                              LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_ui.level_bar, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(s_ui.level_bar, 9, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_ui.level_bar, lv_color_hex(kColorRecord),
                              LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(s_ui.level_bar, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(s_ui.level_bar, 9, LV_PART_INDICATOR);
    SetButtonHidden(s_ui.level_bar, true);

    s_ui.status = lv_label_create(s_ui.detail_page);
    lv_label_set_text(s_ui.status, "");
    lv_obj_set_pos(s_ui.status, 30, 576);
    lv_obj_set_width(s_ui.status, 660);
    lv_label_set_long_mode(s_ui.status, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_font(s_ui.status, &font_puhui_20_4, LV_PART_MAIN);
    lv_obj_set_style_text_color(s_ui.status, lv_color_hex(kColorSubtle),
                                LV_PART_MAIN);
    lv_obj_set_style_text_align(s_ui.status, LV_TEXT_ALIGN_CENTER,
                                LV_PART_MAIN);
    screen_make_input_passive(s_ui.status);

    ESP_LOGI(TAG, "create: detail done");
    lv_obj_add_event_cb(screen, OnScreenUnloaded, LV_EVENT_SCREEN_UNLOADED,
                        nullptr);
    lv_obj_add_event_cb(screen, OnScreenDeleted, LV_EVENT_DELETE, nullptr);
    return screen;
}

void MathScreen::LifecycleCallback(screen_lifecycle_event_t event) {
    if (event == SCREEN_LIFECYCLE_LOAD) {
        ESP_LOGI(TAG, "load: math_screen");
        s_active.store(true, std::memory_order_release);
        s_session.fetch_add(1, std::memory_order_acq_rel);
        s_fetch_busy.store(false, std::memory_order_release);
        s_upload_busy.store(false, std::memory_order_release);
        s_upload_stage.store(UploadStage::Idle, std::memory_order_release);
        s_upload_task_id.clear();
        s_bg_grading_id.clear();
        s_list_offline = false;
        s_list_refresh_pending = false;
        ESP_LOGI(TAG, "load: building list");
        // 首屏优先用上次缓存的题单（NVS），网络刷新在后台进行，
        // 避免开机后第一次进入数学丢要空等一次网络请求。
        if (s_tasks.empty() && MathClient::LoadCachedTasks(s_tasks)) {
            s_list_offline = true;
        }
        // 先用上一次的缓存列表秒出页面，再异步刷新。
        SortTasks();
        ShowList();
        ESP_LOGI(TAG, "load: starting fetch");
        StartFetch();
        if (s_fetch_watch == nullptr) {
            s_fetch_watch = lv_timer_create(OnFetchWatch, 1000, nullptr);
        }
    } else {
        ESP_LOGI(TAG, "unload: math_screen");
        s_stop_recording.store(true, std::memory_order_release);
        s_active.store(false, std::memory_order_release);
        s_session.fetch_add(1, std::memory_order_acq_rel);
        s_fetch_busy.store(false, std::memory_order_release);
        s_upload_busy.store(false, std::memory_order_release);
        // 阶段计时器必须随页面卸载一起停掉，否则 timer 会继续访问已隐藏/已删除的 UI。
        StopPhaseTick();
        s_upload_stage.store(UploadStage::Idle, std::memory_order_release);
        s_upload_task_id.clear();
        s_bg_grading_id.clear();
        s_list_refresh_pending = false;
        if (s_fetch_watch != nullptr) {
            lv_timer_delete(s_fetch_watch);
            s_fetch_watch = nullptr;
        }
    }
}
