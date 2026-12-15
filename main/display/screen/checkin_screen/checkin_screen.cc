#include "checkin_screen.h"

#include <atomic>
#include <cstdio>
#include <cstring>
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
constexpr uint32_t kColorCardDone = 0x132C2A;
constexpr uint32_t kColorText = 0xF8FAFC;
constexpr uint32_t kColorSubtle = 0x94A3B8;
constexpr uint32_t kColorAccent = 0x60A5FA;
constexpr uint32_t kColorDone = 0x34D399;

enum class Filter : uint8_t { Pending, Done };

struct Ui {
    lv_obj_t* screen = nullptr;
    lv_obj_t* period = nullptr;
    lv_obj_t* list = nullptr;
    lv_obj_t* status = nullptr;
    lv_obj_t* pending_btn = nullptr;
    lv_obj_t* done_btn = nullptr;
    lv_obj_t* confirm = nullptr;
};

// 确认弹窗状态：按任务 id 绑定（下标会因后台刷新替换 s_tasks 而指到别的任务）。
std::string s_confirm_id;
bool s_confirm_target = false;
// 后台自动刷新：进页面就先刷，之后每 30 秒静默刷一次。
lv_timer_t* s_refresh_timer = nullptr;
// 加载看门狗：卡住就放开 busy 并提示，别一直停在「加载打卡任务...」
lv_timer_t* s_watch_timer = nullptr;
uint32_t s_fetch_start_ms = 0;
constexpr uint32_t kAutoRefreshMs = 60000;

Filter s_filter = Filter::Pending;

struct FetchResult {
    uint32_t session = 0;
    uint32_t gen = 0;  // 请求代号：只有最新一代的结果才能落 UI
    bool ok = false;
    std::string error;
    std::vector<CheckinTask> tasks;
    CheckinPeriod period;
};

struct CheckResult {
    uint32_t session = 0;
    std::string id;
    bool done = false;
    bool ok = false;
    std::string error;
};

Ui s_ui;
lv_obj_t* s_return_screen = nullptr;
std::vector<CheckinTask> s_tasks;
CheckinPeriod s_period;
std::atomic<bool> s_active{false};
std::atomic<bool> s_busy{false};
std::atomic<uint32_t> s_session{0};
std::atomic<uint32_t> s_fetch_gen{0};

void BuildRows();
void StartFetch();
void OnFetchWatch(lv_timer_t* timer);
void StartCheck(const std::string& id, bool done);
void StopWatchTimer();
int FindTaskIndexById(const std::string& id);

void OnToggleClicked(lv_event_t* event);
void OnConfirmOk(lv_event_t* event);
void OnConfirmCancel(lv_event_t* event);
void CloseConfirm();
void ShowConfirm(size_t index, bool target_done);
void StartRefreshTimer();
void StopRefreshTimer();
void OnPendingFilterClicked(lv_event_t* event);
void OnDoneFilterClicked(lv_event_t* event);
void OnBackClicked(lv_event_t* event);
void OnRefreshClicked(lv_event_t* event);
void OnScreenUnloaded(lv_event_t* event);
void OnScreenDeleted(lv_event_t* event);

void SetStatus(const char* text) {
    if (s_ui.status != nullptr) {
        lv_label_set_text(s_ui.status, text != nullptr ? text : "");
    }
}

void SetPeriodText(const CheckinPeriod& period) {
    if (s_ui.period == nullptr) {
        return;
    }
    if (!period.valid) {
        lv_label_set_text(s_ui.period, I18n::T("本周暂无打卡周期"));
        return;
    }
    char buf[96];
    if (!period.label.empty()) {
        std::snprintf(buf, sizeof(buf), "%s", period.label.c_str());
    } else {
        std::snprintf(buf, sizeof(buf), "%s ~ %s", period.start.c_str(),
                      period.end.c_str());
    }
    lv_label_set_text(s_ui.period, buf);
}

