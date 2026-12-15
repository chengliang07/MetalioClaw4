#include "plan_screen.h"

#include <atomic>
#include <cstdio>
#include <cmath>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "application.h"
#include "audio_service.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "home_screen/home_screen.h"
#include "i18n.h"
#include "pet_screen/pet_screen.h"
#include "plan_client.h"
#include "plan_types.h"

LV_FONT_DECLARE(font_puhui_20_4);
LV_FONT_DECLARE(font_puhui_30_4);

namespace {

constexpr const char* TAG = "PlanScreen";

constexpr int32_t kPanelSize = 720;
constexpr uint32_t kColorBg = 0x0B1020;
constexpr uint32_t kColorCard = 0x16203A;
constexpr uint32_t kColorText = 0xF8FAFC;
constexpr uint32_t kColorSubtle = 0x94A3B8;
constexpr uint32_t kColorAccent = 0x60A5FA;
constexpr uint32_t kColorDone = 0x34D399;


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
    lv_obj_t* list = nullptr;
    lv_obj_t* status = nullptr;
    lv_obj_t* day_btn = nullptr;
    lv_obj_t* week_btn = nullptr;
    lv_obj_t* edit_overlay = nullptr;
    lv_obj_t* edit_text = nullptr;
    lv_obj_t* edit_status = nullptr;
    lv_obj_t* edit_done_btn = nullptr;
    lv_obj_t* kb_overlay = nullptr;
    lv_obj_t* say_btn = nullptr;     // 说计划 / 停止 / 识别并保存
    lv_obj_t* type_btn = nullptr;    // 文字输入
    lv_obj_t* cancel_btn = nullptr;  // 取消这次录音
    lv_obj_t* replay_btn = nullptr;  // 重听
    lv_obj_t* rec_time = nullptr;    // 录音时长
    lv_obj_t* level_bar = nullptr;   // 电平
    lv_timer_t* rec_tick = nullptr;
};

enum class VoicePhase : uint8_t { Idle, Recording, Preview, Recognizing };

constexpr int kVoiceSampleRate = 16000;
constexpr int kVoiceFrameSamples = kVoiceSampleRate * 60 / 1000;
constexpr int kVoiceMaxSeconds = 20;
constexpr size_t kVoiceMaxBytes =
    static_cast<size_t>(kVoiceSampleRate) * 2 * kVoiceMaxSeconds;

VoicePhase s_voice_phase = VoicePhase::Idle;
std::string s_voice_wav;
uint32_t s_voice_start_ms = 0;
std::atomic<bool> s_voice_stop{false};
std::atomic<bool> s_voice_busy{false};
std::atomic<uint32_t> s_voice_session{0};

void StartVoiceRecord();
void StopVoiceRecord();
void StartVoiceRecognize();
void SetVoiceUi();
void StopVoiceTick();
void ShutdownPlanState();
std::vector<std::string> SplitPlanText(const std::string& text);

Ui s_ui;
lv_obj_t* s_return_screen = nullptr;
std::vector<PlanTask> s_tasks;
std::string s_period = "day";
// 编辑弹层绑定的是任务 id，不是下标：后台刷新替换 s_tasks 后仍能定位到同一条。
std::string s_edit_id;
// 刷新进行中又收到刷新/切周期请求时置位，当前请求结束后自动补拉最新周期。
bool s_fetch_pending = false;
std::atomic<bool> s_active{false};
std::atomic<uint32_t> s_session{0};
std::atomic<bool> s_busy{false};

void BuildList();
void RefreshEditText();
void StartFetch();
void StartAddTask(const std::string& text);
void StartAddTasks(const std::vector<std::string>& texts);
void StartUpdateText(const std::string& id, const std::string& text);
void StartOp(const std::string& id, bool for_delete, bool desired_done);
void BuildEditOverlay();
void CloseEditOverlay();
void ShowKeyboard(const char* initial);

void SetStatus(const char* text) {
    if (s_ui.status != nullptr) {
        lv_label_set_text(s_ui.status, text != nullptr ? text : "");
    }
}

