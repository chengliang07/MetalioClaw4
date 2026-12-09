#include "plan_screen.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "application.h"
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
};

Ui s_ui;
lv_obj_t* s_return_screen = nullptr;
std::vector<PlanTask> s_tasks;
std::string s_period = "day";
size_t s_edit_index = 0;
std::atomic<bool> s_active{false};
std::atomic<uint32_t> s_session{0};
std::atomic<bool> s_busy{false};

void BuildList();
void RefreshEditText();
void StartFetch();
void StartAddTask(const std::string& text);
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
void RefreshEditText() {
    if (s_edit_index >= s_tasks.size()) {
        return;
    }
    if (s_ui.edit_text != nullptr) {
        lv_label_set_text(s_ui.edit_text, s_tasks[s_edit_index].text.c_str());
    }
    if (s_ui.edit_done_btn != nullptr) {
        SetButtonLabel(s_ui.edit_done_btn,
                       s_tasks[s_edit_index].done ? I18n::T("取消完成")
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
    if (s_keyboard_for_edit && s_edit_index < s_tasks.size()) {
        StartUpdateText(s_tasks[s_edit_index].id, text);
        CloseEditOverlay();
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
    static char s_key_buf[4][11];
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 10; ++c) {
            const char ch = kRows[r][c];
            s_key_buf[r][c] = ch;
            s_key_buf[r][c + 1] = '\0';
            char label[2] = {ch, '\0'};
            MakeKey(overlay, kStartX + c * (kKeyW + kGapX),
                    kStartY + r * (kKeyH + kGapY), kKeyW, kKeyH, label,
                    s_key_buf[r] + c, 0x1E2A45);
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
            kColorAccent);
}

void OnTypeClicked(lv_event_t* /*event*/) {
    s_keyboard_for_edit = (s_ui.edit_overlay != nullptr);
    ShowKeyboard("");
}

void OnWakeWordForPlan(void* /*arg*/) {
    // 页面切过去之后再唤起，避免在旧页面上开会话。
    Application::GetInstance().WakeWordInvoke("你好一丢");
}

void OnSayClicked(lv_event_t* /*event*/) {
    // 去猫头鹰那儿说，说完由 MCP 落库并自动回到计划丢。
    PetScreen::ShowHint(I18n::T("跟我说说今天的计划，我帮你记下来"));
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
    // 切到猫头鹰后自动开麦，用户不用再喊唤醒词。
    lv_timer_t* timer = lv_timer_create(
        [](lv_timer_t* t) {
            lv_timer_delete(t);
            OnWakeWordForPlan(nullptr);
        },
        500, nullptr);
    (void)timer;
}

// ---------------------------------------------------------------------------
// 网络
// ---------------------------------------------------------------------------
struct FetchResult {
    uint32_t session = 0;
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
                    s_session.load(std::memory_order_relaxed)) {
                    return;
                }
                s_busy.store(false, std::memory_order_release);
                if (!resolved->ok) {
                    SetStatus(resolved->error.c_str());
                    return;
                }
                s_tasks = std::move(resolved->tasks);
                BuildList();
            },
            result) != LV_RESULT_OK) {
        s_busy.store(false, std::memory_order_release);
        delete result;
    }
}