// 勾选后刷新进度文案：完成 x/y。
void UpdateProgress() {
    if (s_tasks.empty()) {
        SetStatus(I18n::T("本周暂无打卡任务"));
        return;
    }
    size_t done = 0;
    for (const auto& task : s_tasks) {
        if (task.done) {
            ++done;
        }
    }
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%s %u/%u", I18n::T("完成"),
                  static_cast<unsigned>(done),
                  static_cast<unsigned>(s_tasks.size()));
    SetStatus(buf);
}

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

void StyleCheckBox(lv_obj_t* box, bool done) {
    if (done) {
        lv_obj_set_style_bg_color(box, lv_color_hex(kColorDone),
                                  LV_PART_MAIN);
        lv_obj_set_style_bg_opa(box, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_border_color(box, lv_color_hex(kColorDone),
                                      LV_PART_MAIN);
    } else {
        lv_obj_set_style_bg_opa(box, LV_OPA_TRANSP, LV_PART_MAIN);
        lv_obj_set_style_border_color(box, lv_color_hex(0x64748B),
                                      LV_PART_MAIN);
    }
}

void UpdateFilterButtons() {
    const bool pending = (s_filter == Filter::Pending);
    if (s_ui.pending_btn != nullptr) {
        lv_obj_set_style_bg_color(
            s_ui.pending_btn,
            lv_color_hex(pending ? kColorAccent : 0x1E2A45), LV_PART_MAIN);
    }
    if (s_ui.done_btn != nullptr) {
        lv_obj_set_style_bg_color(
            s_ui.done_btn, lv_color_hex(pending ? 0x1E2A45 : kColorAccent),
            LV_PART_MAIN);
    }
}

void BuildRows() {
    if (s_ui.list == nullptr) {
        return;
    }
    lv_obj_clean(s_ui.list);

    if (s_tasks.empty()) {
        // 空态只写状态栏文案，不在 flex 列表里放 align 控件。
        SetStatus(I18n::T("本周暂无打卡任务"));
        return;
    }

    size_t shown = 0;
    for (size_t i = 0; i < s_tasks.size(); ++i) {
        const CheckinTask& task = s_tasks[i];
        const bool want_done = (s_filter == Filter::Done);
        if (task.done != want_done) {
            continue;
        }
        ++shown;
        lv_obj_t* card = lv_obj_create(s_ui.list);
        lv_obj_remove_style_all(card);
        lv_obj_set_size(card, 616, 92);
        lv_obj_set_style_bg_color(
            card, lv_color_hex(task.done ? kColorCardDone : kColorCard),
            LV_PART_MAIN);
        lv_obj_set_style_bg_opa(card, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_radius(card, 20, LV_PART_MAIN);
        lv_obj_set_style_border_width(card, 1, LV_PART_MAIN);
        lv_obj_set_style_border_color(card, lv_color_hex(0x233252),
                                      LV_PART_MAIN);
        lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
        // 整行都能点：打勾区域太小不好按。
        lv_obj_add_event_cb(card, OnToggleClicked, LV_EVENT_CLICKED,
                            reinterpret_cast<void*>(static_cast<uintptr_t>(i)));

        // 小方块勾选框：完成后打对勾。
        lv_obj_t* box = lv_button_create(card);
        lv_obj_remove_style_all(box);
        lv_obj_set_pos(box, 22, 26);
        lv_obj_set_size(box, 40, 40);
        lv_obj_set_style_radius(box, 10, LV_PART_MAIN);
        lv_obj_set_style_border_width(box, 2, LV_PART_MAIN);
        StyleCheckBox(box, task.done);
        lv_obj_add_event_cb(box, OnToggleClicked, LV_EVENT_CLICKED,
                            reinterpret_cast<void*>(static_cast<uintptr_t>(i)));
        if (task.done) {
            lv_obj_t* tick = lv_label_create(box);
            lv_label_set_text(tick, LV_SYMBOL_OK);
            lv_obj_set_style_text_font(tick, &font_puhui_20_4, LV_PART_MAIN);
            lv_obj_set_style_text_color(tick, lv_color_hex(kColorBg),
                                        LV_PART_MAIN);
            lv_obj_remove_flag(tick, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_center(tick);
        }

        lv_obj_t* text = lv_label_create(card);
        lv_label_set_text(text, task.text.c_str());
        lv_label_set_long_mode(text, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_pos(text, 78, 30);
        lv_obj_set_size(text, 440, 32);
        lv_obj_set_style_text_font(text, &font_puhui_20_4, LV_PART_MAIN);
        lv_obj_set_style_text_color(
            text, lv_color_hex(task.done ? kColorSubtle : kColorText),
            LV_PART_MAIN);
        lv_obj_remove_flag(text, LV_OBJ_FLAG_CLICKABLE);

        if (task.done) {
            lv_obj_t* tag = lv_label_create(card);
            lv_label_set_text(tag, I18n::T("已完成"));
            lv_obj_set_style_text_font(tag, &font_puhui_20_4, LV_PART_MAIN);
            lv_obj_set_style_text_color(tag, lv_color_hex(kColorDone),
                                        LV_PART_MAIN);
            lv_obj_align(tag, LV_ALIGN_RIGHT_MID, -18, 0);
            lv_obj_remove_flag(tag, LV_OBJ_FLAG_CLICKABLE);
        }
    }

    if (shown == 0) {
        SetStatus(s_filter == Filter::Pending
                      ? I18n::T("没有待完成的打卡")
                      : I18n::T("还没有已完成的打卡"));
    }
}

void PostFetch(FetchResult* result) {
    if (lv_async_call(
            [](void* data) {
                std::unique_ptr<FetchResult> resolved(
                    static_cast<FetchResult*>(data));
                if (resolved->session !=
                        s_session.load(std::memory_order_relaxed) ||
                    resolved->gen !=
                        s_fetch_gen.load(std::memory_order_relaxed) ||
                    !s_active.load(std::memory_order_relaxed)) {
                    // 旧页面或已被更新请求取代的结果：直接丢弃，不动 busy。
                    return;
                }
                s_busy.store(false, std::memory_order_release);
                if (!resolved->ok) {
                    SetStatus(resolved->error.c_str());
                    return;
                }
                s_tasks = std::move(resolved->tasks);
                s_period = resolved->period;
                SetPeriodText(s_period);
                UpdateProgress();
                BuildRows();
                if (s_ui.confirm != nullptr) {
                    // 弹窗打开期间仍有在途刷新到达：按 id 重映射确认目标。
                    // 任务还在就把本地“待确认”的勾选值贴回去；不在了就关弹窗提示。
                    const int index = FindTaskIndexById(s_confirm_id);
                    if (index < 0) {
                        CloseConfirm();
                        SetStatus(I18n::T("这条打卡已经不存在，刷新看看"));
                    } else if (s_tasks[index].done != s_confirm_target) {
                        s_tasks[index].done = s_confirm_target;
                        UpdateProgress();
                        BuildRows();
                    }
                }
            },
            result) != LV_RESULT_OK) {
        if (result->session == s_session.load(std::memory_order_relaxed) &&
            result->gen == s_fetch_gen.load(std::memory_order_relaxed)) {
            s_busy.store(false, std::memory_order_release);
        }
        delete result;
    }
}

void OnFetchWatch(lv_timer_t* /*timer*/) {
    if (!s_active.load(std::memory_order_relaxed) ||
        !s_busy.load(std::memory_order_relaxed)) {
        return;
    }
    const uint32_t elapsed = lv_tick_elaps(s_fetch_start_ms);
    if (elapsed > 12000) {
        // 只解除 UI loading 并提示，不自动重发 fetch；若旧请求稍后返回，
        // PostFetch 的 gen/session 校验会决定是否采用。
        ESP_LOGW(TAG, "checkin fetch watchdog release (%ums)", elapsed);
        s_busy.store(false, std::memory_order_release);
        SetStatus(I18n::T("网络有点慢，点刷新重试"));
    } else if (elapsed > 6000) {
        SetStatus(I18n::T("网络有点慢，请稍候…"));
    }
}

void StartFetch() {
    if (s_busy.exchange(true)) {
        // 正在加载：不再“卡住 12s 就自动重发”，避免并发重复拉取；
        // 需要重试等当前请求收尾（看门狗会解除 loading 提示用户手动刷新）。
        return;
    }
    s_fetch_start_ms = lv_tick_get();
    if (s_tasks.empty()) {
        SetStatus(I18n::T("加载打卡任务..."));
    }

    auto* context = new FetchResult{};
    context->session = s_session.load(std::memory_order_relaxed);
    context->gen = s_fetch_gen.fetch_add(1, std::memory_order_acq_rel) + 1;

    if (xTaskCreate(
            [](void* arg) {
                auto* result = static_cast<FetchResult*>(arg);
                const std::string date = CheckinClient::Today();
                result->ok = CheckinClient::Fetch(date, result->tasks,
                                                  result->period,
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
                        s_session.load(std::memory_order_relaxed) ||
                    !s_active.load(std::memory_order_relaxed)) {
                    return;
                }
                if (!resolved->ok) {
                    // 写回失败：按 id 定位并回滚本地状态（仅当本地仍是这次乐观值）。
                    const int index = FindTaskIndexById(resolved->id);
                    if (index >= 0 &&
                        s_tasks[index].done == resolved->done) {
                        s_tasks[index].done = !resolved->done;
                        BuildRows();
                        UpdateProgress();
                    }
                    SetStatus(I18n::T("保存失败，请重试"));
                    return;
                }
                ESP_LOGI(TAG, "check saved: %s", resolved->id.c_str());
            },
            result) != LV_RESULT_OK) {
        delete result;
    }
}

void StartCheck(const std::string& id, bool done) {
    if (id.empty()) {
        return;
    }
    auto* context = new CheckResult{};
    context->session = s_session.load(std::memory_order_relaxed);
    context->id = id;
    context->done = done;

    if (xTaskCreate(
            [](void* arg) {
                auto* result = static_cast<CheckResult*>(arg);
                result->ok = CheckinClient::SetDone(result->id, result->done,
                                                    result->error);
                PostCheck(result);
                vTaskDelete(nullptr);
            },
            "checkin_mark", 6144, context, 4, nullptr) != pdPASS) {
        delete context;
        const int index = FindTaskIndexById(id);
        if (index >= 0 && s_tasks[index].done == done) {
            s_tasks[index].done = !done;
            BuildRows();
            UpdateProgress();
        }
        SetStatus(I18n::T("保存失败，请重试"));
    }
}

void OnToggleClicked(lv_event_t* event) {
    const size_t index =
        reinterpret_cast<uintptr_t>(lv_event_get_user_data(event));
    if (index >= s_tasks.size()) {
        return;
    }
    if (s_ui.confirm != nullptr) {
        return;
    }
    // 先打上勾，弹确认；取消会撤回。
    const bool target = !s_tasks[index].done;
    s_tasks[index].done = target;
    BuildRows();
    UpdateProgress();
    ShowConfirm(index, target);
}

void CloseConfirm() {
    if (s_ui.confirm != nullptr) {
        lv_obj_delete(s_ui.confirm);
        s_ui.confirm = nullptr;
    }
    s_confirm_id.clear();
    s_confirm_target = false;
}

void OnConfirmCancel(lv_event_t* /*event*/) {
    const std::string id = s_confirm_id;
    const bool target = s_confirm_target;
    CloseConfirm();
    const int index = FindTaskIndexById(id);
    if (index >= 0 && s_tasks[index].done == target) {
        s_tasks[index].done = !target;  // 撤回刚才那一下
        BuildRows();
        UpdateProgress();
    }
}

void OnConfirmOk(lv_event_t* /*event*/) {
    const std::string id = s_confirm_id;
    const bool target = s_confirm_target;
    CloseConfirm();
    const int index = FindTaskIndexById(id);
    if (index < 0) {
        // 确认期间刷新把这条任务刷没了：不提交，提示用户。
        SetStatus(I18n::T("这条打卡已经不存在，刷新看看"));
        return;
    }
    if (s_tasks[index].done != target) {
        s_tasks[index].done = target;
        BuildRows();
        UpdateProgress();
    }
    StartCheck(id, target);
}

void ShowConfirm(size_t index, bool target_done) {
    if (s_ui.screen == nullptr) {
        return;
    }
    CloseConfirm();
    s_confirm_id = s_tasks[index].id;
    s_confirm_target = target_done;

    // 透明底：只压一层几乎全透明的遮罩，后面内容照样能看见。
    lv_obj_t* overlay = lv_obj_create(s_ui.screen);
    s_ui.confirm = overlay;
    lv_obj_remove_style_all(overlay);
    lv_obj_set_pos(overlay, 0, 0);
    lv_obj_set_size(overlay, kPanelSize, kPanelSize);
    lv_obj_set_style_bg_opa(overlay, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_remove_flag(overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(overlay, OnConfirmCancel, LV_EVENT_CLICKED, nullptr);

    lv_obj_t* card = lv_obj_create(overlay);
    lv_obj_remove_style_all(card);
    lv_obj_set_size(card, 520, 240);
    lv_obj_center(card);
    lv_obj_set_style_bg_color(card, lv_color_hex(0x1B2439), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(card, 30, LV_PART_MAIN);
    lv_obj_set_style_border_width(card, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(card, lv_color_hex(0x2C3A55),
                                  LV_PART_MAIN);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* text = lv_label_create(card);
    lv_label_set_text(text,
                      target_done ? I18n::T("确认此项打卡已经完成吗？")
                                  : I18n::T("确认改回待完成吗？"));
    lv_obj_set_width(text, 440);
    lv_label_set_long_mode(text, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_style_text_font(text, &font_puhui_30_4, LV_PART_MAIN);
    lv_obj_set_style_text_color(text, lv_color_hex(kColorText),
                                LV_PART_MAIN);
    lv_obj_set_style_text_align(text, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_align(text, LV_ALIGN_TOP_MID, 0, 44);
    screen_make_input_passive(text);

    lv_obj_t* cancel = lv_button_create(card);
    lv_obj_remove_style_all(cancel);
    lv_obj_set_size(cancel, 200, 64);
    lv_obj_set_pos(cancel, 36, 148);
    lv_obj_set_style_bg_color(cancel, lv_color_hex(0x334155), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(cancel, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(cancel, 32, LV_PART_MAIN);
    lv_obj_add_event_cb(cancel, OnConfirmCancel, LV_EVENT_CLICKED, nullptr);
    lv_obj_t* cancel_label = lv_label_create(cancel);
    lv_label_set_text(cancel_label, I18n::T("取消"));
    lv_obj_set_style_text_font(cancel_label, &font_puhui_20_4, LV_PART_MAIN);
    lv_obj_set_style_text_color(cancel_label, lv_color_hex(kColorText),
                                LV_PART_MAIN);
    lv_obj_center(cancel_label);

    lv_obj_t* ok = lv_button_create(card);
    lv_obj_remove_style_all(ok);
    lv_obj_set_size(ok, 200, 64);
    lv_obj_set_pos(ok, 284, 148);
    lv_obj_set_style_bg_color(ok, lv_color_hex(kColorAccent), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(ok, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(ok, 32, LV_PART_MAIN);
    lv_obj_add_event_cb(ok, OnConfirmOk, LV_EVENT_CLICKED, nullptr);
    lv_obj_t* ok_label = lv_label_create(ok);
    lv_label_set_text(ok_label, I18n::T("确认"));
    lv_obj_set_style_text_font(ok_label, &font_puhui_20_4, LV_PART_MAIN);
    lv_obj_set_style_text_color(ok_label, lv_color_hex(0xFFFFFF),
                                LV_PART_MAIN);
    lv_obj_center(ok_label);
}

void OnAutoRefresh(lv_timer_t* /*timer*/) {
    if (!s_active.load(std::memory_order_relaxed)) {
        return;
    }
    // 确认弹窗打开期间暂缓自动刷新，避免把弹窗里“待确认”的行刷走/改错。
    if (s_ui.confirm != nullptr) {
        return;
    }
    StartFetch();
}

void StartRefreshTimer() {
    StopRefreshTimer();
    s_refresh_timer = lv_timer_create(OnAutoRefresh, kAutoRefreshMs, nullptr);
}

void StopRefreshTimer() {
    if (s_refresh_timer != nullptr) {
        lv_timer_delete(s_refresh_timer);
        s_refresh_timer = nullptr;
    }
}

void StopWatchTimer() {
    if (s_watch_timer != nullptr) {
        lv_timer_delete(s_watch_timer);
        s_watch_timer = nullptr;
    }
}

void OnRefreshClicked(lv_event_t* /*event*/) {
    StartFetch();
}

void OnPendingFilterClicked(lv_event_t* /*event*/) {
    s_filter = Filter::Pending;
    UpdateFilterButtons();
    UpdateProgress();
    BuildRows();
}

void OnDoneFilterClicked(lv_event_t* /*event*/) {
    s_filter = Filter::Done;
    UpdateFilterButtons();
    UpdateProgress();
    BuildRows();
}

void ReturnHome() {
    s_session.fetch_add(1, std::memory_order_acq_rel);
    s_active.store(false, std::memory_order_release);
    StopRefreshTimer();
    StopWatchTimer();
    CloseConfirm();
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
    StopRefreshTimer();
    StopWatchTimer();
    CloseConfirm();
}

void OnScreenDeleted(lv_event_t* event) {
    lv_obj_t* target = static_cast<lv_obj_t*>(lv_event_get_target(event));
    if (target != s_ui.screen) {
        return;
    }
    s_active.store(false, std::memory_order_release);
    s_session.fetch_add(1, std::memory_order_acq_rel);
    s_busy.store(false, std::memory_order_release);
    StopRefreshTimer();
    StopWatchTimer();
    s_confirm_id.clear();
    s_confirm_target = false;
    // 保留 s_tasks / s_period 作为下次进入的缓存，进来先画再刷。
    s_ui = Ui{};
}

lv_obj_t* MakeFilterButton(lv_obj_t* parent, int32_t x, int32_t y,
                           int32_t w, int32_t h, const char* text,
                           lv_event_cb_t cb) {
    lv_obj_t* btn = lv_button_create(parent);
    lv_obj_remove_style_all(btn);
    lv_obj_set_pos(btn, x, y);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_radius(btn, 16, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x1E2A45), LV_PART_MAIN);
    screen_swipe_back_ignore(btn, true);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, nullptr);
    lv_obj_t* label = lv_label_create(btn);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, &font_puhui_20_4, LV_PART_MAIN);
    lv_obj_set_style_text_color(label, lv_color_hex(kColorText),
                                LV_PART_MAIN);
    lv_obj_remove_flag(label, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_center(label);
    return btn;
}

lv_obj_t* MakeHeaderButton(lv_obj_t* parent, int32_t x, int32_t y, int32_t w,
                           int32_t h) {
    lv_obj_t* btn = lv_button_create(parent);
    lv_obj_remove_style_all(btn);
    lv_obj_set_pos(btn, x, y);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_bg_opa(btn, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0xFFFFFF),
                              LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(btn, LV_OPA_20, LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    screen_swipe_back_ignore(btn, true);
    return btn;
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

    lv_obj_t* back = MakeHeaderButton(screen, 20, 18, 64, 64);  // 与标题同中心 y=50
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
    lv_obj_set_pos(title, 100, 32);  // 文字中心 y=50，与返回键/刷新按钮同轴
    screen_make_input_passive(title);

    s_ui.period = lv_label_create(screen);
    lv_label_set_text(s_ui.period, "");
    lv_obj_set_width(s_ui.period, 480);
    lv_label_set_long_mode(s_ui.period, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_font(s_ui.period, &font_puhui_20_4, LV_PART_MAIN);
    lv_obj_set_style_text_color(s_ui.period, lv_color_hex(kColorSubtle),
                                LV_PART_MAIN);
    lv_obj_set_style_text_align(s_ui.period, LV_TEXT_ALIGN_CENTER,
                                LV_PART_MAIN);
    lv_obj_align(s_ui.period, LV_ALIGN_TOP_MID, 0, 88);
    screen_make_input_passive(s_ui.period);

    lv_obj_t* refresh = lv_button_create(screen);
    lv_obj_remove_style_all(refresh);
    lv_obj_set_size(refresh, 104, 52);
    lv_obj_set_pos(refresh, 596, 24);  // 右侧按钮中心 y=50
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
    lv_obj_set_pos(s_ui.list, 52, 122);
    lv_obj_set_size(s_ui.list, 616, 436);
    lv_obj_set_style_bg_opa(s_ui.list, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_pad_row(s_ui.list, 12, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_ui.list, 0, LV_PART_MAIN);
    lv_obj_set_flex_flow(s_ui.list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scrollbar_mode(s_ui.list, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_scroll_dir(s_ui.list, LV_DIR_VER);

    // 底部右侧：待完成 / 已完成 筛选，默认待完成。
    s_ui.pending_btn = MakeFilterButton(screen, 28, 626, 176, 68,
                                        I18n::T("待完成"),
                                        OnPendingFilterClicked);
    s_ui.done_btn = MakeFilterButton(screen, 216, 626, 176, 68,
                                     I18n::T("已完成"), OnDoneFilterClicked);
    UpdateFilterButtons();

    s_ui.status = lv_label_create(screen);
    lv_label_set_text(s_ui.status, "");
    lv_obj_set_width(s_ui.status, 300);
    lv_label_set_long_mode(s_ui.status, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_font(s_ui.status, &font_puhui_20_4, LV_PART_MAIN);
    lv_obj_set_style_text_color(s_ui.status, lv_color_hex(kColorSubtle),
                                LV_PART_MAIN);
    lv_obj_set_style_text_align(s_ui.status, LV_TEXT_ALIGN_RIGHT,
                                LV_PART_MAIN);
    lv_obj_set_pos(s_ui.status, 400, 646);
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
        s_confirm_id.clear();
        s_confirm_target = false;
        s_filter = Filter::Pending;
        UpdateFilterButtons();
        SetPeriodText(s_period);
        UpdateProgress();
        BuildRows();
        // 进来先刷一次，之后每 30 秒静默刷新，别等用户盯着页面自己刷。
        StartFetch();
        StartRefreshTimer();
        if (s_watch_timer == nullptr) {
            s_watch_timer = lv_timer_create(OnFetchWatch, 1000, nullptr);
        }
    } else {
        ESP_LOGI(TAG, "unload: checkin_screen");
        s_active.store(false, std::memory_order_release);
        s_session.fetch_add(1, std::memory_order_acq_rel);
        s_busy.store(false, std::memory_order_release);
        StopRefreshTimer();
        StopWatchTimer();
        CloseConfirm();
    }
}