void SetEditStatus(const char* text) {
    if (s_ui.edit_status != nullptr) {
        lv_label_set_text(s_ui.edit_status, text != nullptr ? text : "");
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

void SetHidden(lv_obj_t* obj, bool hidden) {
    if (obj == nullptr) {
        return;
    }
    if (hidden) {
        lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_remove_flag(obj, LV_OBJ_FLAG_HIDDEN);
    }
}

// ---------------------------------------------------------------------------
// 列表
// ---------------------------------------------------------------------------
void OnCheckClicked(lv_event_t* event);
void OnDeleteClicked(lv_event_t* event);
void OnRowClicked(lv_event_t* event);
void OnBackClicked(lv_event_t* event);
void OnRefreshClicked(lv_event_t* event);
void OnDayClicked(lv_event_t* event);
void OnWeekClicked(lv_event_t* event);
void OnSayClicked(lv_event_t* event);
void OnCancelClicked(lv_event_t* event);
void OnReplayClicked(lv_event_t* event);
void OnTypeClicked(lv_event_t* event);
void OnScreenUnloaded(lv_event_t* event);
void OnScreenDeleted(lv_event_t* event);

void BuildList() {
    if (s_ui.list == nullptr) {
        return;
    }
    lv_obj_clean(s_ui.list);

    if (s_tasks.empty()) {
        SetStatus(I18n::T("还没有计划，点「对一丢说」或「文字输入」加一条"));
        return;
    }

    for (size_t i = 0; i < s_tasks.size(); ++i) {
        const PlanTask& task = s_tasks[i];
        lv_obj_t* card = lv_button_create(s_ui.list);
        lv_obj_remove_style_all(card);
        lv_obj_set_size(card, 616, 88);
        lv_obj_set_style_bg_color(card, lv_color_hex(kColorCard), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(card, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_bg_color(card, lv_color_hex(0xFFFFFF),
                                  LV_PART_MAIN | LV_STATE_PRESSED);
        lv_obj_set_style_bg_opa(card, LV_OPA_20,
                                LV_PART_MAIN | LV_STATE_PRESSED);
        lv_obj_set_style_radius(card, 18, LV_PART_MAIN);
        lv_obj_set_style_border_width(card, 1, LV_PART_MAIN);
        lv_obj_set_style_border_color(card, lv_color_hex(0x233252),
                                      LV_PART_MAIN);
        lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_event_cb(card, OnRowClicked, LV_EVENT_CLICKED,
                            reinterpret_cast<void*>(static_cast<uintptr_t>(i)));

        lv_obj_t* circle = lv_button_create(card);
        lv_obj_remove_style_all(circle);
        lv_obj_set_pos(circle, 20, 18);
        lv_obj_set_size(circle, 52, 52);
        lv_obj_set_style_radius(circle, LV_RADIUS_CIRCLE, LV_PART_MAIN);
        lv_obj_set_style_border_width(circle, 2, LV_PART_MAIN);
        lv_obj_set_style_border_color(
            circle, lv_color_hex(task.done ? kColorDone : 0x475569),
            LV_PART_MAIN);
        lv_obj_set_style_bg_opa(
            circle, task.done ? LV_OPA_COVER : LV_OPA_TRANSP, LV_PART_MAIN);
        lv_obj_set_style_bg_color(circle, lv_color_hex(kColorDone),
                                  LV_PART_MAIN);
        lv_obj_add_event_cb(
            circle, OnCheckClicked, LV_EVENT_CLICKED,
            reinterpret_cast<void*>(static_cast<uintptr_t>(i)));

        lv_obj_t* text = lv_label_create(card);
        lv_label_set_text(text, task.text.c_str());
        lv_label_set_long_mode(text, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_pos(text, 88, 28);
        lv_obj_set_size(text, 450, 32);
        lv_obj_set_style_text_font(text, &font_puhui_20_4, LV_PART_MAIN);
        lv_obj_set_style_text_color(
            text, lv_color_hex(task.done ? kColorSubtle : kColorText),
            LV_PART_MAIN);
        lv_obj_remove_flag(text, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t* del = lv_button_create(card);
        lv_obj_remove_style_all(del);
        lv_obj_set_pos(del, 552, 20);
        lv_obj_set_size(del, 48, 48);
        lv_obj_set_style_radius(del, 14, LV_PART_MAIN);
        lv_obj_set_style_bg_color(del, lv_color_hex(0x334155), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(del, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_add_event_cb(
            del, OnDeleteClicked, LV_EVENT_CLICKED,
            reinterpret_cast<void*>(static_cast<uintptr_t>(i)));
        lv_obj_t* del_label = lv_label_create(del);
        lv_label_set_text(del_label, "x");
        lv_obj_set_style_text_font(del_label, &font_puhui_20_4, LV_PART_MAIN);
        lv_obj_set_style_text_color(del_label, lv_color_hex(0xE2E8F0),
                                    LV_PART_MAIN);
        lv_obj_center(del_label);
    }
}

// ---------------------------------------------------------------------------
// 编辑弹层（文字修改 / 完成 / 删除）
// ---------------------------------------------------------------------------
int FindTaskIndexById(const std::string& id) {
    if (id.empty()) {
        return -1;
    }
    for (size_t i = 0; i < s_tasks.size(); ++i) {
        if (s_tasks[i].id == id) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

void RefreshEditText() {
    if (s_ui.edit_overlay == nullptr) {
        return;
    }
    const int index = FindTaskIndexById(s_edit_id);
    if (index < 0) {
        // 刷新后这条任务已经不在列表里：关掉弹层并明确提示，别让学生改到别的任务。
        CloseEditOverlay();
        SetStatus(I18n::T("这条计划已经不存在，已关闭编辑"));
        return;
    }
    if (s_ui.edit_text != nullptr) {
        lv_label_set_text(s_ui.edit_text, s_tasks[index].text.c_str());
    }
    if (s_ui.edit_done_btn != nullptr) {
        SetButtonLabel(s_ui.edit_done_btn,
                       s_tasks[index].done ? I18n::T("取消完成")
                                           : I18n::T("标记完成"));
    }
}

void BuildEditOverlay() {
    if (s_ui.edit_overlay != nullptr) {
        return;
    }
    lv_obj_t* overlay = lv_obj_create(s_ui.screen);
    s_ui.edit_overlay = overlay;
    lv_obj_remove_style_all(overlay);
    lv_obj_set_pos(overlay, 0, 0);
    lv_obj_set_size(overlay, kPanelSize, kPanelSize);
    lv_obj_set_style_bg_color(overlay, lv_color_hex(0x000000), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(overlay, LV_OPA_60, LV_PART_MAIN);
    lv_obj_remove_flag(overlay, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* panel = lv_obj_create(overlay);
    lv_obj_remove_style_all(panel);
    lv_obj_set_size(panel, 600, 420);
    lv_obj_center(panel);
    lv_obj_set_style_bg_color(panel, lv_color_hex(0x141C2E), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(panel, 26, LV_PART_MAIN);
    lv_obj_set_style_border_width(panel, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(panel, lv_color_hex(0x26324A),
                                  LV_PART_MAIN);
    lv_obj_remove_flag(panel, LV_OBJ_FLAG_SCROLLABLE);

    s_ui.edit_text = lv_label_create(panel);
    lv_label_set_text(s_ui.edit_text, "");
    lv_obj_set_pos(s_ui.edit_text, 24, 24);
    lv_obj_set_size(s_ui.edit_text, 552, 120);
    lv_label_set_long_mode(s_ui.edit_text, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_style_text_font(s_ui.edit_text, &font_puhui_20_4,
                               LV_PART_MAIN);
    lv_obj_set_style_text_color(s_ui.edit_text, lv_color_hex(kColorText),
                                LV_PART_MAIN);
    screen_make_input_passive(s_ui.edit_text);

    MakeButton(panel, 24, 168, 268, 78, I18n::T("文字修改"), kColorAccent,
               OnTypeClicked);
    s_ui.edit_done_btn = MakeButton(panel, 308, 168, 268, 78,
                                    I18n::T("标记完成"), kColorDone,
                                    OnCheckClicked);
    MakeButton(panel, 24, 262, 268, 78, I18n::T("删除这条"), 0x7F1D1D,
               OnDeleteClicked);
    MakeButton(panel, 308, 262, 268, 78, I18n::T("关闭"), 0x334155,
               OnBackClicked);

    s_ui.edit_status = lv_label_create(panel);
    lv_label_set_text(s_ui.edit_status, I18n::T("点「文字修改」可以直接改这条"));
    lv_obj_set_pos(s_ui.edit_status, 24, 356);
    lv_obj_set_width(s_ui.edit_status, 552);
    lv_label_set_long_mode(s_ui.edit_status, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_font(s_ui.edit_status, &font_puhui_20_4,
                               LV_PART_MAIN);
    lv_obj_set_style_text_color(s_ui.edit_status, lv_color_hex(kColorSubtle),
                                LV_PART_MAIN);
    screen_make_input_passive(s_ui.edit_status);
}

void CloseEditOverlay() {
    s_edit_id.clear();
    if (s_ui.edit_overlay != nullptr) {
        lv_obj_delete(s_ui.edit_overlay);
        s_ui.edit_overlay = nullptr;
        s_ui.edit_text = nullptr;
        s_ui.edit_status = nullptr;
        s_ui.edit_done_btn = nullptr;
    }
}

// ---------------------------------------------------------------------------
// 键盘输入（自绘英文/数字键盘：LVGL 自带键盘在这块屏上排版会错乱）
// ---------------------------------------------------------------------------
bool s_keyboard_for_edit = false;
std::string s_kb_text;
lv_obj_t* s_kb_value = nullptr;

void CloseKeyboard() {
    if (s_ui.kb_overlay != nullptr) {
        lv_obj_delete(s_ui.kb_overlay);
        s_ui.kb_overlay = nullptr;
        s_kb_value = nullptr;
    }
    s_kb_text.clear();
}

void RefreshKbValue() {
    if (s_kb_value == nullptr) {
        return;
    }
    if (s_kb_text.empty()) {
        lv_label_set_text(s_kb_value, I18n::T("点下面的字母输入"));
        lv_obj_set_style_text_color(s_kb_value, lv_color_hex(kColorSubtle),
                                    LV_PART_MAIN);
    } else {
        lv_label_set_text(s_kb_value, s_kb_text.c_str());
        lv_obj_set_style_text_color(s_kb_value, lv_color_hex(kColorText),
                                    LV_PART_MAIN);
    }
}

void SubmitKeyboardInput() {
    const std::string text = s_kb_text;
    CloseKeyboard();
    if (text.empty()) {
        SetStatus(I18n::T("没有输入内容"));
        return;
    }
    if (s_keyboard_for_edit) {
        const int index = FindTaskIndexById(s_edit_id);
        if (index < 0) {
            CloseEditOverlay();
            SetStatus(I18n::T("这条计划已经不存在，已关闭编辑"));
            return;
        }
        const std::string id = s_edit_id;
        CloseEditOverlay();
        StartUpdateText(id, text);
        return;
    }
    StartAddTask(text);
}

void OnKeyboardCancel(lv_event_t* /*event*/) {
    CloseKeyboard();
}

void OnKeyClicked(lv_event_t* event) {
    const char* key = static_cast<const char*>(lv_event_get_user_data(event));
    if (key == nullptr) {
        return;
    }
    if (std::strcmp(key, "OK") == 0) {
        SubmitKeyboardInput();
        return;
    }
    if (std::strcmp(key, "CANCEL") == 0) {
        CloseKeyboard();
        return;
    }
    if (std::strcmp(key, "DEL") == 0) {
        if (!s_kb_text.empty()) {
            s_kb_text.pop_back();
        }
    } else if (std::strcmp(key, "SPACE") == 0) {
        if (s_kb_text.size() < 60) {
            s_kb_text.push_back(' ');
        }
    } else if (s_kb_text.size() < 60) {
        s_kb_text += key;
    }
    RefreshKbValue();
}

lv_obj_t* MakeKey(lv_obj_t* parent, int32_t x, int32_t y, int32_t w,
                  int32_t h, const char* label, const char* key,
                  uint32_t color) {
    lv_obj_t* btn = lv_button_create(parent);
    lv_obj_remove_style_all(btn);
    lv_obj_set_pos(btn, x, y);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_radius(btn, 14, LV_PART_MAIN);
    lv_obj_set_style_bg_color(btn, lv_color_hex(color), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0xFFFFFF),
                              LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(btn, LV_OPA_30, LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_add_event_cb(btn, OnKeyClicked, LV_EVENT_CLICKED,
                        const_cast<char*>(key));
    lv_obj_t* text = lv_label_create(btn);
    lv_label_set_text(text, label);
    lv_obj_set_style_text_font(text, &font_puhui_20_4, LV_PART_MAIN);
    lv_obj_set_style_text_color(text, lv_color_hex(0xFFFFFF), LV_PART_MAIN);
    lv_obj_center(text);
    return btn;
}

void ShowKeyboard(const char* initial) {
    if (s_ui.screen == nullptr || s_ui.kb_overlay != nullptr) {
        return;
    }
    s_kb_text = initial != nullptr ? initial : "";
    lv_obj_t* overlay = lv_obj_create(s_ui.screen);
    s_ui.kb_overlay = overlay;
    lv_obj_remove_style_all(overlay);
    lv_obj_set_pos(overlay, 0, 0);
    lv_obj_set_size(overlay, kPanelSize, kPanelSize);
    lv_obj_set_style_bg_color(overlay, lv_color_hex(0x05080F), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(overlay, LV_OPA_90, LV_PART_MAIN);
    lv_obj_remove_flag(overlay, LV_OBJ_FLAG_SCROLLABLE);
    screen_swipe_back_ignore(overlay, true);

    lv_obj_t* title = lv_label_create(overlay);
    lv_label_set_text(title, s_keyboard_for_edit ? I18n::T("修改这条计划")
                                                 : I18n::T("输入一条计划"));
    lv_obj_set_style_text_font(title, &font_puhui_30_4, LV_PART_MAIN);
    lv_obj_set_style_text_color(title, lv_color_hex(kColorText),
                                LV_PART_MAIN);
    lv_obj_set_pos(title, 40, 22);
    screen_make_input_passive(title);

    // 已输入内容
    lv_obj_t* box = lv_obj_create(overlay);
    lv_obj_remove_style_all(box);
    lv_obj_set_pos(box, 40, 76);
    lv_obj_set_size(box, 640, 92);
    lv_obj_set_style_bg_color(box, lv_color_hex(0x16203A), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(box, 22, LV_PART_MAIN);
    lv_obj_set_style_border_width(box, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(box, lv_color_hex(0x2C3A55),
                                  LV_PART_MAIN);
    lv_obj_set_style_pad_all(box, 18, LV_PART_MAIN);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    screen_swipe_back_ignore(box, true);

    s_kb_value = lv_label_create(box);
    lv_label_set_long_mode(s_kb_value, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_width(s_kb_value, 604);
    lv_obj_set_style_text_font(s_kb_value, &font_puhui_20_4, LV_PART_MAIN);
    screen_make_input_passive(s_kb_value);
    RefreshKbValue();

    // 字母/数字键：10 列 x 4 行
    static const char* kRows[4] = {
        "ABCDEFGHIJ", "KLMNOPQRST", "UVWXYZ0123", "456789-_",
    };
    constexpr int32_t kKeyW = 62;
    constexpr int32_t kKeyH = 64;
    constexpr int32_t kGapX = 6;
    constexpr int32_t kGapY = 8;
    constexpr int32_t kStartX = 40;
    constexpr int32_t kStartY = 184;
    // 每个键单独一份字符串（char[2]），不能共用行缓冲，否则指针后续会被覆盖
    static char s_key_chars[4][10][2];
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 10; ++c) {
            const char ch = kRows[r][c];
            s_key_chars[r][c][0] = ch;
            s_key_chars[r][c][1] = '\0';
            char label[2] = {ch, '\0'};
            MakeKey(overlay, kStartX + c * (kKeyW + kGapX),
                    kStartY + r * (kKeyH + kGapY), kKeyW, kKeyH, label,
                    s_key_chars[r][c], 0x1E2A45);
        }
    }

    // 底部：空格 / 删除 / 取消 / 确定
    const int32_t bottom_y = kStartY + 4 * (kKeyH + kGapY);
    MakeKey(overlay, 40, bottom_y, 236, 64, I18n::T("空格"), "SPACE",
            0x1E2A45);
    MakeKey(overlay, 286, bottom_y, 128, 64, I18n::T("删除"), "DEL",
            0x334155);
    MakeKey(overlay, 424, bottom_y, 128, 64, I18n::T("取消"), "CANCEL",
            0x334155);
    MakeKey(overlay, 562, bottom_y, 118, 64, I18n::T("确定"), "OK",
            0x2563EB);
}

void OnTypeClicked(lv_event_t* /*event*/) {
    s_keyboard_for_edit = (s_ui.edit_overlay != nullptr);
    ShowKeyboard("");
}

void OnSayClicked(lv_event_t* /*event*/) {
    // 页面内直接录音，交给云端 ASR 转文字，再拆成待办。
    if (s_voice_phase == VoicePhase::Recording) {
        StopVoiceRecord();
        return;
    }
    if (s_voice_phase == VoicePhase::Recognizing) {
        return;
    }
    if (s_voice_phase == VoicePhase::Preview) {
        StartVoiceRecognize();
        return;
    }
    StartVoiceRecord();
}

void OnCancelClicked(lv_event_t* /*event*/) {
    if (s_voice_phase == VoicePhase::Recording) {
        s_voice_stop.store(true, std::memory_order_release);
        // 让还在跑的本轮录音结果失效（worker 看到 session 变化会尽快退出）。
        s_voice_session.fetch_add(1, std::memory_order_acq_rel);
        StopVoiceTick();
        s_voice_phase = VoicePhase::Idle;
        s_voice_wav.clear();
        SetVoiceUi();
        SetStatus(I18n::T("已取消这次录音"));
        return;
    }
    if (s_voice_phase == VoicePhase::Recognizing) {
        // 识别/上传中取消：中止上传并让旧回调失效。
        PlanClient::CancelRequests();
        s_voice_session.fetch_add(1, std::memory_order_acq_rel);
        s_voice_busy.store(false, std::memory_order_release);
        StopVoiceTick();
        s_voice_phase = VoicePhase::Idle;
        SetVoiceUi();
        SetStatus(I18n::T("已取消这次识别"));
        return;
    }
    s_voice_wav.clear();
    s_voice_phase = VoicePhase::Idle;
    StopVoiceTick();
    SetVoiceUi();
    SetStatus(I18n::T("已取消这次录音"));
}

void OnReplayClicked(lv_event_t* /*event*/) {
    if (s_voice_wav.size() <= 44) {
        SetStatus(I18n::T("没有可重听的录音"));
        return;
    }
    const auto* samples =
        reinterpret_cast<const int16_t*>(s_voice_wav.data() + 44);
    const size_t count = (s_voice_wav.size() - 44) / sizeof(int16_t);
    Application::GetInstance().GetAudioService().PlayPcm(samples, count,
                                                         kVoiceSampleRate);
    SetStatus(I18n::T("正在重听…"));
}

// ---------------------------------------------------------------------------
// 网络
// ---------------------------------------------------------------------------
struct FetchResult {
    uint32_t session = 0;
    uint32_t cancel_token = 0;
    std::string period;  // worker 用捕获的周期，不读全局 s_period
    bool ok = false;
    std::string error;
    std::vector<PlanTask> tasks;
};

void PostFetch(FetchResult* result) {
    if (lv_async_call(
            [](void* data) {
                std::unique_ptr<FetchResult> resolved(
                    static_cast<FetchResult*>(data));
                if (resolved->session !=
                        s_session.load(std::memory_order_relaxed) ||
                    !s_active.load(std::memory_order_relaxed)) {
                    return;
                }
                s_busy.store(false, std::memory_order_release);
                const bool pending = s_fetch_pending;
                s_fetch_pending = false;
                const bool period_changed = resolved->period != s_period;
                if (!resolved->ok) {
                    if (resolved->error == "已取消") {
                        // 刷新被页内“取消识别”连带打断：补拉一次，避免列表停在旧数据。
                        StartFetch();
                        return;
                    }
                    SetStatus(resolved->error.c_str());
                    if (pending || period_changed) {
                        StartFetch();
                    }
                    return;
                }
                if (period_changed) {
                    // 周期已切换：这批旧周期的数据直接丢掉，拉新周期。
                    StartFetch();
                    return;
                }
                s_tasks = std::move(resolved->tasks);
                BuildList();
                // 正在编辑时按 id 重映射；id 不存在会关闭弹层并提示。
                RefreshEditText();
                if (pending) {
                    StartFetch();
                }
            },
            result) != LV_RESULT_OK) {
        if (result->session == s_session.load(std::memory_order_relaxed)) {
            s_busy.store(false, std::memory_order_release);
        }
        delete result;
    }
}

void StartFetch() {
    if (s_busy.exchange(true)) {
        // 已有请求在跑：记下 pending，等它结束后按最新周期补拉，不再直接丢弃。
        s_fetch_pending = true;
        return;
    }
    s_fetch_pending = false;
    auto* context = new FetchResult{};
    context->session = s_session.load(std::memory_order_relaxed);
    context->cancel_token = PlanClient::BeginRequest();
    context->period = s_period;
    if (xTaskCreate(
            [](void* arg) {
                auto* result = static_cast<FetchResult*>(arg);
                result->ok = PlanClient::Fetch(result->period,
                                               PlanClient::Today(),
                                               result->tasks, result->error,
                                               result->cancel_token);
                PostFetch(result);
                vTaskDelete(nullptr);
            },
            "plan_fetch", 8192, context, 4, nullptr) != pdPASS) {
        s_busy.store(false, std::memory_order_release);
        delete context;
        SetStatus(I18n::T("计划请求启动失败"));
    }
}

// ---------------------------------------------------------------------------
// 新增 / 勾选 / 删除
// ---------------------------------------------------------------------------
struct OpResult {
    uint32_t session = 0;
    bool ok = false;
    bool is_add = false;
    bool for_delete = false;
    std::string error;
    std::string status;
};

void PostOp(OpResult* result) {
    if (lv_async_call(
            [](void* data) {
                std::unique_ptr<OpResult> resolved(
                    static_cast<OpResult*>(data));
                if (resolved->session !=
                        s_session.load(std::memory_order_relaxed) ||
                    !s_active.load(std::memory_order_relaxed)) {
                    return;
                }
                if (!resolved->ok) {
                    SetStatus(resolved->error.c_str());
                } else if (!resolved->status.empty()) {
                    SetStatus(resolved->status.c_str());
                }
                StartFetch();
            },
            result) != LV_RESULT_OK) {
        delete result;
    }
}

void StartUpdateText(const std::string& id, const std::string& text) {
    SetStatus(I18n::T("正在保存…"));
    struct UpdateArg {
        uint32_t session = 0;
        uint32_t cancel_token = 0;
        std::string id;
        std::string text;
    };
    auto* arg = new UpdateArg{};
    arg->session = s_session.load(std::memory_order_relaxed);
    arg->cancel_token = PlanClient::BeginRequest();
    arg->id = id;
    arg->text = text;
    if (xTaskCreate(
            [](void* raw) {
                auto* update = static_cast<UpdateArg*>(raw);
                std::string error;
                const bool ok = PlanClient::UpdateText(
                    update->id, update->text, error, update->cancel_token);
                auto* result = new OpResult{};
                result->session = update->session;
                result->ok = ok;
                result->error = error;
                delete update;
                PostOp(result);
                vTaskDelete(nullptr);
            },
            "plan_update", 6144, arg, 4, nullptr) != pdPASS) {
        delete arg;
        SetStatus(I18n::T("保存失败，请重试"));
    }
}

struct AddArg {
    uint32_t session = 0;
    std::string text;
    uint32_t upload_token = 0;
};

struct AddManyArg {
    uint32_t session = 0;
    std::vector<std::string> texts;
    uint32_t upload_token = 0;
};

void StartAddTasks(const std::vector<std::string>& texts) {
    if (texts.empty()) {
        SetStatus(I18n::T("没有识别到计划"));
        return;
    }
    SetStatus(I18n::T("正在保存…"));
    auto* arg = new AddManyArg{};
    arg->session = s_session.load(std::memory_order_relaxed);
    arg->texts = texts;
    arg->upload_token = PlanClient::BeginRequest();
    if (xTaskCreate(
            [](void* raw) {
                auto* add = static_cast<AddManyArg*>(raw);
                auto* result = new OpResult{};
                result->session = add->session;
                result->is_add = true;
                result->ok = PlanClient::AddTasks(add->texts, result->error,
                                                  add->upload_token);
                delete add;
                PostOp(result);
                vTaskDelete(nullptr);
            },
            "plan_add_many", 8192, arg, 4, nullptr) != pdPASS) {
        delete arg;
        SetStatus(I18n::T("保存失败，请重试"));
    }
}

void StartAddTask(const std::string& text) {
    SetStatus(I18n::T("正在保存…"));
    auto* arg = new AddArg{};
    arg->session = s_session.load(std::memory_order_relaxed);
    arg->text = text;
    arg->upload_token = PlanClient::BeginRequest();
    if (xTaskCreate(
            [](void* raw) {
                auto* add = static_cast<AddArg*>(raw);
                auto* result = new OpResult{};
                result->session = add->session;
                result->is_add = true;
                const std::vector<std::string> texts{add->text};
                result->ok = PlanClient::AddTasks(texts, result->error,
                                                  add->upload_token);
                delete add;
                PostOp(result);
                vTaskDelete(nullptr);
            },
            "plan_add", 6144, arg, 4, nullptr) != pdPASS) {
        delete arg;
        SetStatus(I18n::T("保存失败，请重试"));
    }
}

struct OpArg {
    uint32_t session = 0;
    uint32_t cancel_token = 0;
    bool for_delete = false;
    bool desired_done = false;
    std::string id;
};

void StartOp(const std::string& id, bool for_delete, bool desired_done) {
    auto* arg = new OpArg{};
    arg->session = s_session.load(std::memory_order_relaxed);
    arg->cancel_token = PlanClient::BeginRequest();
    arg->for_delete = for_delete;
    arg->desired_done = desired_done;
    arg->id = id;
    if (xTaskCreate(
            [](void* raw) {
                auto* op = static_cast<OpArg*>(raw);
                std::string error;
                bool ok = false;
                if (op->for_delete) {
                    ok = PlanClient::Remove(op->id, error, op->cancel_token);
                } else {
                    ok = PlanClient::SetDone(op->id, op->desired_done, error,
                                             op->cancel_token);
                }
                auto* result = new OpResult{};
                result->session = op->session;
                result->ok = ok;
                result->for_delete = op->for_delete;
                result->error = error;
                delete op;
                PostOp(result);
                vTaskDelete(nullptr);
            },
            "plan_op", 6144, arg, 4, nullptr) != pdPASS) {
        delete arg;
        SetStatus(I18n::T("操作失败，请重试"));
    }
}

// ---------------------------------------------------------------------------
// 事件
// ---------------------------------------------------------------------------
void OnCheckClicked(lv_event_t* event) {
    int index = -1;
    if (s_ui.edit_overlay != nullptr) {
        // 弹层里的按钮不信任下标：按 s_edit_id 在最新 s_tasks 里重新定位。
        index = FindTaskIndexById(s_edit_id);
        if (index < 0) {
            CloseEditOverlay();
            SetStatus(I18n::T("这条计划已经不存在，已关闭编辑"));
            return;
        }
    } else {
        const size_t raw =
            reinterpret_cast<uintptr_t>(lv_event_get_user_data(event));
        if (raw >= s_tasks.size()) {
            return;
        }
        index = static_cast<int>(raw);
    }
    s_tasks[index].done = !s_tasks[index].done;
    const bool done = s_tasks[index].done;
    const std::string id = s_tasks[index].id;
    BuildList();
    RefreshEditText();
    StartOp(id, false, done);
}

void OnDeleteClicked(lv_event_t* event) {
    int index = -1;
    if (s_ui.edit_overlay != nullptr) {
        index = FindTaskIndexById(s_edit_id);
        if (index < 0) {
            CloseEditOverlay();
            SetStatus(I18n::T("这条计划已经不存在，已关闭编辑"));
            return;
        }
    } else {
        const size_t raw =
            reinterpret_cast<uintptr_t>(lv_event_get_user_data(event));
        if (raw >= s_tasks.size()) {
            return;
        }
        index = static_cast<int>(raw);
    }
    const std::string id = s_tasks[index].id;
    s_tasks.erase(s_tasks.begin() + index);
    CloseEditOverlay();
    BuildList();
    SetStatus(I18n::T("已删除这条"));
    StartOp(id, true, false);
}

void OnRowClicked(lv_event_t* event) {
    const size_t index = reinterpret_cast<uintptr_t>(
        lv_event_get_user_data(event));
    if (index >= s_tasks.size()) {
        return;
    }
    const std::string id = s_tasks[index].id;
    if (id.empty()) {
        SetStatus(I18n::T("这条计划缺少编号，请刷新"));
        return;
    }
    s_edit_id = id;
    BuildEditOverlay();
    RefreshEditText();
    SetEditStatus(I18n::T("点「文字修改」可以直接改这条"));
}

void OnRefreshClicked(lv_event_t* /*event*/) {
    StartFetch();
}

void OnDayClicked(lv_event_t* /*event*/) {
    s_period = "day";
    if (s_ui.day_btn != nullptr) {
        lv_obj_set_style_bg_color(s_ui.day_btn,
                                  lv_color_hex(kColorAccent), LV_PART_MAIN);
    }
    if (s_ui.week_btn != nullptr) {
        lv_obj_set_style_bg_color(s_ui.week_btn,
                                  lv_color_hex(0x1E2A45), LV_PART_MAIN);
    }
    StartFetch();
}

void OnWeekClicked(lv_event_t* /*event*/) {
    s_period = "week";
    if (s_ui.week_btn != nullptr) {
        lv_obj_set_style_bg_color(s_ui.week_btn,
                                  lv_color_hex(kColorAccent), LV_PART_MAIN);
    }
    if (s_ui.day_btn != nullptr) {
        lv_obj_set_style_bg_color(s_ui.day_btn,
                                  lv_color_hex(0x1E2A45), LV_PART_MAIN);
    }
    StartFetch();
}

void ReturnHome() {
    ShutdownPlanState();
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

void OnBackClicked(lv_event_t* /*event*/) {
    if (s_ui.kb_overlay != nullptr) {
        CloseKeyboard();
        return;
    }
    if (s_ui.edit_overlay != nullptr) {
        CloseEditOverlay();
        return;
    }
    ReturnHome();
}

void OnScreenUnloaded(lv_event_t* event) {
    lv_obj_t* target = static_cast<lv_obj_t*>(lv_event_get_target(event));
    if (target != s_ui.screen) {
        return;
    }
    ShutdownPlanState();
}

void OnScreenDeleted(lv_event_t* event) {
    lv_obj_t* target = static_cast<lv_obj_t*>(lv_event_get_target(event));
    if (target != s_ui.screen) {
        return;
    }
    ShutdownPlanState();
    s_kb_value = nullptr;
    s_kb_text.clear();
    s_ui = Ui{};
}


// ---------------------------------------------------------------------------
// 录音 → 云端 ASR → 拆成待办（不走一丢语音通道）
// ---------------------------------------------------------------------------


void FillVoiceWavHeader(uint8_t* hdr, uint32_t data_bytes) {
    const uint32_t sample_rate = kVoiceSampleRate;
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

void SetVoiceUi() {
    if (s_ui.say_btn == nullptr) {
        return;
    }
    const bool idle = s_voice_phase == VoicePhase::Idle;
    const bool recording = s_voice_phase == VoicePhase::Recording;
    const bool preview = s_voice_phase == VoicePhase::Preview;
    SetHidden(s_ui.rec_time, idle);
    SetHidden(s_ui.level_bar, !recording);
    SetHidden(s_ui.cancel_btn, !preview);
    SetHidden(s_ui.replay_btn, !preview);
    SetHidden(s_ui.type_btn, !idle);

    // 按阶段重排底部按钮，绝不允许互相压住（都是 x=52 起排）。
    if (preview) {
        // 取消 52-236 / 重听 252-436 / 识别并保存 452-668
        lv_obj_set_pos(s_ui.say_btn, 452, 528);
        lv_obj_set_size(s_ui.say_btn, 216, 96);
    } else if (recording || s_voice_phase == VoicePhase::Recognizing) {
        lv_obj_set_pos(s_ui.say_btn, 230, 528);
        lv_obj_set_size(s_ui.say_btn, 260, 96);
    } else {
        lv_obj_set_pos(s_ui.say_btn, 52, 528);
        lv_obj_set_size(s_ui.say_btn, 296, 96);
    }
    lv_obj_set_style_bg_color(
        s_ui.say_btn,
        lv_color_hex(recording ? 0xDC2626 : 0x2563EB), LV_PART_MAIN);
    if (recording) {
        SetButtonLabel(s_ui.say_btn, I18n::T("停止录音"));
    } else if (preview) {
        SetButtonLabel(s_ui.say_btn, I18n::T("识别并保存"));
    } else if (s_voice_phase == VoicePhase::Recognizing) {
        SetButtonLabel(s_ui.say_btn, I18n::T("识别中…"));
    } else {
        SetButtonLabel(s_ui.say_btn, I18n::T("说计划"));
    }
}

void StopVoiceTick() {
    if (s_ui.rec_tick != nullptr) {
        lv_timer_delete(s_ui.rec_tick);
        s_ui.rec_tick = nullptr;
    }
}

// 离页/删除/取消统一收尾：停录音/识别计时器、作废在途的语音与网络回调、
// 中止长上传并复位状态，保证重新进入页面时是干净的。
void ShutdownPlanState() {
    s_active.store(false, std::memory_order_release);
    s_session.fetch_add(1, std::memory_order_acq_rel);
    s_busy.store(false, std::memory_order_release);
    s_fetch_pending = false;
    s_edit_id.clear();
    s_voice_stop.store(true, std::memory_order_release);
    s_voice_session.fetch_add(1, std::memory_order_acq_rel);
    StopVoiceTick();
    s_voice_phase = VoicePhase::Idle;
    s_voice_wav.clear();
    s_voice_busy.store(false, std::memory_order_release);
    // 让正在上传的语音拆条/新增尽快中止并释放上传闸门。
    PlanClient::CancelRequests();
}

void OnVoiceTick(lv_timer_t* /*timer*/) {
    if (!s_active.load(std::memory_order_relaxed)) {
        return;
    }
    if (s_voice_phase != VoicePhase::Recording || s_ui.rec_time == nullptr) {
        return;
    }
    const uint32_t elapsed = lv_tick_elaps(s_voice_start_ms) / 1000;
    char buf[48];
    std::snprintf(buf, sizeof(buf), "%s %02u:%02u / 00:%02u", I18n::T("已录"),
                  static_cast<unsigned>(elapsed / 60),
                  static_cast<unsigned>(elapsed % 60),
                  static_cast<unsigned>(kVoiceMaxSeconds));
    lv_label_set_text(s_ui.rec_time, buf);
    if (elapsed >= static_cast<uint32_t>(kVoiceMaxSeconds)) {
        s_voice_stop.store(true, std::memory_order_release);
        StopVoiceTick();
    }
}

struct VoiceLevelResult {
    uint32_t session = 0;
    uint32_t voice_session = 0;
    int percent = 0;
};

void PostVoiceLevel(int percent, uint32_t session, uint32_t voice_session) {
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    auto* context = new VoiceLevelResult{};
    context->session = session;
    context->voice_session = voice_session;
    context->percent = percent;
    if (lv_async_call(
            [](void* data) {
                std::unique_ptr<VoiceLevelResult> resolved(
                    static_cast<VoiceLevelResult*>(data));
                if (resolved->session !=
                        s_session.load(std::memory_order_relaxed) ||
                    resolved->voice_session !=
                        s_voice_session.load(std::memory_order_relaxed) ||
                    !s_active.load(std::memory_order_relaxed)) {
                    return;
                }
                if (s_ui.level_bar != nullptr) {
                    lv_bar_set_value(s_ui.level_bar, resolved->percent,
                                     LV_ANIM_OFF);
                }
            },
            context) != LV_RESULT_OK) {
        delete context;
    }
}

struct VoiceRecordResult {
    uint32_t session = 0;
    uint32_t voice_session = 0;
    bool ok = false;
    std::string error;
    std::string wav;
    int duration_ms = 0;
};

void PostVoiceRecord(VoiceRecordResult* result) {
    if (lv_async_call(
            [](void* data) {
                std::unique_ptr<VoiceRecordResult> resolved(
                    static_cast<VoiceRecordResult*>(data));
                // 旧页面/已取消的录音结果直接丢弃，不污染当前 UI。
                if (resolved->session !=
                        s_session.load(std::memory_order_relaxed) ||
                    resolved->voice_session !=
                        s_voice_session.load(std::memory_order_relaxed) ||
                    !s_active.load(std::memory_order_relaxed)) {
                    return;
                }
                StopVoiceTick();
                if (!resolved->ok) {
                    s_voice_phase = VoicePhase::Idle;
                    SetVoiceUi();
                    SetStatus(resolved->error.c_str());
                    return;
                }
                s_voice_wav = std::move(resolved->wav);
                s_voice_phase = VoicePhase::Preview;
                SetVoiceUi();
                char buf[48];
                std::snprintf(buf, sizeof(buf), "%s %d.%d s", I18n::T("已录"),
                              resolved->duration_ms / 1000,
                              (resolved->duration_ms / 100) % 10);
                SetStatus(buf);
            },
            result) != LV_RESULT_OK) {
        if (result->session == s_session.load(std::memory_order_relaxed) &&
            result->voice_session ==
                s_voice_session.load(std::memory_order_relaxed) &&
            s_active.load(std::memory_order_relaxed)) {
            StopVoiceTick();
            if (s_voice_phase == VoicePhase::Recording) {
                s_voice_phase = VoicePhase::Idle;
                SetVoiceUi();
                SetStatus(I18n::T("录音失败，请重试"));
            }
        }
        delete result;
    }
}

void StartVoiceRecord() {
    StopVoiceTick();
    s_voice_phase = VoicePhase::Recording;
    s_voice_start_ms = lv_tick_get();
    s_voice_stop.store(false, std::memory_order_release);
    const uint32_t session = s_session.load(std::memory_order_relaxed);
    const uint32_t voice_session =
        s_voice_session.fetch_add(1, std::memory_order_acq_rel) + 1;
    SetVoiceUi();
    SetStatus(I18n::T("正在录音，说完点停止"));
    s_ui.rec_tick = lv_timer_create(OnVoiceTick, 250, nullptr);

    auto* context = new VoiceRecordResult{};
    context->session = session;
    context->voice_session = voice_session;
    if (xTaskCreate(
            [](void* arg) {
                auto* result = static_cast<VoiceRecordResult*>(arg);
                auto& as = Application::GetInstance().GetAudioService();
                void* raw = heap_caps_malloc(kVoiceMaxBytes,
                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                if (raw == nullptr) {
                    raw = heap_caps_malloc(kVoiceMaxBytes, MALLOC_CAP_8BIT);
                }
                if (raw == nullptr) {
                    result->error = I18n::T("内存不足，无法录音");
                    PostVoiceRecord(result);
                    vTaskDelete(nullptr);
                    return;
                }
                auto* buffer = static_cast<uint8_t*>(raw);
                const bool wake_was_running = as.IsWakeWordRunning();
                if (wake_was_running) {
                    as.EnableWakeWordDetection(false);
                    vTaskDelay(pdMS_TO_TICKS(100));
                }
                size_t written = 0;
                std::vector<int16_t> frame;
                frame.reserve(kVoiceFrameSamples);
                const int64_t start_us = esp_timer_get_time();
                while (!s_voice_stop.load(std::memory_order_acquire) &&
                       s_active.load(std::memory_order_relaxed) &&
                       s_voice_session.load(std::memory_order_acquire) ==
                           result->voice_session) {
                    if (!as.ReadAudioData(frame, kVoiceSampleRate,
                                          kVoiceFrameSamples)) {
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
                    if (written + bytes > kVoiceMaxBytes) {
                        break;
                    }
                    std::memcpy(buffer + written, frame.data(), bytes);
                    written += bytes;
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
                    PostVoiceLevel(rms / 300, result->session,
                                   result->voice_session);
                }
                if (wake_was_running &&
                    Application::GetInstance().IsVoiceUiActive()) {
                    as.EnableWakeWordDetection(true);
                }
                result->duration_ms =
                    static_cast<int>((esp_timer_get_time() - start_us) / 1000);
                if (result->duration_ms < 800 || written < 4096) {
                    heap_caps_free(buffer);
                    result->error = I18n::T("录音太短，再说一次");
                    PostVoiceRecord(result);
                    vTaskDelete(nullptr);
                    return;
                }
                uint8_t header[44];
                FillVoiceWavHeader(header, static_cast<uint32_t>(written));
                result->wav.reserve(sizeof(header) + written);
                result->wav.assign(reinterpret_cast<const char*>(header),
                                   sizeof(header));
                result->wav.append(reinterpret_cast<const char*>(buffer),
                                   written);
                heap_caps_free(buffer);
                result->ok = true;
                PostVoiceRecord(result);
                vTaskDelete(nullptr);
            },
            "plan_record", 8192, context, 4, nullptr) != pdPASS) {
        delete context;
        StopVoiceTick();
        s_voice_phase = VoicePhase::Idle;
        SetVoiceUi();
        SetStatus(I18n::T("录音启动失败"));
    }
}

void StopVoiceRecord() {
    s_voice_stop.store(true, std::memory_order_release);
    SetStatus(I18n::T("正在保存录音…"));
}

std::vector<std::string> SplitPlanText(const std::string& text) {
    std::vector<std::string> items;
    std::string current;
    auto flush = [&]() {
        // 去掉首尾空白
        size_t begin = 0;
        size_t end = current.size();
        while (begin < end && (current[begin] == ' ' || current[begin] == '\t')) {
            ++begin;
        }
        while (end > begin && (current[end - 1] == ' ' || current[end - 1] == '\t')) {
            --end;
        }
        if (end > begin) {
            items.push_back(current.substr(begin, end - begin));
        }
        current.clear();
    };
    for (size_t i = 0; i < text.size();) {
        const unsigned char ch = static_cast<unsigned char>(text[i]);
        if (ch == '\n' || ch == '\r' || ch == ',' || ch == ';') {
            flush();
            ++i;
            continue;
        }
        // 中文标点：，。；、！？
        if (ch == 0xEF && i + 2 < text.size()) {
            const unsigned char b1 = static_cast<unsigned char>(text[i + 1]);
            const unsigned char b2 = static_cast<unsigned char>(text[i + 2]);
            const bool is_cjk_punct =
                (b1 == 0xBC && (b2 == 0x8C || b2 == 0x9B)) ||  // ，；
                (b1 == 0x80 && (b2 == 0x82 || b2 == 0x81 || b2 == 0x85)) ||
                (b1 == 0x82 && b2 == 0x81) ||                    // 。
                (b1 == 0x80 && b2 == 0x9C) || (b1 == 0x80 && b2 == 0x9D);
            if (is_cjk_punct) {
                flush();
                i += 3;
                continue;
            }
        }
        current.push_back(text[i]);
        ++i;
    }
    flush();
    return items;
}

struct VoiceAsrResult {
    uint32_t session = 0;
    uint32_t voice_session = 0;
    uint32_t upload_token = 0;
    std::string period;  // worker 用发起识别时捕获的周期，不读全局 s_period
    bool ok = false;
    std::string error;
    std::string text;
    std::string wav;
    std::vector<std::string> items;
    std::vector<PlanTask> tasks;
};

void PostVoiceAsr(VoiceAsrResult* result) {
    if (lv_async_call(
            [](void* data) {
                std::unique_ptr<VoiceAsrResult> resolved(
                    static_cast<VoiceAsrResult*>(data));
                // 旧页面/已取消/已被新一次识别取代的结果直接丢弃。
                if (resolved->session !=
                        s_session.load(std::memory_order_relaxed) ||
                    resolved->voice_session !=
                        s_voice_session.load(std::memory_order_relaxed) ||
                    !s_active.load(std::memory_order_relaxed)) {
                    return;
                }
                s_voice_busy.store(false, std::memory_order_release);
                StopVoiceTick();
                if (!resolved->ok) {
                    s_voice_phase = VoicePhase::Preview;
                    SetVoiceUi();
                    SetStatus(resolved->error.c_str());
                    return;
                }
                s_voice_phase = VoicePhase::Idle;
                SetVoiceUi();
                s_voice_wav.clear();
                if (!resolved->tasks.empty()) {
                    if (resolved->period != s_period) {
                        // 识别期间学生切了今日/本周：这批结果属于旧周期，
                        // 不直接覆盖列表，按当前周期重新拉一次。
                        SetStatus(I18n::T("已记下计划"));
                        StartFetch();
                        return;
                    }
                    // 后台已经落库，直接用返回的列表刷新，避免再查一次
                    s_tasks = resolved->tasks;
                    BuildList();
                    RefreshEditText();
                    char buf[48];
                    std::snprintf(buf, sizeof(buf), "%s %u %s",
                                  I18n::T("已记下"),
                                  static_cast<unsigned>(resolved->tasks.size()),
                                  I18n::T("条计划"));
                    SetStatus(buf);
                } else {
                    // 识别/拆条没拿到内容：给明确提示，绝不把 [] 这类原始内容显示给学生
                    ESP_LOGW(TAG, "ingest returned no tasks");
                    SetStatus(I18n::T("没听清，再说一次计划"));
                    StartFetch();
                }
            },
            result) != LV_RESULT_OK) {
        if (result->session == s_session.load(std::memory_order_relaxed) &&
            result->voice_session ==
                s_voice_session.load(std::memory_order_relaxed)) {
            s_voice_busy.store(false, std::memory_order_release);
            StopVoiceTick();
        }
        delete result;
    }
}

void OnRecognizeTick(lv_timer_t* /*timer*/) {
    if (!s_active.load(std::memory_order_relaxed) ||
        s_voice_phase != VoicePhase::Recognizing) {
        return;
    }
    const uint32_t elapsed = lv_tick_elaps(s_voice_start_ms) / 1000;
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%s %us", I18n::T("正在识别"),
                  static_cast<unsigned>(elapsed));
    SetStatus(buf);
}

void StartVoiceRecognize() {
    if (s_voice_wav.empty()) {
        SetStatus(I18n::T("没有可识别的录音"));
        return;
    }
    if (s_voice_busy.exchange(true)) {
        return;
    }
    StopVoiceTick();
    s_voice_phase = VoicePhase::Recognizing;
    s_voice_start_ms = lv_tick_get();
    const uint32_t session = s_session.load(std::memory_order_relaxed);
    const uint32_t voice_session =
        s_voice_session.fetch_add(1, std::memory_order_acq_rel) + 1;
    SetVoiceUi();
    SetStatus(I18n::T("正在识别…"));
    s_ui.rec_tick = lv_timer_create(OnRecognizeTick, 500, nullptr);
    auto* context = new VoiceAsrResult{};
    context->session = session;
    context->voice_session = voice_session;
    context->period = s_period;
    context->upload_token = PlanClient::BeginRequest();
    context->wav = std::move(s_voice_wav);
    s_voice_wav.clear();
    if (xTaskCreate(
            [](void* arg) {
                auto* result = static_cast<VoiceAsrResult*>(arg);
                std::string error;
                // 直接交给后台：ASR + 拆条 + 落库一次完成，返回当前周期列表
                std::vector<PlanTask> tasks;
                result->ok = PlanClient::Ingest(
                    result->period, PlanClient::Today(),
                    std::move(result->wav), tasks, error,
                    result->upload_token);
                result->error = error;
                if (result->ok) {
                    result->tasks = tasks;
                    result->text = I18n::T("已记下计划");
                }
                PostVoiceAsr(result);
                vTaskDelete(nullptr);
            },
            "plan_asr", 8192, context, 4, nullptr) != pdPASS) {
        delete context;
        s_voice_busy.store(false, std::memory_order_release);
        StopVoiceTick();
        s_voice_phase = VoicePhase::Idle;
        SetVoiceUi();
        SetStatus(I18n::T("识别启动失败"));
    }
}

}  // namespace

lv_obj_t* PlanScreen::Create(lv_obj_t* return_screen) {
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
    s_period = "day";

    lv_obj_t* back = MakeButton(screen, 20, 18, 64, 64, "", 0x1E2A45,
                                OnBackClicked);
    lv_obj_set_style_bg_opa(back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_radius(back, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_t* back_icon = lv_image_create(back);
    lv_image_set_src(back_icon, "A:ic_app_back.spng");
    lv_obj_remove_flag(back_icon, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_center(back_icon);

    lv_obj_t* title = lv_label_create(screen);
    lv_label_set_text(title, I18n::T("计划丢"));
    lv_obj_set_style_text_font(title, &font_puhui_30_4, LV_PART_MAIN);
    lv_obj_set_style_text_color(title, lv_color_hex(kColorText),
                                LV_PART_MAIN);
    lv_obj_set_pos(title, 100, 32);  // 文字中心 y=50
    screen_make_input_passive(title);

    s_ui.day_btn = MakeButton(screen, 448, 24, 104, 52, I18n::T("今日"),
                              0x2563EB, OnDayClicked);
    s_ui.week_btn = MakeButton(screen, 564, 24, 104, 52, I18n::T("本周"),
                               0x1E2A45, OnWeekClicked);
    lv_obj_set_style_radius(s_ui.day_btn, 26, LV_PART_MAIN);
    lv_obj_set_style_radius(s_ui.week_btn, 26, LV_PART_MAIN);

    s_ui.list = lv_obj_create(screen);
    lv_obj_remove_style_all(s_ui.list);
    lv_obj_set_pos(s_ui.list, 52, 120);
    lv_obj_set_size(s_ui.list, 616, 336);
    lv_obj_set_style_bg_opa(s_ui.list, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_pad_row(s_ui.list, 12, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_ui.list, 0, LV_PART_MAIN);
    lv_obj_set_flex_flow(s_ui.list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scrollbar_mode(s_ui.list, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_scroll_dir(s_ui.list, LV_DIR_VER);

    // 底部：说计划（录音→ASR）/ 文字输入；录音时显示时长与电平
    // 底部主按钮：两枚等宽（296x96），间距 24，左右各留 52
    s_ui.say_btn = MakeButton(screen, 52, 528, 296, 96,
                              I18n::T("说计划"), 0x2563EB,
                              OnSayClicked);
    lv_obj_set_style_radius(s_ui.say_btn, 28, LV_PART_MAIN);
    s_ui.type_btn = MakeButton(screen, 372, 528, 296, 96,
                               I18n::T("文字输入"), 0x334155,
                               OnTypeClicked);
    lv_obj_set_style_radius(s_ui.type_btn, 28, LV_PART_MAIN);
    s_ui.cancel_btn = MakeButton(screen, 52, 528, 184, 96,
                                 I18n::T("取消"), 0x334155, OnCancelClicked);
    lv_obj_set_style_radius(s_ui.cancel_btn, 28, LV_PART_MAIN);
    s_ui.replay_btn = MakeButton(screen, 252, 528, 184, 96,
                                 I18n::T("重听"), 0x2563EB, OnReplayClicked);
    lv_obj_set_style_radius(s_ui.replay_btn, 28, LV_PART_MAIN);
    SetHidden(s_ui.cancel_btn, true);
    SetHidden(s_ui.replay_btn, true);

    s_ui.rec_time = lv_label_create(screen);
    lv_label_set_text(s_ui.rec_time, "");
    lv_obj_set_pos(s_ui.rec_time, 52, 464);
    lv_obj_set_width(s_ui.rec_time, 616);
    lv_obj_set_style_text_font(s_ui.rec_time, &font_puhui_20_4, LV_PART_MAIN);
    lv_obj_set_style_text_color(s_ui.rec_time, lv_color_hex(kColorSubtle),
                                LV_PART_MAIN);
    lv_obj_set_style_text_align(s_ui.rec_time, LV_TEXT_ALIGN_CENTER,
                                LV_PART_MAIN);
    screen_make_input_passive(s_ui.rec_time);
    SetHidden(s_ui.rec_time, true);

    s_ui.level_bar = lv_bar_create(screen);
    lv_obj_set_pos(s_ui.level_bar, 152, 496);
    lv_obj_set_size(s_ui.level_bar, 416, 18);
    lv_bar_set_range(s_ui.level_bar, 0, 100);
    lv_obj_set_style_bg_color(s_ui.level_bar, lv_color_hex(0x233252),
                              LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_ui.level_bar, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(s_ui.level_bar, 8, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_ui.level_bar, lv_color_hex(0xDC2626),
                              LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(s_ui.level_bar, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(s_ui.level_bar, 8, LV_PART_INDICATOR);
    SetHidden(s_ui.level_bar, true);

    s_ui.status = lv_label_create(screen);
    lv_label_set_text(s_ui.status, "");
    lv_obj_set_width(s_ui.status, 616);
    lv_obj_set_pos(s_ui.status, 52, 640);
    lv_label_set_long_mode(s_ui.status, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_font(s_ui.status, &font_puhui_20_4, LV_PART_MAIN);
    lv_obj_set_style_text_color(s_ui.status, lv_color_hex(kColorSubtle),
                                LV_PART_MAIN);
    lv_obj_set_style_text_align(s_ui.status, LV_TEXT_ALIGN_CENTER,
                                LV_PART_MAIN);
    screen_make_input_passive(s_ui.status);

    lv_obj_add_event_cb(screen, OnScreenUnloaded, LV_EVENT_SCREEN_UNLOADED,
                        nullptr);
    lv_obj_add_event_cb(screen, OnScreenDeleted, LV_EVENT_DELETE, nullptr);
    return screen;
}

void PlanScreen::LifecycleCallback(screen_lifecycle_event_t event) {
    if (event == SCREEN_LIFECYCLE_LOAD) {
        ESP_LOGI(TAG, "load: plan_screen");
        s_active.store(true, std::memory_order_release);
        s_session.fetch_add(1, std::memory_order_acq_rel);
        s_busy.store(false, std::memory_order_release);
        s_fetch_pending = false;
        s_edit_id.clear();
        s_period = "day";
        if (s_ui.day_btn != nullptr) {
            lv_obj_set_style_bg_color(s_ui.day_btn,
                                      lv_color_hex(kColorAccent), LV_PART_MAIN);
        }
        if (s_ui.week_btn != nullptr) {
            lv_obj_set_style_bg_color(s_ui.week_btn,
                                      lv_color_hex(0x1E2A45), LV_PART_MAIN);
        }
        // 先画缓存，再刷新
        s_voice_stop.store(false, std::memory_order_release);
        s_voice_busy.store(false, std::memory_order_release);
        s_voice_session.fetch_add(1, std::memory_order_acq_rel);
        StopVoiceTick();
        s_voice_phase = VoicePhase::Idle;
        s_voice_wav.clear();
        SetVoiceUi();
        BuildList();
        StartFetch();
    } else {
        ESP_LOGI(TAG, "unload: plan_screen");
        ShutdownPlanState();
    }
}