void StartFetch() {
    if (s_busy.exchange(true)) {
        return;
    }
    auto* context = new FetchResult{};
    context->session = s_session.load(std::memory_order_relaxed);
    const std::string period = s_period;
    if (xTaskCreate(
            [](void* arg) {
                auto* result = static_cast<FetchResult*>(arg);
                result->ok = PlanClient::Fetch(s_period, PlanClient::Today(),
                                               result->tasks, result->error);
                PostFetch(result);
                vTaskDelete(nullptr);
            },
            "plan_fetch", 8192, context, 4, nullptr) != pdPASS) {
        s_busy.store(false, std::memory_order_release);
        delete context;
        SetStatus(I18n::T("计划请求启动失败"));
    }
    (void)period;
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
                    s_session.load(std::memory_order_relaxed)) {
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
        std::string id;
        std::string text;
    };
    auto* arg = new UpdateArg{};
    arg->session = s_session.load(std::memory_order_relaxed);
    arg->id = id;
    arg->text = text;
    if (xTaskCreate(
            [](void* raw) {
                auto* update = static_cast<UpdateArg*>(raw);
                std::string error;
                const bool ok =
                    PlanClient::UpdateText(update->id, update->text, error);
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
};

void StartAddTask(const std::string& text) {
    SetStatus(I18n::T("正在保存…"));
    auto* arg = new AddArg{};
    arg->session = s_session.load(std::memory_order_relaxed);
    arg->text = text;
    if (xTaskCreate(
            [](void* raw) {
                auto* add = static_cast<AddArg*>(raw);
                auto* result = new OpResult{};
                result->session = add->session;
                result->is_add = true;
                const std::vector<std::string> texts{add->text};
                result->ok = PlanClient::AddTasks(texts, result->error);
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
    bool for_delete = false;
    bool desired_done = false;
    std::string id;
};

void StartOp(const std::string& id, bool for_delete, bool desired_done) {
    auto* arg = new OpArg{};
    arg->session = s_session.load(std::memory_order_relaxed);
    arg->for_delete = for_delete;
    arg->desired_done = desired_done;
    arg->id = id;
    if (xTaskCreate(
            [](void* raw) {
                auto* op = static_cast<OpArg*>(raw);
                std::string error;
                bool ok = false;
                if (op->for_delete) {
                    ok = PlanClient::Remove(op->id, error);
                } else {
                    ok = PlanClient::SetDone(op->id, op->desired_done, error);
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
    size_t index = reinterpret_cast<uintptr_t>(lv_event_get_user_data(event));
    if (s_ui.edit_overlay != nullptr) {
        index = s_edit_index;
    }
    if (index >= s_tasks.size()) {
        return;
    }
    s_tasks[index].done = !s_tasks[index].done;
    const bool done = s_tasks[index].done;
    const std::string id = s_tasks[index].id;
    BuildList();
    RefreshEditText();
    StartOp(id, false, done);
}

void OnDeleteClicked(lv_event_t* event) {
    size_t index = reinterpret_cast<uintptr_t>(lv_event_get_user_data(event));
    if (s_ui.edit_overlay != nullptr) {
        index = s_edit_index;
    }
    if (index >= s_tasks.size()) {
        return;
    }
    const std::string id = s_tasks[index].id;
    s_tasks.erase(s_tasks.begin() + static_cast<long>(index));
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
    s_edit_index = index;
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
    s_active.store(false, std::memory_order_release);
    s_session.fetch_add(1, std::memory_order_acq_rel);
    s_busy.store(false, std::memory_order_release);
}

void OnScreenDeleted(lv_event_t* event) {
    lv_obj_t* target = static_cast<lv_obj_t*>(lv_event_get_target(event));
    if (target != s_ui.screen) {
        return;
    }
    s_active.store(false, std::memory_order_release);
    s_session.fetch_add(1, std::memory_order_acq_rel);
    s_ui = Ui{};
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
    lv_obj_set_pos(title, 100, 34);
    screen_make_input_passive(title);

    s_ui.day_btn = MakeButton(screen, 448, 26, 104, 52, I18n::T("今日"),
                              kColorAccent, OnDayClicked);
    s_ui.week_btn = MakeButton(screen, 564, 26, 104, 52, I18n::T("本周"),
                               0x1E2A45, OnWeekClicked);
    lv_obj_set_style_radius(s_ui.day_btn, 26, LV_PART_MAIN);
    lv_obj_set_style_radius(s_ui.week_btn, 26, LV_PART_MAIN);

    s_ui.list = lv_obj_create(screen);
    lv_obj_remove_style_all(s_ui.list);
    lv_obj_set_pos(s_ui.list, 52, 104);
    lv_obj_set_size(s_ui.list, 616, 428);
    lv_obj_set_style_bg_opa(s_ui.list, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_pad_row(s_ui.list, 12, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_ui.list, 0, LV_PART_MAIN);
    lv_obj_set_flex_flow(s_ui.list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scrollbar_mode(s_ui.list, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_scroll_dir(s_ui.list, LV_DIR_VER);

    // 底部两个入口：对一丢说 / 文字输入（不再走页面内录音上传）
    lv_obj_t* say = MakeButton(screen, 52, 560, 300, 88,
                               I18n::T("对一丢说"), kColorAccent,
                               OnSayClicked);
    lv_obj_set_style_radius(say, 26, LV_PART_MAIN);
    lv_obj_t* type = MakeButton(screen, 368, 560, 300, 88,
                                I18n::T("文字输入"), 0x334155,
                                OnTypeClicked);
    lv_obj_set_style_radius(type, 26, LV_PART_MAIN);

    s_ui.status = lv_label_create(screen);
    lv_label_set_text(s_ui.status, "");
    lv_obj_set_width(s_ui.status, 616);
    lv_obj_set_pos(s_ui.status, 52, 664);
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
        BuildList();
        StartFetch();
    } else {
        ESP_LOGI(TAG, "unload: plan_screen");
        s_active.store(false, std::memory_order_release);
        s_session.fetch_add(1, std::memory_order_acq_rel);
        s_busy.store(false, std::memory_order_release);
    }
}
