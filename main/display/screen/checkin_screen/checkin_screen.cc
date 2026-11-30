#include "checkin_screen.h"

#include <atomic>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "checkin_client.h"
#include "checkin_types.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "home_screen/home_screen.h"
#include "i18n.h"

LV_FONT_DECLARE(font_puhui_20_4);
LV_FONT_DECLARE(font_puhui_30_4);

namespace {

constexpr const char* TAG = "CheckinScreen";
constexpr int32_t kPanelSize = 720;
constexpr uint32_t kColorBg = 0x0B1020;
constexpr uint32_t kColorCard = 0x16203A;
constexpr uint32_t kColorCardDone = 0x121A2E;
constexpr uint32_t kColorText = 0xF8FAFC;
constexpr uint32_t kColorSubtle = 0x94A3B8;
constexpr uint32_t kColorDone = 0x34D399;
constexpr uint32_t kColorAccent = 0x60A5FA;

struct Ui {
    lv_obj_t* screen = nullptr;
    lv_obj_t* list = nullptr;
    lv_obj_t* status = nullptr;
};

struct FetchResult {
    uint32_t session = 0;
    bool ok = false;
    std::string error;
    std::vector<CheckinTask> tasks;
};

struct CheckResult {
    uint32_t session = 0;
    size_t index = 0;
    std::string id;
    bool done = false;
    bool ok = false;
    std::string error;
};

Ui s_ui;
lv_obj_t* s_return_screen = nullptr;
std::vector<CheckinTask> s_tasks;
std::atomic<bool> s_active{false};
std::atomic<bool> s_busy{false};
std::atomic<uint32_t> s_session{0};

const char* ModuleLabel(const std::string& module) {
    if (module == "english") {
        return I18n::T("英语");
    }
    if (module == "oral") {
        return I18n::T("口语");
    }
    if (module == "podcast") {
        return I18n::T("播客");
    }
    if (module == "pet") {
        return I18n::T("宠物");
    }
    if (module == "math") {
        return I18n::T("数学");
    }
    return module.empty() ? I18n::T("任务") : module.c_str();
}

void SetStatus(const char* text) {
    if (s_ui.status != nullptr) {
        lv_label_set_text(s_ui.status, text != nullptr ? text : "");
    }
}

void BuildRows();

void OnToggleClicked(lv_event_t* event);
void OnRowClicked(lv_event_t* event);
void OnBackClicked(lv_event_t* event);
void OnRefreshClicked(lv_event_t* event);
void StartFetch();
void StartCheck(size_t index, bool done);
void OnScreenUnloaded(lv_event_t* event);
void OnScreenDeleted(lv_event_t* event);

void StyleCheckCircle(lv_obj_t* circle, bool done) {
    if (done) {
        lv_obj_set_style_bg_color(circle, lv_color_hex(kColorDone),
                                  LV_PART_MAIN);
        lv_obj_set_style_bg_opa(circle, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_border_color(circle, lv_color_hex(kColorDone),
                                      LV_PART_MAIN);
    } else {
        lv_obj_set_style_bg_opa(circle, LV_OPA_TRANSP, LV_PART_MAIN);
        lv_obj_set_style_border_color(circle, lv_color_hex(0x475569),
                                      LV_PART_MAIN);
    }
}

void BuildRows() {
    if (s_ui.list == nullptr) {
        return;
    }
    lv_obj_clean(s_ui.list);

    if (s_tasks.empty()) {
        lv_obj_t* empty = lv_label_create(s_ui.list);
        lv_label_set_text(empty, I18n::T("今天还没有打卡任务"));
        lv_obj_set_style_text_font(empty, &font_puhui_30_4, LV_PART_MAIN);
        lv_obj_set_style_text_color(empty, lv_color_hex(kColorSubtle),
                                    LV_PART_MAIN);
        lv_obj_align(empty, LV_ALIGN_TOP_MID, 0, 60);
        return;
    }

    for (size_t i = 0; i < s_tasks.size(); ++i) {
        const CheckinTask& task = s_tasks[i];
        lv_obj_t* card = lv_button_create(s_ui.list);
        lv_obj_remove_style_all(card);
        lv_obj_set_size(card, 648, 104);
        lv_obj_set_style_bg_color(
            card, lv_color_hex(task.done ? kColorCardDone : kColorCard),
            LV_PART_MAIN);
        lv_obj_set_style_bg_opa(card, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_bg_opa(card, LV_OPA_20,
                                LV_PART_MAIN | LV_STATE_PRESSED);
        lv_obj_set_style_bg_color(card, lv_color_hex(0xFFFFFF),
                                  LV_PART_MAIN | LV_STATE_PRESSED);
        lv_obj_set_style_radius(card, 20, LV_PART_MAIN);
        lv_obj_set_style_border_width(card, 1, LV_PART_MAIN);
        lv_obj_set_style_border_color(card, lv_color_hex(0x233252),
                                      LV_PART_MAIN);
        lv_obj_set_style_pad_all(card, 0, LV_PART_MAIN);
        lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_event_cb(card, OnRowClicked, LV_EVENT_CLICKED,
                            reinterpret_cast<void*>(static_cast<uintptr_t>(i)));

        // 勾选圈：单独一个按钮，点它只切完成状态，不跳转。
        lv_obj_t* circle = lv_button_create(card);
        lv_obj_remove_style_all(circle);
        lv_obj_set_pos(circle, 22, 24);
        lv_obj_set_size(circle, 56, 56);
        lv_obj_set_style_radius(circle, LV_RADIUS_CIRCLE, LV_PART_MAIN);
        lv_obj_set_style_border_width(circle, 2, LV_PART_MAIN);
        lv_obj_set_style_pad_all(circle, 0, LV_PART_MAIN);
        StyleCheckCircle(circle, task.done);
        lv_obj_add_event_cb(circle, OnToggleClicked, LV_EVENT_CLICKED,
                            reinterpret_cast<void*>(static_cast<uintptr_t>(i)));
        if (task.done) {
            lv_obj_t* dot = lv_obj_create(circle);
            lv_obj_remove_style_all(dot);
            lv_obj_set_size(dot, 18, 18);
            lv_obj_set_style_bg_color(dot, lv_color_hex(kColorBg),
                                      LV_PART_MAIN);
            lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, LV_PART_MAIN);
            lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, LV_PART_MAIN);
            lv_obj_center(dot);
        }

        lv_obj_t* title = lv_label_create(card);
        lv_label_set_text(title, task.title.c_str());
        lv_label_set_long_mode(title, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_pos(title, 98, 22);
        lv_obj_set_size(title, 420, 30);
        lv_obj_set_style_text_font(title, &font_puhui_20_4, LV_PART_MAIN);
        lv_obj_set_style_text_color(
            title, lv_color_hex(task.done ? kColorSubtle : kColorText),
            LV_PART_MAIN);
        lv_obj_remove_flag(title, LV_OBJ_FLAG_CLICKABLE);

        char meta_buf[64];
        const char* date =
            task.date.empty() ? I18n::T("今天") : task.date.c_str();
        std::snprintf(meta_buf, sizeof(meta_buf), "%s · %s", date,
                      ModuleLabel(task.module));
        lv_obj_t* meta = lv_label_create(card);
        lv_label_set_text(meta, meta_buf);
        lv_obj_set_pos(meta, 98, 60);
        lv_obj_set_style_text_font(meta, &font_puhui_20_4, LV_PART_MAIN);
        lv_obj_set_style_text_color(meta, lv_color_hex(kColorSubtle),
                                    LV_PART_MAIN);
        lv_obj_remove_flag(meta, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t* arrow = lv_label_create(card);
        lv_label_set_text(arrow, ">");
        lv_obj_set_style_text_font(arrow, &font_puhui_30_4, LV_PART_MAIN);
        lv_obj_set_style_text_color(arrow, lv_color_hex(kColorAccent),
                                    LV_PART_MAIN);
        lv_obj_align(arrow, LV_ALIGN_RIGHT_MID, -20, 0);
        lv_obj_remove_flag(arrow, LV_OBJ_FLAG_CLICKABLE);
    }
}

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
                BuildRows();
                SetStatus(s_tasks.empty() ? I18n::T("今天还没有打卡任务") : "");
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
    SetStatus(I18n::T("加载打卡任务..."));

    auto* context = new FetchResult{};
    context->session = s_session.load(std::memory_order_relaxed);

    if (xTaskCreate(
            [](void* arg) {
                auto* result = static_cast<FetchResult*>(arg);
                std::string date = CheckinClient::Today();
                result->ok = CheckinClient::Fetch(date, result->tasks,
                                                  result->error);
                PostFetch(result);
                vTaskDelete(nullptr);
            },
            "checkin_fetch", 8192, context, 4, nullptr) != pdPASS) {
        s_busy.store(false, std::memory_order_release);
        delete context;
        SetStatus(I18n::T("打卡请求启动失败"));
    }
}

void PostCheck(CheckResult* result) {
    if (lv_async_call(
            [](void* data) {
                std::unique_ptr<CheckResult> resolved(
                    static_cast<CheckResult*>(data));
                if (resolved->session !=
                    s_session.load(std::memory_order_relaxed)) {
                    return;
                }
                if (!resolved->ok) {
                    // 写回失败：本地状态回滚，并提示一次。
                    if (resolved->index < s_tasks.size() &&
                        s_tasks[resolved->index].id == resolved->id) {
                        s_tasks[resolved->index].done = !resolved->done;
                        BuildRows();
                    }
                    SetStatus(resolved->error.c_str());
                    return;
                }
                SetStatus(I18n::T("已更新打卡"));
            },
            result) != LV_RESULT_OK) {
        delete result;
    }
}

void StartCheck(size_t index, bool done) {
    auto* context = new CheckResult{};
    context->session = s_session.load(std::memory_order_relaxed);
    context->index = index;
    context->done = done;
    if (index < s_tasks.size()) {
        context->id = s_tasks[index].id;
    }
    if (context->id.empty()) {
        delete context;
        return;
    }

    if (xTaskCreate(
            [](void* arg) {
                auto* result = static_cast<CheckResult*>(arg);
                result->ok =
                    CheckinClient::SetDone(result->id, result->done,
                                           result->error);
                PostCheck(result);
                vTaskDelete(nullptr);
            },
            "checkin_mark", 6144, context, 4, nullptr) != pdPASS) {
        delete context;
        SetStatus(I18n::T("打卡请求启动失败"));
    }
}

void OnToggleClicked(lv_event_t* event) {
    const size_t index = reinterpret_cast<uintptr_t>(
        lv_event_get_user_data(event));
    if (index >= s_tasks.size()) {
        return;
    }
    s_tasks[index].done = !s_tasks[index].done;
    const bool done = s_tasks[index].done;
    BuildRows();
    StartCheck(index, done);
}

void OnRowClicked(lv_event_t* event) {
    const size_t index = reinterpret_cast<uintptr_t>(
        lv_event_get_user_data(event));
    if (index >= s_tasks.size()) {
        return;
    }
    // 点整行：直接去对应模块做这条任务。
    const std::string module = s_tasks[index].module;
    if (module.empty()) {
        SetStatus(I18n::T("这条任务还没有绑定模块"));
        return;
    }
    HomeScreen::RequestOpenModuleById(module.c_str());
}

void OnRefreshClicked(lv_event_t* /*event*/) {
    StartFetch();
}

void ReturnHome() {
    s_session.fetch_add(1, std::memory_order_acq_rel);
    s_active.store(false, std::memory_order_release);
    lv_obj_t* old_screen = lv_screen_active();
    lv_obj_t* target = s_return_screen;
    s_return_screen = nullptr;
    if (target == nullptr || target == old_screen) {
        target = HomeScreen::Create();
    }
    lv_screen_load(target);
    if (old_screen != nullptr && old_screen != target) {
        lv_obj_delete_async(old_screen);
    }
}

void OnBackClicked(lv_event_t* /*event*/) {
    ReturnHome();
}

}  // namespace

lv_obj_t* CheckinScreen::Create(lv_obj_t* return_screen) {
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

    lv_obj_t* back = lv_button_create(screen);
    lv_obj_remove_style_all(back);
    lv_obj_set_size(back, 72, 72);
    lv_obj_set_pos(back, 16, 20);
    lv_obj_set_style_bg_opa(back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_bg_color(back, lv_color_hex(0xFFFFFF),
                              LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(back, LV_OPA_20, LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_set_style_radius(back, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    screen_swipe_back_ignore(back, true);
    lv_obj_add_event_cb(back, OnBackClicked, LV_EVENT_CLICKED, nullptr);
    lv_obj_t* back_icon = lv_image_create(back);
    lv_image_set_src(back_icon, "A:ic_app_back.spng");
    lv_obj_remove_flag(back_icon, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_center(back_icon);

    lv_obj_t* title = lv_label_create(screen);
    lv_label_set_text(title, I18n::T("打卡丢"));
    lv_obj_set_style_text_font(title, &font_puhui_30_4, LV_PART_MAIN);
    lv_obj_set_style_text_color(title, lv_color_hex(kColorText),
                                LV_PART_MAIN);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 24);
    screen_make_input_passive(title);

    lv_obj_t* refresh = lv_button_create(screen);
    lv_obj_remove_style_all(refresh);
    lv_obj_set_size(refresh, 108, 56);
    lv_obj_set_pos(refresh, 592, 26);
    lv_obj_set_style_bg_color(refresh, lv_color_hex(0x1E2A45), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(refresh, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(refresh, 16, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(refresh, LV_OPA_20,
                            LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_set_style_bg_color(refresh, lv_color_hex(0xFFFFFF),
                              LV_PART_MAIN | LV_STATE_PRESSED);
    screen_swipe_back_ignore(refresh, true);
    lv_obj_add_event_cb(refresh, OnRefreshClicked, LV_EVENT_CLICKED, nullptr);
    lv_obj_t* refresh_label = lv_label_create(refresh);
    lv_label_set_text(refresh_label, I18n::T("刷新"));
    lv_obj_set_style_text_font(refresh_label, &font_puhui_20_4, LV_PART_MAIN);
    lv_obj_set_style_text_color(refresh_label, lv_color_hex(kColorText),
                                LV_PART_MAIN);
    lv_obj_center(refresh_label);

    s_ui.list = lv_obj_create(screen);
    lv_obj_remove_style_all(s_ui.list);
    lv_obj_set_pos(s_ui.list, 20, 92);
    lv_obj_set_size(s_ui.list, 680, 556);
    lv_obj_set_style_bg_opa(s_ui.list, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_pad_row(s_ui.list, 12, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_ui.list, 0, LV_PART_MAIN);
    lv_obj_set_flex_flow(s_ui.list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scrollbar_mode(s_ui.list, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_scroll_dir(s_ui.list, LV_DIR_VER);

    s_ui.status = lv_label_create(screen);
    lv_label_set_text(s_ui.status, "");
    lv_obj_set_width(s_ui.status, 660);
    lv_label_set_long_mode(s_ui.status, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_font(s_ui.status, &font_puhui_20_4, LV_PART_MAIN);
    lv_obj_set_style_text_color(s_ui.status, lv_color_hex(kColorSubtle),
                                LV_PART_MAIN);
    lv_obj_set_style_text_align(s_ui.status, LV_TEXT_ALIGN_CENTER,
                                LV_PART_MAIN);
    lv_obj_align(s_ui.status, LV_ALIGN_TOP_MID, 0, 664);
    screen_make_input_passive(s_ui.status);

    lv_obj_add_event_cb(screen, OnScreenUnloaded, LV_EVENT_SCREEN_UNLOADED,
                        nullptr);
    lv_obj_add_event_cb(screen, OnScreenDeleted, LV_EVENT_DELETE, nullptr);
    return screen;
}

void CheckinScreen::LifecycleCallback(screen_lifecycle_event_t event) {
    if (event == SCREEN_LIFECYCLE_LOAD) {
        ESP_LOGI(TAG, "load: checkin_screen");
        s_active.store(true, std::memory_order_release);
        s_session.fetch_add(1, std::memory_order_acq_rel);
        s_busy.store(false, std::memory_order_release);
        StartFetch();
    } else {
        ESP_LOGI(TAG, "unload: checkin_screen");
        s_active.store(false, std::memory_order_release);
        s_session.fetch_add(1, std::memory_order_acq_rel);
        s_busy.store(false, std::memory_order_release);
    }
}

namespace {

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
    s_busy.store(false, std::memory_order_release);
    s_tasks.clear();
    s_ui = Ui{};
}

}  // namespace
