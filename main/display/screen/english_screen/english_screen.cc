#include "english_screen.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "application.h"
#include "assets/lang_config.h"
#include "chat_screen/chat_screen.h"
#include "english_client.h"
#include "english_types.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include <font_awesome.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "home_screen/home_screen.h"
#include "i18n.h"
#include "podcast_player.h"
#include "screen_util.h"

LV_FONT_DECLARE(font_puhui_20_4);
LV_FONT_DECLARE(font_puhui_30_4);

namespace {

constexpr const char* TAG = "EnglishScreen";
constexpr uint32_t kChoiceFeedbackMs = 650;
// 自动发音：进页先立刻试一次；失败（语音链路还没让出、播放器忙）按次数重试，
// 都失败才在状态栏提示，避免一进页就被上一次的残留状态噎住。
constexpr int kAutoPronounceMaxAttempts = 5;
constexpr uint32_t kAutoPronounceRetryMs = 800;
constexpr int64_t kTasksCacheFreshSeconds = 30 * 60;
constexpr int32_t kPanelSize = 720;
constexpr int32_t kContentX = 32;
constexpr int32_t kContentY = 100;
constexpr int32_t kContentWidth = 656;
constexpr int32_t kContentHeight = 480;
constexpr uint32_t kColorBg = 0x0B1020;
constexpr uint32_t kColorPanel = 0x111827;
constexpr uint32_t kColorCard = 0x182033;
constexpr uint32_t kColorCardPressed = 0x24314D;
constexpr uint32_t kColorAccent = 0x60A5FA;
constexpr uint32_t kColorSuccess = 0x34D399;
constexpr uint32_t kColorWarning = 0xFBBF24;
constexpr uint32_t kColorDanger = 0xF87171;
constexpr uint32_t kColorText = 0xF8FAFC;
constexpr uint32_t kColorSubtle = 0x94A3B8;
constexpr uint32_t kColorChoice = 0xE2E8F0;

// 服务端目前不返回 audio_url；百度发音对词组覆盖更稳。
std::string BuildFallbackAudioUrl(const std::string& text) {
    if (text.empty()) {
        return {};
    }
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string encoded;
    encoded.reserve(text.size() * 3);
    for (unsigned char ch : text) {
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
            (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' ||
            ch == '.' || ch == '~') {
            encoded.push_back(static_cast<char>(ch));
        } else {
            encoded.push_back('%');
            encoded.push_back(kHex[ch >> 4]);
            encoded.push_back(kHex[ch & 0x0F]);
        }
    }
    return "https://fanyi.baidu.com/gettts?lan=en&spd=4&source=web&text=" +
           encoded;
}

// 选项里不显示词性：“n. 苹果” → “苹果”，“动词：跑” → “跑”。
// 只认真白名单里的词性标记，认不出来就原样返回，避免误删正文。
bool IsPartOfSpeechWord(const std::string& word) {
    static const char* const kWords[] = {
        "n",    "v",   "vt",  "vi",   "adj",  "adv",   "prep", "conj",
        "pron", "num", "art", "aux",  "int",  "phr",   "abbr", "pl",
        "det",  "suf", "pref", "aux-v", "link-v"};
    for (const char* candidate : kWords) {
        if (word == candidate) {
            return true;
        }
    }
    return false;
}

std::string LowerAscii(std::string text) {
    for (char& ch : text) {
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
    }
    return text;
}

// 跳过词性标记与正文之间的分隔符，返回正文起点；没有分隔符返回 npos。
size_t SkipPosSeparator(const std::string& text, size_t pos) {
    size_t after_spaces = pos;
    while (after_spaces < text.size() &&
           (text[after_spaces] == ' ' || text[after_spaces] == '\t')) {
        ++after_spaces;
    }
    if (after_spaces >= text.size()) {
        return std::string::npos;
    }
    if (after_spaces > pos) {
        // 有空格就算分隔符（“adj 大的”）。
        return after_spaces;
    }
    static const char* const kSeparators[] = {":", "：", "、", "，", ",", ")",
                                              "）", "-",  "—", "·"};
    for (const char* separator : kSeparators) {
        const size_t len = std::strlen(separator);
        if (text.compare(pos, len, separator) != 0) {
            continue;
        }
        size_t body = pos + len;
        while (body < text.size() &&
               (text[body] == ' ' || text[body] == '\t')) {
            ++body;
        }
        return body < text.size() ? body : std::string::npos;
    }
    return std::string::npos;
}

std::string StripPartOfSpeech(const std::string& text) {
    size_t start = 0;
    while (start < text.size() && (text[start] == ' ' || text[start] == '\t')) {
        ++start;
    }
    if (start >= text.size()) {
        return text;
    }

    // 1) 英文缩写：n. / adj. / vt / phr.
    size_t word_end = start;
    while (word_end < text.size() && word_end - start < 9) {
        const char ch = text[word_end];
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || ch == '-') {
            ++word_end;
        } else {
            break;
        }
    }
    const std::string word =
        LowerAscii(text.substr(start, word_end - start));
    if (!word.empty() && word_end > start && IsPartOfSpeechWord(word)) {
        size_t cursor = word_end;
        bool had_dot = false;
        if (cursor < text.size() && text[cursor] == '.') {
            ++cursor;
            had_dot = true;
        }
        size_t body = SkipPosSeparator(text, cursor);
        if (body == std::string::npos && had_dot) {
            // “n.苹果” 这种没有分隔符的写法。
            while (cursor < text.size() &&
                   (text[cursor] == ' ' || text[cursor] == '\t')) {
                ++cursor;
            }
            body = cursor < text.size() ? cursor : std::string::npos;
        }
        if (body != std::string::npos) {
            return text.substr(body);
        }
    }

    // 2) 中文词性前缀：名词 / 动词 / 形容词 …（必须跟分隔符）
    static const char* const kChinesePoses[] = {
        "形容词", "感叹词", "名词", "动词", "副词", "介词",
        "连词",   "代词",   "冠词", "数词", "量词", "短语",
        "词组",   "助词",   "叹词"};
    for (const char* pos : kChinesePoses) {
        const size_t len = std::strlen(pos);
        if (text.compare(start, len, pos) != 0) {
            continue;
        }
        const size_t body = SkipPosSeparator(text, start + len);
        if (body != std::string::npos) {
            return text.substr(body);
        }
    }
    return text;
}

enum class RequestKind : uint8_t {
    Tasks,
    Review,
};

struct EnglishUi {
    lv_obj_t* screen = nullptr;
    lv_obj_t* content = nullptr;
    lv_obj_t* status = nullptr;
    lv_obj_t* progress = nullptr;
    lv_obj_t* stage_caption = nullptr;
    lv_obj_t* card = nullptr;
    lv_obj_t* card_label = nullptr;
};

struct RequestResult {
    uint32_t session = 0;
    uint32_t generation = 0;
    RequestKind kind = RequestKind::Tasks;
    EnglishTaskList tasks;
    EnglishReview review;
    std::string task_id;
    std::string word_id;
    std::string result;
    std::string error;
    int index = 0;
};

EnglishUi s_ui;
lv_obj_t* s_bound_screen = nullptr;
lv_obj_t* s_return_screen = nullptr;
EnglishTaskList s_tasks;
// 上次成功拉到的任务列表：再次进入时先显示，后台再刷新。
EnglishTaskList s_cached_tasks;
bool s_cache_valid = false;
std::time_t s_tasks_cache_at = 0;

constexpr const char* kTasksCachePath = "/sdcard/system/english_tasks.txt";
std::mutex s_tasks_cache_mutex;

BaseType_t CreateWorkerTask(TaskFunction_t function, const char* name,
                            uint32_t stack_depth, void* arg);
void FinishWorkerTask();

struct TasksCacheWriteArg {
    EnglishTaskList tasks;
    std::time_t timestamp = 0;
};

// SD 卡写放到后台任务：LVGL 线程里同步 fopen/fprintf/fclose 会吃掉帧。
void SaveTasksCacheWorker(void* arg) {
    std::unique_ptr<TasksCacheWriteArg> job(
        static_cast<TasksCacheWriteArg*>(arg));
    std::lock_guard<std::mutex> lock(s_tasks_cache_mutex);
    FILE* file = std::fopen(kTasksCachePath, "w");
    if (file != nullptr) {
        std::fprintf(file, "#%d\n", static_cast<int>(job->timestamp));
        for (const auto& task : job->tasks) {
            std::fprintf(file, "%s|%s|%s|%d|%d\n", task.id.c_str(),
                         task.task_date.c_str(), task.status.c_str(),
                         task.phrase_count, task.can_review ? 1 : 0);
        }
        std::fclose(file);
    }
    FinishWorkerTask();
}

void SaveTasksCacheAsync(const EnglishTaskList& tasks, std::time_t timestamp) {
    auto* job = new TasksCacheWriteArg{tasks, timestamp};
    if (CreateWorkerTask(SaveTasksCacheWorker, "english_cache", 8192, job) !=
        pdPASS) {
        delete job;
    }
}

// 解析 SD 上的任务列表缓存（只在后台 worker 里调用，调用方需持
// s_tasks_cache_mutex）。不直接改 UI 全局状态。
void ParseTasksCacheFile(EnglishTaskList& tasks, std::time_t& timestamp,
                         bool& has_timestamp) {
    FILE* file = std::fopen(kTasksCachePath, "r");
    if (file == nullptr) {
        return;
    }
    char line[512];
    while (std::fgets(line, sizeof(line), file) != nullptr) {
        std::string text(line);
        while (!text.empty() &&
               (text.back() == '\n' || text.back() == '\r')) {
            text.pop_back();
        }
        if (text.empty()) {
            continue;
        }
        if (!has_timestamp && text.front() == '#') {
            const long long parsed = std::atoll(text.c_str() + 1);
            if (parsed > 0) {
                timestamp = static_cast<std::time_t>(parsed);
                has_timestamp = true;
            }
            continue;
        }
        std::string fields[5];
        size_t field = 0;
        size_t start = 0;
        for (size_t i = 0; i <= text.size() && field < 5; ++i) {
            if (i == text.size() || text[i] == '|') {
                if (field < 5) {
                    fields[field] = text.substr(start, i - start);
                    ++field;
                }
                start = i + 1;
            }
        }
        if (field < 5 || fields[0].empty()) {
            continue;
        }
        EnglishTask task;
        task.id = fields[0];
        task.task_date = fields[1];
        task.status = fields[2];
        task.phrase_count = std::atoi(fields[3].c_str());
        task.can_review = fields[4] == "1";
        tasks.push_back(std::move(task));
    }
    std::fclose(file);
}
EnglishReview s_review;
std::string s_current_task_id;
size_t s_current_index = 0;
uint8_t s_stage = 0;
bool s_in_review = false;
bool s_choice_locked = false;
int s_choice_correct = -1;
lv_obj_t* s_choice_buttons[4] = {};
lv_timer_t* s_choice_feedback_timer = nullptr;
// 进入一条短句时自动读音的重试定时器（只跑一次）。
lv_timer_t* s_auto_pronounce_timer = nullptr;
int s_auto_pronounce_attempt = 0;
// 复习内容加载看门狗定时器（只跑一次）。
lv_timer_t* s_review_load_timer = nullptr;
std::atomic<bool> s_screen_active{false};
std::atomic<bool> s_busy{false};
std::atomic<int> s_busy_kind{0};
std::atomic<uint32_t> s_busy_generation{0};
std::atomic<int64_t> s_busy_since_us{0};
std::atomic<uint32_t> s_session{0};
std::atomic<uint32_t> s_request_generation{0};
std::atomic<bool> s_submit_busy{false};
std::atomic<uint32_t> s_pronounce_generation{0};
std::atomic<bool> s_pronounce_retried{false};
// 每次点任务/离开复习都自增：用于丢弃过期的“读复习缓存”后台结果。
std::atomic<uint32_t> s_task_open_generation{0};
std::string s_pronounce_url;

// 复习中断后保留进度：只保留在当前固件进程内，不做跨重启持久化。
std::string s_history_task_id;
EnglishReview s_history_review;
size_t s_history_index = 0;
uint8_t s_history_stage = 0;
bool s_has_history = false;

void SaveReviewProgress() {
    if (!s_in_review || s_current_task_id.empty() ||
        s_review.entries.empty()) {
        return;
    }
    s_history_task_id = s_current_task_id;
    s_history_review = s_review;
    s_history_index = s_current_index;
    s_history_stage = s_stage;
    s_has_history = true;
}

void CancelChoiceFeedback() {
    if (s_choice_feedback_timer != nullptr) {
        lv_timer_delete(s_choice_feedback_timer);
        s_choice_feedback_timer = nullptr;
    }
}

void CancelAutoPronounce() {
    if (s_auto_pronounce_timer != nullptr) {
        lv_timer_delete(s_auto_pronounce_timer);
        s_auto_pronounce_timer = nullptr;
    }
}

void CancelReviewLoadTimeout() {
    if (s_review_load_timer != nullptr) {
        lv_timer_delete(s_review_load_timer);
        s_review_load_timer = nullptr;
    }
}

bool RestoreReviewProgress(const std::string& task_id) {
    if (!s_has_history || s_history_task_id != task_id ||
        s_history_review.entries.empty() ||
        s_history_index >= s_history_review.entries.size()) {
        return false;
    }
    s_review = s_history_review;
    s_current_task_id = task_id;
    s_current_index = s_history_index;
    s_stage = s_history_stage;
    s_in_review = true;
    return true;
}

uint32_t CurrentSession() {
    return s_session.load(std::memory_order_relaxed);
}

bool IsCurrentRequest(const RequestResult& result) {
    return s_screen_active.load(std::memory_order_relaxed) &&
           result.session == CurrentSession() &&
           result.generation ==
               s_request_generation.load(std::memory_order_relaxed);
}

void SetStatus(const char* text) {
    if (s_ui.status != nullptr) {
        lv_label_set_text(s_ui.status, text != nullptr ? text : "");
    }
}

struct StatusMessage {
    uint32_t session = 0;
    std::string text;
};

// 异步写状态栏统一按 session 过滤：旧页面/旧请求的提示不会写到新页面上。
void PostSetStatusForSession(const char* text, uint32_t session) {
    if (text == nullptr) {
        return;
    }
    auto* message = new StatusMessage{session, text};
    if (lv_async_call(
            [](void* data) {
                std::unique_ptr<StatusMessage> message(
                    static_cast<StatusMessage*>(data));
                if (!s_screen_active.load(std::memory_order_acquire) ||
                    message->session != CurrentSession()) {
                    return;
                }
                SetStatus(message->text.c_str());
            },
            message) != LV_RESULT_OK) {
        delete message;
    }
}

void PostSetStatus(const char* text) {
    PostSetStatusForSession(text, CurrentSession());
}

void ResetContentRefs() {
    CancelChoiceFeedback();
    CancelAutoPronounce();
    s_ui.progress = nullptr;
    s_ui.stage_caption = nullptr;
    s_ui.card = nullptr;
    s_ui.card_label = nullptr;
    s_choice_locked = false;
    s_choice_correct = -1;
    std::memset(s_choice_buttons, 0, sizeof(s_choice_buttons));
}

lv_obj_t* CreateButton(lv_obj_t* parent, int32_t x, int32_t y,
                       int32_t width, int32_t height, const char* text,
                       uint32_t color, lv_event_cb_t callback) {
    lv_obj_t* button = lv_button_create(parent);
    lv_obj_set_size(button, width, height);
    lv_obj_set_pos(button, x, y);
    lv_obj_set_style_radius(button, 18, LV_PART_MAIN);
    lv_obj_set_style_bg_color(button, lv_color_hex(color), LV_PART_MAIN);
    lv_obj_set_style_bg_color(button, lv_color_hex(color),
                              LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_set_style_shadow_width(button, 0, LV_PART_MAIN);
    lv_obj_set_style_border_width(button, 0, LV_PART_MAIN);
    screen_swipe_back_ignore(button, true);
    if (callback != nullptr) {
        lv_obj_add_event_cb(button, callback, LV_EVENT_CLICKED, nullptr);
    }

    lv_obj_t* label = lv_label_create(button);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, &font_puhui_20_4, LV_PART_MAIN);
    lv_obj_set_style_text_color(label, lv_color_hex(0x0B1020),
                                LV_PART_MAIN);
    lv_obj_center(label);
    return button;
}

lv_obj_t* CreateChoiceButton(lv_obj_t* parent, int32_t x, int32_t y,
                             int32_t width, int32_t height, const char* text,
                             lv_event_cb_t callback, uintptr_t index) {
    lv_obj_t* button = lv_button_create(parent);
    lv_obj_set_size(button, width, height);
    lv_obj_set_pos(button, x, y);
    lv_obj_set_style_radius(button, 20, LV_PART_MAIN);
    lv_obj_set_style_bg_color(button, lv_color_hex(kColorChoice),
                              LV_PART_MAIN);
    lv_obj_set_style_bg_color(button, lv_color_hex(kColorAccent),
                              LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_set_style_shadow_width(button, 0, LV_PART_MAIN);
    lv_obj_set_style_border_width(button, 0, LV_PART_MAIN);
    screen_swipe_back_ignore(button, true);
    lv_obj_add_event_cb(button, callback, LV_EVENT_CLICKED,
                        reinterpret_cast<void*>(index));

    lv_obj_t* label = lv_label_create(button);
    lv_label_set_text(label, text);
    lv_obj_set_width(label, width - 28);
    lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(label, &font_puhui_20_4, LV_PART_MAIN);
    lv_obj_set_style_text_color(label, lv_color_hex(0x0B1020),
                                LV_PART_MAIN);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_center(label);
    return button;
}

void ConfigurePageContent() {
    lv_obj_set_style_bg_color(s_ui.content,
                              lv_color_hex(kColorPanel), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_ui.content, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(s_ui.content, 22, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_ui.content, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_ui.content, 0, LV_PART_MAIN);
    lv_obj_set_style_layout(s_ui.content, LV_LAYOUT_NONE, 0);
    lv_obj_set_scrollbar_mode(s_ui.content, LV_SCROLLBAR_MODE_OFF);
}

void ConfigureListContent() {
    ConfigurePageContent();
    lv_obj_set_style_pad_all(s_ui.content, 12, LV_PART_MAIN);
    lv_obj_set_style_pad_row(s_ui.content, 10, LV_PART_MAIN);
    lv_obj_set_flex_flow(s_ui.content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_ui.content, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scrollbar_mode(s_ui.content, LV_SCROLLBAR_MODE_AUTO);
}

void ShowCenteredMessage(const char* text, bool show_back_button,
                         bool compact = false);
void OnBackToListClicked(lv_event_t* /*event*/);
void OnTaskClicked(lv_event_t* event);
void OnCardClicked(lv_event_t* /*event*/);
void OnPronounceClicked(lv_event_t* /*event*/);
void OnPronouncePlayerEvent(PodcastPlayerEvent event, const char* detail,
                            void* ctx);
void OnChoiceClicked(lv_event_t* event);
void OnRememberedClicked(lv_event_t* /*event*/);
void OnForgottenClicked(lv_event_t* /*event*/);
void StartTasksWorker();
bool StartReviewWorker(const std::string& task_id);
void StartSubmitWorker(const std::string& result);
void BuildTaskList();
void BuildReview();
void BuildChoice();
void BuildComplete();
void AdvanceAfterChoiceFeedback();
void AutoPronounceRetryTick(lv_timer_t* timer);
void StartAutoPronounceAttempt();
void StartAutoPronounce();

void AdvanceAfterChoiceFeedback() {
    CancelChoiceFeedback();
    // 防御：用户可能在反馈定时器到期前返回列表 / 退出复习，或索引已失效。
    if (!s_in_review || s_review.entries.empty() ||
        s_current_index >= s_review.entries.size()) {
        s_choice_locked = false;
        return;
    }
    if (s_current_index + 1 >= s_review.entries.size()) {
        BuildComplete();
        return;
    }
    // 状态栏交给提交 worker 的完成回调：成功才显示“结果已保存”，
    // 4xx/重试耗尽/队列满时不能被这里覆盖成“已保存”。
    s_current_index++;
    s_stage = 0;
    BuildReview();
}

void ShowCenteredMessage(const char* text, bool show_back_button,
                         bool compact) {
    ResetContentRefs();
    lv_obj_clean(s_ui.content);
    ConfigurePageContent();

    lv_obj_t* label = lv_label_create(s_ui.content);
    lv_label_set_text(label, text);
    lv_obj_set_width(label, kContentWidth - 64);
    lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(label,
                               compact ? &font_puhui_20_4 : &font_puhui_30_4,
                               LV_PART_MAIN);
    lv_obj_set_style_text_color(label,
                                lv_color_hex(compact ? kColorSubtle : kColorText),
                                LV_PART_MAIN);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER,
                                LV_PART_MAIN);
    lv_obj_align(label, LV_ALIGN_CENTER, 0,
                 show_back_button ? -40 : 0);
    screen_make_input_passive(label);

    if (show_back_button) {
        CreateButton(s_ui.content, 206, 330, 260, 64,
                     I18n::T("返回任务"), kColorAccent,
                     OnBackToListClicked);
    }
    screen_strip_shadows(s_ui.content);
}

void BuildTaskList() {
    s_in_review = false;
    ResetContentRefs();
    lv_obj_clean(s_ui.content);
    ConfigureListContent();

    if (s_tasks.empty()) {
        lv_obj_t* hint = lv_label_create(s_ui.content);
        lv_label_set_text(hint, I18n::T("还未收到任务"));
        lv_obj_set_style_text_font(hint, &font_puhui_20_4, LV_PART_MAIN);
        lv_obj_set_style_text_color(hint, lv_color_hex(kColorSubtle),
                                    LV_PART_MAIN);
        lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER,
                                    LV_PART_MAIN);
        lv_obj_set_width(hint, kContentWidth - 32);
        lv_obj_align(hint, LV_ALIGN_CENTER, 0, 0);
        screen_make_input_passive(hint);
        return;
    }

    for (size_t index = 0; index < s_tasks.size(); ++index) {
        const EnglishTask& task = s_tasks[index];
        lv_obj_t* row = lv_obj_create(s_ui.content);
        lv_obj_set_size(row, kContentWidth - 8, 92);
        lv_obj_set_style_radius(row, 18, LV_PART_MAIN);
        lv_obj_set_style_bg_color(row, lv_color_hex(kColorCard),
                                  LV_PART_MAIN);
        lv_obj_set_style_bg_color(row, lv_color_hex(kColorCardPressed),
                                  LV_PART_MAIN | LV_STATE_PRESSED);
        lv_obj_set_style_border_width(row, 0, LV_PART_MAIN);
        lv_obj_set_style_pad_all(row, 16, LV_PART_MAIN);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(
            row, OnTaskClicked, LV_EVENT_CLICKED,
            reinterpret_cast<void*>(static_cast<uintptr_t>(index)));

        char meta_buffer[96];
        std::snprintf(meta_buffer, sizeof(meta_buffer), "%s · %d 个短句",
                      task.task_date.c_str(), task.phrase_count);
        lv_obj_t* meta = lv_label_create(row);
        lv_label_set_text(meta, meta_buffer);
        lv_obj_set_style_text_font(meta, &font_puhui_20_4, LV_PART_MAIN);
        lv_obj_set_style_text_color(meta, lv_color_hex(kColorText),
                                    LV_PART_MAIN);
        lv_obj_align(meta, LV_ALIGN_TOP_LEFT, 0, 0);
        screen_make_input_passive(meta);

        lv_obj_t* state = lv_label_create(row);
        const char* state_text = task.status == "completed"
                                     ? I18n::T("已完成")
                                     : task.status == "in_progress"
                                           ? I18n::T("进行中")
                                           : I18n::T("未开始");
        const bool resumable =
            s_has_history && s_history_task_id == task.id &&
            s_history_index < s_history_review.entries.size();
        if (resumable) {
            state_text = I18n::T("继续复习");
        }
        lv_label_set_text(state, state_text);
        lv_obj_set_style_text_font(state, &font_puhui_20_4, LV_PART_MAIN);
        lv_obj_set_style_text_color(
            state, lv_color_hex(resumable ? kColorAccent
                                    : task.status == "completed"
                                          ? kColorSuccess
                                          : kColorSubtle),
            LV_PART_MAIN);
        lv_obj_align(state, LV_ALIGN_BOTTOM_LEFT, 0, 0);
        screen_make_input_passive(state);

        lv_obj_t* action = lv_label_create(row);
        lv_label_set_text(action,
                          resumable ? I18n::T("继续 >") : I18n::T("复习 >"));
        lv_obj_set_style_text_font(action, &font_puhui_20_4, LV_PART_MAIN);
        lv_obj_set_style_text_color(action, lv_color_hex(kColorAccent),
                                    LV_PART_MAIN);
        lv_obj_align(action, LV_ALIGN_RIGHT_MID, 0, 0);
        screen_make_input_passive(action);

        // 任务行是动态重建的，补上手势冒泡，右滑返回才能在行上起手。
        screen_enable_gesture_bubble_recursive(row);
    }
}

void UpdateCard() {
    if (s_ui.card_label == nullptr || s_ui.stage_caption == nullptr ||
        s_ui.progress == nullptr || s_current_index >= s_review.entries.size()) {
        return;
    }
    const EnglishEntry& entry = s_review.entries[s_current_index];
    const char* caption = I18n::T("中文含义");
    const char* text = entry.meaning.c_str();
    if (s_stage == 1) {
        caption = I18n::T("英文短句");
        text = entry.phrase.c_str();
    } else if (s_stage == 2) {
        caption = I18n::T("场景例句");
        text = entry.example.c_str();
    }
    lv_label_set_text(s_ui.stage_caption, caption);
    lv_label_set_text(s_ui.card_label, text);

    char progress[32];
    std::snprintf(progress, sizeof(progress), "%u / %u",
                  static_cast<unsigned>(s_current_index + 1),
                  static_cast<unsigned>(s_review.entries.size()));
    lv_label_set_text(s_ui.progress, progress);
}

void BuildReview() {
    s_in_review = true;
    ResetContentRefs();
    lv_obj_clean(s_ui.content);
    ConfigurePageContent();
    if (s_review.entries.empty()) {
        ShowCenteredMessage(I18n::T("暂无复习短句"), true);
        return;
    }
    const EnglishEntry& entry = s_review.entries[s_current_index];
    if (entry.options.size() >= 2 && entry.options.size() <= 4 &&
        entry.correct_index >= 0 &&
        entry.correct_index < static_cast<int>(entry.options.size())) {
        BuildChoice();
        // 主题给按钮自带向下投影，卡片里再套按钮会显得脏，整页统一清掉。
        screen_strip_shadows(s_ui.content);
        StartAutoPronounce();
        return;
    }

    s_ui.stage_caption = lv_label_create(s_ui.content);
    lv_obj_set_style_text_font(s_ui.stage_caption, &font_puhui_20_4,
                               LV_PART_MAIN);
    lv_obj_set_style_text_color(s_ui.stage_caption,
                                lv_color_hex(kColorAccent), LV_PART_MAIN);
    lv_obj_align(s_ui.stage_caption, LV_ALIGN_TOP_MID, 0, 8);
    screen_make_input_passive(s_ui.stage_caption);

    s_ui.progress = lv_label_create(s_ui.content);
    lv_obj_set_style_text_font(s_ui.progress, &font_puhui_20_4,
                               LV_PART_MAIN);
    lv_obj_set_style_text_color(s_ui.progress,
                                lv_color_hex(kColorSubtle), LV_PART_MAIN);
    lv_obj_align(s_ui.progress, LV_ALIGN_TOP_RIGHT, -16, 8);
    screen_make_input_passive(s_ui.progress);

    s_ui.card = lv_obj_create(s_ui.content);
    lv_obj_set_pos(s_ui.card, 16, 54);
    lv_obj_set_size(s_ui.card, kContentWidth - 32, 300);
    lv_obj_set_style_radius(s_ui.card, 28, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_ui.card, lv_color_hex(kColorCard),
                              LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_ui.card, lv_color_hex(kColorCardPressed),
                              LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_set_style_border_width(s_ui.card, 0, LV_PART_MAIN);
    lv_obj_add_flag(s_ui.card, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_ui.card, OnCardClicked, LV_EVENT_CLICKED,
                        nullptr);
    screen_swipe_back_ignore(s_ui.card, true);

    s_ui.card_label = lv_label_create(s_ui.card);
    lv_obj_set_width(s_ui.card_label, kContentWidth - 96);
    lv_label_set_long_mode(s_ui.card_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(s_ui.card_label, &font_puhui_30_4,
                               LV_PART_MAIN);
    lv_obj_set_style_text_color(s_ui.card_label,
                                lv_color_hex(kColorText), LV_PART_MAIN);
    lv_obj_set_style_text_align(s_ui.card_label, LV_TEXT_ALIGN_CENTER,
                                LV_PART_MAIN);
    lv_obj_center(s_ui.card_label);
    screen_make_input_passive(s_ui.card_label);

    lv_obj_t* hint = lv_label_create(s_ui.content);
    lv_label_set_text(hint, I18n::T("轻触卡片翻面"));
    lv_obj_set_style_text_font(hint, &font_puhui_20_4, LV_PART_MAIN);
    lv_obj_set_style_text_color(hint, lv_color_hex(kColorSubtle),
                                LV_PART_MAIN);
    lv_obj_align(hint, LV_ALIGN_TOP_MID, 0, 366);
    screen_make_input_passive(hint);

    CreateButton(s_ui.content, 40, 402, 280, 64,
                 I18n::T("还需努力"), kColorWarning,
                 OnForgottenClicked);
    CreateButton(s_ui.content, 352, 402, 280, 64,
                 I18n::T("已经掌握"), kColorSuccess,
                 OnRememberedClicked);
    UpdateCard();
    screen_strip_shadows(s_ui.content);
    StartAutoPronounce();
}

void BuildChoice() {
    const EnglishEntry& entry = s_review.entries[s_current_index];
    s_choice_locked = false;
    s_choice_correct = entry.correct_index;

    s_ui.stage_caption = lv_label_create(s_ui.content);
    lv_label_set_text(s_ui.stage_caption, I18n::T("选出正确的中文意思"));
    lv_obj_set_style_text_font(s_ui.stage_caption, &font_puhui_20_4,
                               LV_PART_MAIN);
    lv_obj_set_style_text_color(s_ui.stage_caption,
                                lv_color_hex(kColorAccent), LV_PART_MAIN);
    lv_obj_align(s_ui.stage_caption, LV_ALIGN_TOP_LEFT, 16, 8);
    screen_make_input_passive(s_ui.stage_caption);

    s_ui.progress = lv_label_create(s_ui.content);
    lv_obj_set_style_text_font(s_ui.progress, &font_puhui_20_4,
                               LV_PART_MAIN);
    lv_obj_set_style_text_color(s_ui.progress,
                                lv_color_hex(kColorSubtle), LV_PART_MAIN);
    lv_obj_align(s_ui.progress, LV_ALIGN_TOP_RIGHT, -16, 8);
    screen_make_input_passive(s_ui.progress);
    char progress[32];
    std::snprintf(progress, sizeof(progress), "%u / %u",
                  static_cast<unsigned>(s_current_index + 1),
                  static_cast<unsigned>(s_review.entries.size()));
    lv_label_set_text(s_ui.progress, progress);

    s_ui.card = lv_obj_create(s_ui.content);
    lv_obj_set_pos(s_ui.card, 16, 52);
    lv_obj_set_size(s_ui.card, kContentWidth - 32, 210);
    lv_obj_set_style_radius(s_ui.card, 26, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_ui.card, lv_color_hex(kColorCard),
                              LV_PART_MAIN);
    lv_obj_set_style_border_width(s_ui.card, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_ui.card, 0, LV_PART_MAIN);

    s_ui.card_label = lv_label_create(s_ui.card);
    lv_obj_set_width(s_ui.card_label, kContentWidth - 72);
    lv_label_set_long_mode(s_ui.card_label, LV_LABEL_LONG_WRAP);
    lv_label_set_text(s_ui.card_label, entry.phrase.c_str());
    lv_obj_set_style_text_font(s_ui.card_label, &font_puhui_30_4,
                               LV_PART_MAIN);
    lv_obj_set_style_text_color(s_ui.card_label,
                                lv_color_hex(kColorText), LV_PART_MAIN);
    lv_obj_set_style_text_align(s_ui.card_label, LV_TEXT_ALIGN_CENTER,
                                LV_PART_MAIN);
    lv_obj_align(s_ui.card_label, LV_ALIGN_LEFT_MID, 20,
                 entry.phonetic.empty() ? -8 : -26);
    screen_make_input_passive(s_ui.card_label);

    if (!entry.phonetic.empty()) {
        lv_obj_t* phonetic = lv_label_create(s_ui.card);
        lv_obj_set_width(phonetic, kContentWidth - 72);
        lv_label_set_long_mode(phonetic, LV_LABEL_LONG_WRAP);
        lv_label_set_text(phonetic, entry.phonetic.c_str());
        lv_obj_set_style_text_font(phonetic, &font_puhui_20_4,
                                   LV_PART_MAIN);
        lv_obj_set_style_text_color(phonetic, lv_color_hex(kColorSubtle),
                                    LV_PART_MAIN);
        lv_obj_set_style_text_align(phonetic, LV_TEXT_ALIGN_CENTER,
                                    LV_PART_MAIN);
        lv_obj_align(phonetic, LV_ALIGN_LEFT_MID, 20, 26);
        screen_make_input_passive(phonetic);
    }

    // 发音按钮放卡片底部居中：原来挤在右侧，和居中的词组/音标不对齐。
    const std::string pronounce_label =
        std::string(FONT_AWESOME_VOLUME_HIGH) + " " + I18n::T("发音");
    CreateButton(s_ui.card, 245, 150, 150, 46, pronounce_label.c_str(),
                 kColorAccent, OnPronounceClicked);

    for (size_t i = 0; i < entry.options.size(); ++i) {
        const int32_t x = static_cast<int32_t>(16 + (i % 2) * 328);
        const int32_t y = static_cast<int32_t>(278 + (i / 2) * 96);
        const std::string option_text = StripPartOfSpeech(entry.options[i]);
        s_choice_buttons[i] = CreateChoiceButton(
            s_ui.content, x, y, 312, 84, option_text.c_str(),
            OnChoiceClicked, i);
    }
}

void BuildComplete() {
    CancelChoiceFeedback();
    s_in_review = false;
    ShowCenteredMessage(
        I18n::T("本次复习完成\n未掌握的短句已加入成长记录"), true);
    // 不再用“复习完成”覆盖状态栏：最后一题的保存结果（成功/4xx/重试耗尽）
    // 由提交回调写入，不能在这里被盖掉。
}

void PostRequestResult(RequestResult* result) {
    if (lv_async_call(
            [](void* data) {
                std::unique_ptr<RequestResult> resolved(
                    static_cast<RequestResult*>(data));
                if (!IsCurrentRequest(*resolved)) {
                    // 只有当前占用 busy 的请求才能交还，避免被抢占的旧请求
                    // 把正在进行的新请求误标为空闲。
                    if (resolved->session == CurrentSession() &&
                        resolved->generation ==
                            s_busy_generation.load(
                                std::memory_order_relaxed)) {
                        s_busy.store(false, std::memory_order_release);
                        s_busy_kind.store(0, std::memory_order_relaxed);
                        s_busy_generation.store(0,
                                                std::memory_order_relaxed);
                    }
                    return;
                }
                s_busy.store(false, std::memory_order_release);
                s_busy_kind.store(0, std::memory_order_relaxed);
                s_busy_generation.store(0, std::memory_order_relaxed);
                if (resolved->kind == RequestKind::Review) {
                    CancelReviewLoadTimeout();
                }
                if (!resolved->error.empty()) {
                    if (resolved->kind == RequestKind::Review) {
                        ShowCenteredMessage(resolved->error.c_str(), true);
                    }
                    SetStatus(resolved->error.c_str());
                    return;
                }
                switch (resolved->kind) {
                    case RequestKind::Tasks:
                        s_tasks = std::move(resolved->tasks);
                        s_cached_tasks = s_tasks;
                        s_cache_valid = true;
                        s_tasks_cache_at = std::time(nullptr);
                        SaveTasksCacheAsync(s_tasks, s_tasks_cache_at);
                        if (!s_current_task_id.empty()) {
                            // 用户已经点进某个任务（正在后台读缓存/复习）：
                            // 列表数据静默更新，不能把当前页面盖回任务列表。
                            break;
                        }
                        BuildTaskList();
                        SetStatus(s_tasks.empty()
                                      ? I18n::T("还未收到任务")
                                      : I18n::T("选择任务开始复习"));
                        break;
                    case RequestKind::Review:
                        if (!s_current_task_id.empty() &&
                            s_current_task_id == resolved->task_id &&
                            s_in_review && s_current_index > 0) {
                            SetStatus(I18n::T("内容已更新，本次先继续"));
                        } else {
                            s_review = std::move(resolved->review);
                            s_current_task_id = resolved->task_id;
                            s_current_index = 0;
                            s_stage = 0;
                            BuildReview();
                            if (s_review.entries.empty()) {
                                SetStatus(I18n::T("暂无复习短句"));
                            } else {
                                SetStatus(s_review.label.empty()
                                              ? I18n::T("轻触卡片翻面")
                                              : s_review.label.c_str());
                            }
                        }
                        break;
                }
            },
            result) != LV_RESULT_OK) {
        s_busy.store(false, std::memory_order_release);
        s_busy_kind.store(0, std::memory_order_relaxed);
        s_busy_generation.store(0, std::memory_order_relaxed);
        delete result;
    }
}

bool BeginRequest(RequestResult*& context) {
    bool expected = false;
    if (!s_busy.compare_exchange_strong(expected, true)) {
        const bool preempt_tasks =
            context->kind == RequestKind::Review &&
            s_busy_kind.load(std::memory_order_relaxed) ==
                static_cast<int>(RequestKind::Tasks);
        if (preempt_tasks) {
            // 用户已点进复习，后台任务刷新不应再挡路。
            s_busy.store(true, std::memory_order_release);
            s_busy_since_us.store(esp_timer_get_time(),
                                  std::memory_order_relaxed);
        }
        const int64_t since =
            s_busy_since_us.load(std::memory_order_relaxed);
        // 看门狗：请求卡死超过 5 秒后允许新的请求接管，
        // 避免网络异常时页面永久停在加载中。
        if (!preempt_tasks && since != 0 &&
            esp_timer_get_time() - since < 5LL * 1000 * 1000) {
            delete context;
            return false;
        }
        s_busy.store(true, std::memory_order_release);
    }
    s_busy_since_us.store(esp_timer_get_time(), std::memory_order_relaxed);
    context->session = CurrentSession();
    context->generation =
        s_request_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
    s_busy_kind.store(static_cast<int>(context->kind),
                      std::memory_order_relaxed);
    s_busy_generation.store(context->generation,
                            std::memory_order_relaxed);
    return true;
}

BaseType_t CreateWorkerTask(TaskFunction_t function, const char* name,
                            uint32_t stack_depth, void* arg) {
#if CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM
    BaseType_t result =
        xTaskCreateWithCaps(function, name, stack_depth, arg, 4, nullptr,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
    BaseType_t result =
        xTaskCreate(function, name, stack_depth, arg, 4, nullptr);
#endif
    if (result != pdPASS) {
        ESP_LOGE(TAG, "create %s failed: internal=%u psram=%u", name,
                 static_cast<unsigned>(
                     heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                 static_cast<unsigned>(
                     heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
    }
    return result;
}

void FinishWorkerTask() {
#if CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM
    vTaskDeleteWithCaps(nullptr);
#else
    vTaskDelete(nullptr);
#endif
}

// ---------- 任务列表缓存（SD 读取，后台任务 + lv_async_call 回 UI）----------

struct TasksCacheLoadArg {
    uint32_t session = 0;
};

struct TasksCacheLoadResult {
    uint32_t session = 0;
    EnglishTaskList tasks;
    std::time_t timestamp = 0;
    bool has_timestamp = false;
};

void OnTasksCacheLoaded(void* arg) {
    std::unique_ptr<TasksCacheLoadResult> result(
        static_cast<TasksCacheLoadResult*>(arg));
    if (!s_screen_active.load(std::memory_order_acquire) ||
        result->session != CurrentSession()) {
        return;
    }
    // 网络结果已经先到：保留新数据，不用旧缓存覆盖。
    if (s_cache_valid) {
        return;
    }
    if (result->tasks.empty()) {
        // 没有可用缓存：回到空列表占位，马上走网络。
        BuildTaskList();
        SetStatus(I18n::T("正在加载任务..."));
        StartTasksWorker();
        return;
    }
    const bool has_timestamp =
        result->has_timestamp && result->timestamp > 0;
    s_cached_tasks = std::move(result->tasks);
    s_cache_valid = true;
    // 兼容旧缓存：没有 #timestamp 时视为刚写入，不强制刷新。
    s_tasks_cache_at =
        has_timestamp ? result->timestamp : std::time(nullptr);
    s_tasks = s_cached_tasks;
    BuildTaskList();
    const bool cache_fresh =
        s_tasks_cache_at != 0 &&
        std::time(nullptr) - s_tasks_cache_at < kTasksCacheFreshSeconds;
    if (cache_fresh) {
        SetStatus(I18n::T("选择任务开始复习"));
    } else {
        SetStatus(I18n::T("正在刷新任务..."));
        StartTasksWorker();
    }
}

void TasksCacheLoadWorker(void* arg) {
    std::unique_ptr<TasksCacheLoadArg> job(
        static_cast<TasksCacheLoadArg*>(arg));
    auto* result = new TasksCacheLoadResult;
    result->session = job->session;
    {
        std::lock_guard<std::mutex> lock(s_tasks_cache_mutex);
        ParseTasksCacheFile(result->tasks, result->timestamp,
                            result->has_timestamp);
    }
    if (lv_async_call(OnTasksCacheLoaded, result) != LV_RESULT_OK) {
        delete result;
    }
    FinishWorkerTask();
}

void StartTasksCacheLoadWorker() {
    auto* arg = new TasksCacheLoadArg{CurrentSession()};
    if (CreateWorkerTask(TasksCacheLoadWorker, "eng_tasks_cache", 8192,
                         arg) == pdPASS) {
        return;
    }
    delete arg;
    // 起不了后台任务时退回：空列表占位 + 直接走网络，避免卡在占位页。
    BuildTaskList();
    SetStatus(I18n::T("正在加载任务..."));
    StartTasksWorker();
}

// ---------- 任务列表 / 复习内容网络请求 ----------

void StartTasksWorker() {
    auto* context = new RequestResult{};
    context->kind = RequestKind::Tasks;
    if (!BeginRequest(context)) {
        SetStatus(I18n::T("上一请求还在处理，请稍候"));
        return;
    }
    if (CreateWorkerTask(
            [](void* arg) {
                auto* result = static_cast<RequestResult*>(arg);
                result->tasks = EnglishClient::FetchTasks(result->error);
                PostRequestResult(result);
                FinishWorkerTask();
            },
            "english_tasks", 8192, context) != pdPASS) {
        s_busy.store(false, std::memory_order_release);
        s_busy_kind.store(0, std::memory_order_relaxed);
        s_busy_generation.store(0, std::memory_order_relaxed);
        delete context;
        SetStatus(I18n::T("加载任务失败"));
    }
}

bool StartReviewWorker(const std::string& task_id) {
    auto* context = new RequestResult{};
    context->kind = RequestKind::Review;
    context->task_id = task_id;
    if (!BeginRequest(context)) {
        SetStatus(I18n::T("上一请求还在处理，请稍候"));
        return false;
    }
    if (CreateWorkerTask(
            [](void* arg) {
                auto* result = static_cast<RequestResult*>(arg);
                result->review =
                    EnglishClient::FetchReview(result->task_id, result->error);
                PostRequestResult(result);
                FinishWorkerTask();
            },
            "english_review", 16384, context) != pdPASS) {
        s_busy.store(false, std::memory_order_release);
        s_busy_kind.store(0, std::memory_order_relaxed);
        s_busy_generation.store(0, std::memory_order_relaxed);
        delete context;
        SetStatus(I18n::T("加载复习内容失败"));
        return false;
    }
    return true;
}

// 复习内容加载看门狗：大任务 HTTP 超时 12s + 等全局闸门 5s，这里放到 20s。
void ArmReviewLoadTimeout(const std::string& task_id) {
    CancelReviewLoadTimeout();
    auto* loading_task_id = new std::string(task_id);
    s_review_load_timer = lv_timer_create(
        [](lv_timer_t* timer) {
            std::unique_ptr<std::string> task_id(
                static_cast<std::string*>(lv_timer_get_user_data(timer)));
            s_review_load_timer = nullptr;
            lv_timer_delete(timer);
            if (!s_busy.load(std::memory_order_relaxed) ||
                s_busy_kind.load(std::memory_order_relaxed) !=
                    static_cast<int>(RequestKind::Review) ||
                s_current_task_id != *task_id) {
                return;
            }
            ShowCenteredMessage(I18n::T("加载复习内容超时，请返回重试"), true);
            SetStatus(I18n::T("加载超时"));
            // 让迟到的复习结果失效，避免超时返回列表后又被旧结果拉回复习页。
            s_request_generation.fetch_add(1, std::memory_order_acq_rel);
            s_busy.store(false, std::memory_order_release);
            s_busy_kind.store(0, std::memory_order_relaxed);
            s_busy_generation.store(0, std::memory_order_relaxed);
        },
        20000, loading_task_id);
    if (s_review_load_timer != nullptr) {
        lv_timer_set_repeat_count(s_review_load_timer, 1);
    }
}

// ---------- 复习缓存（SD 读取，后台任务 + lv_async_call 回 UI）----------

struct ReviewCacheLoadArg {
    uint32_t session = 0;
    uint32_t open_generation = 0;
    std::string task_id;
};

struct ReviewCacheLoadResult {
    uint32_t session = 0;
    uint32_t open_generation = 0;
    std::string task_id;
    EnglishReview review;
    bool cache_fresh = false;
};

void OnReviewCacheLoaded(void* arg) {
    std::unique_ptr<ReviewCacheLoadResult> result(
        static_cast<ReviewCacheLoadResult*>(arg));
    if (!s_screen_active.load(std::memory_order_acquire) ||
        result->session != CurrentSession() ||
        result->open_generation !=
            s_task_open_generation.load(std::memory_order_relaxed) ||
        s_current_task_id != result->task_id) {
        return;
    }
    if (!result->review.entries.empty()) {
        CancelReviewLoadTimeout();
        s_review = std::move(result->review);
        s_current_task_id = result->task_id;
        s_current_index = 0;
        s_stage = 0;
        s_in_review = true;
        BuildReview();
        if (result->cache_fresh) {
            SetStatus(I18n::T("已恢复上次复习进度"));
        } else {
            SetStatus(I18n::T("已显示缓存，后台更新中"));
            StartReviewWorker(result->task_id);
        }
        return;
    }
    // 没有缓存：继续显示加载占位，转网络请求。
    SetStatus(I18n::T("正在加载复习内容..."));
    if (StartReviewWorker(result->task_id)) {
        ArmReviewLoadTimeout(result->task_id);
    } else {
        ShowCenteredMessage(I18n::T("加载复习内容失败，请返回重试"), true);
        SetStatus(I18n::T("加载失败"));
    }
}

void ReviewCacheLoadWorker(void* arg) {
    std::unique_ptr<ReviewCacheLoadArg> job(
        static_cast<ReviewCacheLoadArg*>(arg));
    auto* result = new ReviewCacheLoadResult;
    result->session = job->session;
    result->open_generation = job->open_generation;
    result->task_id = job->task_id;
    std::string cache_error;
    result->review =
        EnglishClient::LoadCachedReview(job->task_id, cache_error);
    result->cache_fresh = EnglishClient::IsReviewCacheFresh(
        job->task_id, static_cast<int>(kTasksCacheFreshSeconds));
    if (lv_async_call(OnReviewCacheLoaded, result) != LV_RESULT_OK) {
        delete result;
    }
    FinishWorkerTask();
}

void StartReviewCacheLoadWorker(const std::string& task_id) {
    auto* arg = new ReviewCacheLoadArg{
        CurrentSession(),
        s_task_open_generation.load(std::memory_order_relaxed), task_id};
    if (CreateWorkerTask(ReviewCacheLoadWorker, "eng_reviewcache", 8192,
                         arg) == pdPASS) {
        return;
    }
    delete arg;
    // 后台任务起不来时直接走网络（仍在 worker 里请求，不阻塞 LVGL）。
    if (StartReviewWorker(task_id)) {
        ArmReviewLoadTimeout(task_id);
    } else {
        ShowCenteredMessage(I18n::T("加载复习内容失败，请返回重试"), true);
        SetStatus(I18n::T("加载失败"));
    }
}

// ---------- 结果提交队列 ----------

struct PendingSubmit {
    std::string task_id;
    std::string word_id;
    std::string result;
};
// 提交串行化：上一题的 POST 还没回来时，新结果排队而不是丢弃
// （之前 busy 直接 return，UI 仍显示"已保存"，一行记录就没了）。
std::deque<PendingSubmit> s_pending_submits;
constexpr size_t kMaxPendingSubmits = 8;
// 5xx/网络错误：最多尝试 4 次，退避 1s/2s/4s；4xx 不重试直接丢弃。
constexpr int kSubmitMaxAttempts = 4;
constexpr uint32_t kSubmitRetryBaseMs = 1000;
constexpr uint32_t kSubmitRetryMaxMs = 4000;

struct SubmitJob {
    uint32_t session = 0;
    PendingSubmit submit;
};

struct SubmitFinished {
    uint32_t session = 0;
    bool ok = false;
    std::string message;
};

// 离页/换页时清空队列并交还 busy，旧 worker 的结果会被 session 过滤掉。
void ResetSubmitState() {
    s_pending_submits.clear();
    s_submit_busy.store(false, std::memory_order_release);
}

// 分片等待：unload/切 session 后 100ms 内退出重试，不会继续提交。
bool WaitForSubmitSession(uint32_t session, uint32_t delay_ms) {
    uint32_t elapsed = 0;
    while (elapsed < delay_ms) {
        if (!s_screen_active.load(std::memory_order_acquire) ||
            CurrentSession() != session) {
            return false;
        }
        const uint32_t step = std::min<uint32_t>(100, delay_ms - elapsed);
        vTaskDelay(pdMS_TO_TICKS(step));
        elapsed += step;
    }
    return s_screen_active.load(std::memory_order_acquire) &&
           CurrentSession() == session;
}

void DrainSubmitQueue();
void LaunchSubmitWorker(const PendingSubmit& submit, uint32_t session);

void OnSubmitFinished(void* arg) {
    std::unique_ptr<SubmitFinished> done(
        static_cast<SubmitFinished*>(arg));
    if (!s_screen_active.load(std::memory_order_acquire) ||
        done->session != CurrentSession()) {
        // 已离页/换页：不写新页面状态栏，也不动新页面的提交状态。
        return;
    }
    s_submit_busy.store(false, std::memory_order_release);
    if (done->ok) {
        SetStatus(I18n::T("结果已保存"));
    } else {
        SetStatus(done->message.c_str());
    }
    DrainSubmitQueue();
}

void DrainSubmitQueue() {
    if (s_submit_busy.load(std::memory_order_acquire)) {
        return;
    }
    if (!s_screen_active.load(std::memory_order_acquire)) {
        return;
    }
    if (s_pending_submits.empty()) {
        return;
    }
    PendingSubmit next = std::move(s_pending_submits.front());
    s_pending_submits.pop_front();
    s_submit_busy.store(true, std::memory_order_release);
    LaunchSubmitWorker(next, CurrentSession());
}

void LaunchSubmitWorker(const PendingSubmit& submit, uint32_t session) {
    auto* job = new SubmitJob{session, submit};
    const BaseType_t created = CreateWorkerTask(
        [](void* arg) {
            std::unique_ptr<SubmitJob> job(static_cast<SubmitJob*>(arg));
            const uint32_t session = job->session;
            std::string error;
            bool ok = false;
            for (int attempt = 1; attempt <= kSubmitMaxAttempts; ++attempt) {
                if (!s_screen_active.load(std::memory_order_acquire) ||
                    CurrentSession() != session) {
                    // 已离页：不再提交，也不再写 UI。
                    FinishWorkerTask();
                    return;
                }
                int http_status = 0;
                const EnglishSubmitOutcome outcome =
                    EnglishClient::SubmitResult(
                        job->submit.task_id, job->submit.word_id,
                        job->submit.result, error, &http_status);
                if (outcome == EnglishSubmitOutcome::kOk) {
                    ok = true;
                    break;
                }
                ESP_LOGW(TAG,
                         "submit failed: attempt=%d/%d status=%d outcome=%d: %s",
                         attempt, kSubmitMaxAttempts, http_status,
                         static_cast<int>(outcome), error.c_str());
                if (outcome == EnglishSubmitOutcome::kClientError) {
                    // 4xx：请求本身被拒绝，重试无意义，丢弃并提示。
                    break;
                }
                if (attempt >= kSubmitMaxAttempts) {
                    // 重试耗尽：丢弃队首并提示，避免队列永久卡死。
                    break;
                }
                uint32_t delay = kSubmitRetryBaseMs << (attempt - 1);
                if (delay > kSubmitRetryMaxMs) {
                    delay = kSubmitRetryMaxMs;
                }
                if (!WaitForSubmitSession(session, delay)) {
                    FinishWorkerTask();
                    return;
                }
            }
            if (!s_screen_active.load(std::memory_order_acquire) ||
                CurrentSession() != session) {
                FinishWorkerTask();
                return;
            }
            auto* done = new SubmitFinished;
            done->session = session;
            done->ok = ok;
            if (!ok) {
                if (error.empty()) {
                    done->message = I18n::T("保存结果失败");
                } else {
                    done->message = error;
                }
            }
            if (lv_async_call(OnSubmitFinished, done) != LV_RESULT_OK) {
                delete done;
            }
            FinishWorkerTask();
        },
        "english_result", 8192, job);
    if (created != pdPASS) {
        delete job;
        s_submit_busy.store(false, std::memory_order_release);
        SetStatus(I18n::T("保存结果失败"));
    }
}

void StartSubmitWorker(const std::string& result) {
    if (!s_screen_active.load(std::memory_order_acquire) ||
        s_current_task_id.empty() ||
        s_current_index >= s_review.entries.size()) {
        return;
    }
    const EnglishEntry& entry = s_review.entries[s_current_index];
    if (!entry.word_id_from_server) {
        ESP_LOGW(TAG, "skip result submit: entry has no server word_id");
        return;
    }
    if (s_submit_busy.load(std::memory_order_acquire) &&
        s_pending_submits.size() >= kMaxPendingSubmits) {
        // 队列满时保留已排队的答案，明确告知本题结果没有保存，
        // 而不是像以前那样静默 pop_front 丢掉最早的一条。
        ESP_LOGW(TAG, "submit queue full, drop newest (%s/%s)",
                 s_current_task_id.c_str(), entry.word_id.c_str());
        SetStatus(I18n::T("保存队列已满，本题结果未保存"));
        return;
    }
    PendingSubmit submit{s_current_task_id, entry.word_id, result};
    const bool start_now = !s_submit_busy.load(std::memory_order_acquire) &&
                           s_pending_submits.empty();
    s_pending_submits.push_back(std::move(submit));
    if (start_now) {
        SetStatus(I18n::T("正在保存结果..."));
    }
    DrainSubmitQueue();
}

void OnTaskClicked(lv_event_t* event) {
    const auto index = static_cast<size_t>(reinterpret_cast<uintptr_t>(
        lv_event_get_user_data(event)));
    if (index >= s_tasks.size()) {
        return;
    }
    const std::string task_id = s_tasks[index].id;
    // 新的一次任务打开：让上一次还没回来的缓存读取结果失效。
    s_task_open_generation.fetch_add(1, std::memory_order_acq_rel);
    CancelReviewLoadTimeout();
    if (s_tasks[index].phrase_count <= 0) {
        ShowCenteredMessage(I18n::T("暂无复习短句"), true);
        SetStatus(I18n::T("暂无复习短句"));
        return;
    }
    if (RestoreReviewProgress(task_id)) {
        BuildReview();
        SetStatus(I18n::T("已恢复上次复习进度"));
        return;
    }
    // 不再在 LVGL 线程同步读 SD：先显示加载占位，缓存放后台读，
    // 读完由 OnReviewCacheLoaded 决定直接显示缓存还是继续走网络。
    s_review = EnglishReview{};
    s_current_task_id = task_id;
    s_current_index = 0;
    s_stage = 0;
    // 加载期间按“复习中”处理：返回键回任务列表（不是直接退出英语页）。
    s_in_review = true;
    ShowCenteredMessage(I18n::T("正在加载复习内容..."), false, true);
    SetStatus(I18n::T("正在加载复习内容..."));
    StartReviewCacheLoadWorker(task_id);
}

void OnCardClicked(lv_event_t* /*event*/) {
    s_stage = (s_stage + 1) % 3;
    UpdateCard();
}

void StartPronunciation(const std::string& url) {
    std::string error;
    if (!PodcastPlayer::Start(url, error)) {
        SetStatus(error.c_str());
    }
}

// 手动点“发音”和自动发音共用：按当前短句算出去哪儿取音频。
std::string PronunciationUrlForEntry(const EnglishEntry& entry) {
    const std::string& source =
        !entry.phrase.empty() ? entry.phrase : entry.term;
    if (!entry.audio_url.empty()) {
        return entry.audio_url;
    }
    return BuildFallbackAudioUrl(source);
}

// 起播一条短句的读音；失败把原因写进 error。
bool StartPronunciationEntry(const EnglishEntry& entry, std::string& error) {
    const std::string url = PronunciationUrlForEntry(entry);
    if (url.empty()) {
        error = I18n::T("暂无发音音频");
        return false;
    }
    s_pronounce_generation.fetch_add(1, std::memory_order_acq_rel);
    s_pronounce_retried.store(false, std::memory_order_release);
    s_pronounce_url = url;
    PodcastPlayer::SetEventCallback(OnPronouncePlayerEvent, nullptr);
    if (PodcastPlayer::Start(url, error)) {
        return true;
    }
    if (error.empty()) {
        error = I18n::T("发音启动失败");
    }
    return false;
}

void AutoPronounceRetryTick(lv_timer_t* timer) {
    s_auto_pronounce_timer = nullptr;
    lv_timer_delete(timer);
    StartAutoPronounceAttempt();
}

// 立刻尝试一次；失败隔 kAutoPronounceRetryMs 再试，最多 kAutoPronounceMaxAttempts 次。
void StartAutoPronounceAttempt() {
    if (!s_screen_active.load(std::memory_order_acquire) || !s_in_review ||
        s_current_index >= s_review.entries.size()) {
        ESP_LOGW(TAG, "auto pronounce skipped: active=%d in_review=%d idx=%u",
                 static_cast<int>(s_screen_active.load(std::memory_order_acquire)),
                 static_cast<int>(s_in_review),
                 static_cast<unsigned>(s_current_index));
        return;
    }
    const EnglishEntry& entry = s_review.entries[s_current_index];
    std::string error;
    if (StartPronunciationEntry(entry, error)) {
        ESP_LOGI(TAG, "auto pronounce: %s",
                 (!entry.phrase.empty() ? entry.phrase : entry.term).c_str());
        s_auto_pronounce_attempt = 0;
        return;
    }
    ++s_auto_pronounce_attempt;
    ESP_LOGW(TAG, "auto pronounce failed (%d/%d): %s", s_auto_pronounce_attempt,
             kAutoPronounceMaxAttempts, error.c_str());
    if (s_auto_pronounce_attempt >= kAutoPronounceMaxAttempts) {
        s_auto_pronounce_attempt = 0;
        // 用异步状态栏：调用方（进页的 BuildReview）随后还会写自己的状态文本。
        PostSetStatus(error.c_str());
        return;
    }
    CancelAutoPronounce();
    s_auto_pronounce_timer = lv_timer_create(
        AutoPronounceRetryTick, kAutoPronounceRetryMs, nullptr);
}

void StartAutoPronounce() {
    CancelAutoPronounce();
    s_auto_pronounce_attempt = 0;
    StartAutoPronounceAttempt();
}

void OnPronouncePlayerEvent(PodcastPlayerEvent event, const char* /*detail*/,
                            void* /*ctx*/) {
    if (event != PodcastPlayerEvent::Error) {
        return;
    }
    auto* generation = new uint32_t(
        s_pronounce_generation.load(std::memory_order_acquire));
    if (lv_async_call(
            [](void* data) {
                std::unique_ptr<uint32_t> failed_generation(
                    static_cast<uint32_t*>(data));
                if (!s_screen_active.load(std::memory_order_acquire) ||
                    *failed_generation !=
                        s_pronounce_generation.load(
                            std::memory_order_acquire)) {
                    return;
                }
                // 播放器偶发被上一条音频的 stop 卡住时自动重试一次。
                if (!s_pronounce_retried.exchange(true)) {
                    PodcastPlayer::Stop();
                    StartPronunciation(s_pronounce_url);
                } else {
                    SetStatus(I18n::T("发音加载失败，请再点一次"));
                }
            },
            generation) != LV_RESULT_OK) {
        delete generation;
    }
}

void OnPronounceClicked(lv_event_t* /*event*/) {
    if (s_current_index >= s_review.entries.size()) {
        return;
    }
    CancelAutoPronounce();
    std::string error;
    if (!StartPronunciationEntry(s_review.entries[s_current_index], error)) {
        SetStatus(error.c_str());
    }
}

void OnChoiceClicked(lv_event_t* event) {
    if (s_choice_locked || s_current_index >= s_review.entries.size()) {
        return;
    }
    const EnglishEntry& entry = s_review.entries[s_current_index];
    if (s_choice_correct < 0 || s_choice_correct >= 4 ||
        s_choice_correct >= static_cast<int>(entry.options.size())) {
        return;
    }
    const int selected = static_cast<int>(reinterpret_cast<uintptr_t>(
        lv_event_get_user_data(event)));
    if (selected < 0 || selected >= static_cast<int>(entry.options.size())) {
        return;
    }

    s_choice_locked = true;
    const bool was_last = s_current_index + 1 >= s_review.entries.size();
    lv_obj_t* selected_button =
        static_cast<lv_obj_t*>(lv_event_get_target(event));
    lv_obj_t* correct_button =
        s_choice_correct < 4 ? s_choice_buttons[s_choice_correct] : nullptr;
    CancelAutoPronounce();
    s_pronounce_generation.fetch_add(1, std::memory_order_acq_rel);
    s_pronounce_url.clear();
    PodcastPlayer::SetEventCallback(nullptr, nullptr);
    PodcastPlayer::Stop();
    Application::GetInstance().PlaySound(
        selected == s_choice_correct ? Lang::Sounds::OGG_SUCCESS
                                     : Lang::Sounds::OGG_EXCLAMATION);
    if (selected == s_choice_correct) {
        lv_obj_set_style_bg_color(selected_button,
                                  lv_color_hex(kColorSuccess), LV_PART_MAIN);
        StartSubmitWorker("remembered");
    } else {
        lv_obj_set_style_bg_color(selected_button,
                                  lv_color_hex(kColorDanger), LV_PART_MAIN);
        if (correct_button != nullptr) {
            lv_obj_set_style_bg_color(correct_button,
                                      lv_color_hex(kColorSuccess),
                                      LV_PART_MAIN);
        }
        StartSubmitWorker("forgotten");
    }
    (void)was_last;
    s_choice_feedback_timer = lv_timer_create(
        [](lv_timer_t* timer) {
            s_choice_feedback_timer = nullptr;
            lv_timer_delete(timer);
            AdvanceAfterChoiceFeedback();
        },
        kChoiceFeedbackMs, nullptr);
    if (s_choice_feedback_timer == nullptr) {
        // 定时器创建失败也要推进，不能让锁把这一题卡死。
        AdvanceAfterChoiceFeedback();
    } else {
        lv_timer_set_repeat_count(s_choice_feedback_timer, 1);
    }
}

void OnBackToListClicked(lv_event_t* /*event*/) {
    CancelChoiceFeedback();
    CancelReviewLoadTimeout();
    // 离开复习：让还在后台读缓存 / 拉复习内容的旧结果失效。
    s_task_open_generation.fetch_add(1, std::memory_order_acq_rel);
    if (s_busy_kind.load(std::memory_order_relaxed) ==
        static_cast<int>(RequestKind::Review)) {
        s_request_generation.fetch_add(1, std::memory_order_acq_rel);
    }
    s_pronounce_generation.fetch_add(1, std::memory_order_acq_rel);
    s_pronounce_url.clear();
    PodcastPlayer::SetEventCallback(nullptr, nullptr);
    PodcastPlayer::Stop();
    SaveReviewProgress();
    s_review = EnglishReview{};
    s_current_task_id.clear();
    s_current_index = 0;
    s_stage = 0;
    BuildTaskList();
    SetStatus(s_tasks.empty() ? I18n::T("还未收到任务")
                              : I18n::T("选择任务开始复习"));
}

// 翻卡模式的「已经掌握 / 还需努力」：提交后必须推进到下一题。
// 与选择题共用 s_choice_locked 防连点 + 650ms 反馈定时器，到期统一走
// AdvanceAfterChoiceFeedback()；期间返回列表 / 退出会取消定时器。
void OnFlipChoiceClicked(const char* result) {
    if (!s_in_review || s_choice_locked ||
        s_current_index >= s_review.entries.size()) {
        return;
    }
    s_choice_locked = true;
    StartSubmitWorker(result);
    s_choice_feedback_timer = lv_timer_create(
        [](lv_timer_t* timer) {
            s_choice_feedback_timer = nullptr;
            lv_timer_delete(timer);
            AdvanceAfterChoiceFeedback();
        },
        kChoiceFeedbackMs, nullptr);
    if (s_choice_feedback_timer == nullptr) {
        // 定时器创建失败也要推进，不能把翻卡锁死。
        AdvanceAfterChoiceFeedback();
    } else {
        lv_timer_set_repeat_count(s_choice_feedback_timer, 1);
    }
}

void OnRememberedClicked(lv_event_t* /*event*/) {
    OnFlipChoiceClicked("remembered");
}

void OnForgottenClicked(lv_event_t* /*event*/) {
    OnFlipChoiceClicked("forgotten");
}

void ReturnHome() {
    CancelReviewLoadTimeout();
    ResetSubmitState();
    s_task_open_generation.fetch_add(1, std::memory_order_acq_rel);
    s_session.fetch_add(1, std::memory_order_acq_rel);
    s_request_generation.fetch_add(1, std::memory_order_acq_rel);
    s_screen_active.store(false, std::memory_order_release);

    lv_obj_t* old_screen = lv_screen_active();
    lv_obj_t* target = s_return_screen;
    s_return_screen = nullptr;
    if (target == nullptr || target == old_screen) {
        target = HomeScreen::Create();
    }
    lv_screen_load(target);
    if (target == ChatScreen::CurrentScreen()) {
        lv_timer_create(
            [](lv_timer_t* timer) {
                lv_timer_delete(timer);
                lv_timer_create(
                    [](lv_timer_t* retry_timer) {
                        lv_timer_delete(retry_timer);
                        ChatScreen::ResumeAfterTemporaryLeave();
                    },
                    300, nullptr);
            },
            1200, nullptr);
    }
    if (old_screen != nullptr && old_screen != target) {
        lv_obj_delete_async(old_screen);
    }
}

// 复习中先回任务列表，列表页再点才离开英语页。
void HandleBack() {
    // 反馈定时器到期前就返回：取消定时器，避免它在新列表页上推进/重建内容。
    CancelChoiceFeedback();
    CancelReviewLoadTimeout();
    if (s_in_review) {
        // 正在加载/复习：让还没回来的缓存/网络结果失效，返回任务列表。
        s_task_open_generation.fetch_add(1, std::memory_order_acq_rel);
        if (s_busy_kind.load(std::memory_order_relaxed) ==
            static_cast<int>(RequestKind::Review)) {
            s_request_generation.fetch_add(1, std::memory_order_acq_rel);
        }
        SaveReviewProgress();
        s_review = EnglishReview{};
        s_current_task_id.clear();
        s_current_index = 0;
        s_stage = 0;
        BuildTaskList();
        SetStatus(I18n::T("选择任务开始复习"));
        return;
    }
    ReturnHome();
}

void OnBackClicked(lv_event_t* /*event*/) {
    HandleBack();
}

void OnSwipeBack() {
    HandleBack();
}

void OnScreenUnloaded(lv_event_t* event) {
    lv_obj_t* target = static_cast<lv_obj_t*>(lv_event_get_target(event));
    if (target != s_bound_screen) {
        return;
    }
    CancelChoiceFeedback();
    CancelAutoPronounce();
    CancelReviewLoadTimeout();
    // 离页即停止提交：清空排队结果并交还 busy，旧 worker 由 session 过滤。
    ResetSubmitState();
    s_task_open_generation.fetch_add(1, std::memory_order_acq_rel);
    s_bound_screen = nullptr;
    s_pronounce_generation.fetch_add(1, std::memory_order_acq_rel);
    s_pronounce_url.clear();
    PodcastPlayer::SetEventCallback(nullptr, nullptr);
    PodcastPlayer::Stop();
    s_session.fetch_add(1, std::memory_order_acq_rel);
    s_request_generation.fetch_add(1, std::memory_order_acq_rel);
    s_screen_active.store(false, std::memory_order_release);
    s_busy.store(false, std::memory_order_release);
    s_tasks.clear();
    s_review = EnglishReview{};
    s_current_task_id.clear();
    s_current_index = 0;
    s_stage = 0;
    s_in_review = false;
    s_choice_locked = false;
    s_ui = EnglishUi{};
}

void BuildHeader(lv_obj_t* screen) {
    lv_obj_t* back = lv_button_create(screen);
    lv_obj_remove_style_all(back);
    lv_obj_set_size(back, 64, 64);
    lv_obj_set_pos(back, 20, 18);
    lv_obj_set_style_bg_opa(back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_bg_color(back, lv_color_hex(0xFFFFFF),
                              LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(back, LV_OPA_20, LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_set_style_radius(back, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_shadow_width(back, 0, LV_PART_MAIN);
    screen_swipe_back_ignore(back, true);
    lv_obj_add_event_cb(back, OnBackClicked, LV_EVENT_CLICKED, nullptr);
    lv_obj_t* back_icon = lv_image_create(back);
    lv_image_set_src(back_icon, "A:ic_app_back.spng");
    lv_obj_remove_flag(back_icon, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_center(back_icon);

    lv_obj_t* title = lv_label_create(screen);
    lv_label_set_text(title, I18n::T("一丢英语"));
    lv_obj_set_style_text_font(title, &font_puhui_30_4, LV_PART_MAIN);
    lv_obj_set_style_text_color(title, lv_color_hex(kColorText),
                                LV_PART_MAIN);
    // 统一：标题左对齐，与返回键垂直居中
    lv_obj_set_pos(title, 100, 32);
    screen_make_input_passive(title);
}

}  // namespace

lv_obj_t* EnglishScreen::Create(lv_obj_t* return_screen) {
    lv_obj_t* screen = lv_obj_create(nullptr);
    lv_obj_set_size(screen, kPanelSize, kPanelSize);
    lv_obj_set_style_bg_color(screen, lv_color_hex(kColorBg),
                              LV_PART_MAIN);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_pad_all(screen, 0, LV_PART_MAIN);
    lv_obj_set_style_border_width(screen, 0, LV_PART_MAIN);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);

    s_ui = EnglishUi{};
    s_ui.screen = screen;
    s_return_screen = return_screen;
    s_tasks.clear();
    s_review = EnglishReview{};
    s_current_task_id.clear();
    s_current_index = 0;
    s_stage = 0;
    s_in_review = false;
    s_choice_locked = false;

    BuildHeader(screen);

    s_ui.content = lv_obj_create(screen);
    lv_obj_set_pos(s_ui.content, kContentX, kContentY);
    lv_obj_set_size(s_ui.content, kContentWidth, kContentHeight);
    lv_obj_set_style_bg_color(s_ui.content,
                              lv_color_hex(kColorPanel), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_ui.content, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(s_ui.content, 22, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_ui.content, 0, LV_PART_MAIN);

    s_ui.status = lv_label_create(screen);
    lv_label_set_text(s_ui.status, I18n::T("正在加载任务..."));
    lv_obj_set_width(s_ui.status, 320);
    lv_label_set_long_mode(s_ui.status, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(s_ui.status, &font_puhui_20_4,
                               LV_PART_MAIN);
    lv_obj_set_style_text_color(s_ui.status, lv_color_hex(kColorSubtle),
                                LV_PART_MAIN);
    lv_obj_set_style_text_align(s_ui.status, LV_TEXT_ALIGN_RIGHT,
                                LV_PART_MAIN);
    lv_obj_align(s_ui.status, LV_ALIGN_TOP_RIGHT, -24, 38);
    screen_make_input_passive(s_ui.status);

    s_bound_screen = screen;
    lv_obj_add_event_cb(screen, OnScreenUnloaded,
                        LV_EVENT_SCREEN_UNLOADED, nullptr);
    screen_attach_swipe_back(screen, OnSwipeBack);
    return screen;
}

void EnglishScreen::LifecycleCallback(screen_lifecycle_event_t event) {
    if (event == SCREEN_LIFECYCLE_LOAD) {
        ESP_LOGI(TAG, "load: english_screen");
        Application::GetInstance().SetVoiceUiDesired(false);
        // 先换 session 再置 active，避免旧页面的 worker 看到 active=true
        // 却还读到旧 session 而继续提交。
        s_session.fetch_add(1, std::memory_order_acq_rel);
        s_request_generation.fetch_add(1, std::memory_order_acq_rel);
        s_busy.store(false, std::memory_order_release);
        s_busy_kind.store(0, std::memory_order_relaxed);
        s_busy_generation.store(0, std::memory_order_relaxed);
        s_busy_since_us.store(0, std::memory_order_relaxed);
        CancelReviewLoadTimeout();
        s_task_open_generation.fetch_add(1, std::memory_order_acq_rel);
        ResetSubmitState();
        s_tasks.clear();
        s_review = EnglishReview{};
        s_current_task_id.clear();
        s_current_index = 0;
        s_stage = 0;
        s_in_review = false;
        s_screen_active.store(true, std::memory_order_release);
        if (s_cache_valid) {
            // 进程内已有缓存：直接渲染，不碰 SD。
            s_tasks = s_cached_tasks;
            BuildTaskList();
            const bool cache_fresh =
                s_tasks_cache_at != 0 &&
                std::time(nullptr) - s_tasks_cache_at <
                    kTasksCacheFreshSeconds;
            SetStatus(cache_fresh ? I18n::T("选择任务开始复习")
                                  : I18n::T("正在刷新任务..."));
            if (!cache_fresh) {
                StartTasksWorker();
            }
        } else {
            // 冷启动：先画占位，SD 缓存放后台读，不阻塞首帧。
            ShowCenteredMessage(I18n::T("正在加载任务..."), false, true);
            SetStatus(I18n::T("正在加载任务..."));
            StartTasksCacheLoadWorker();
        }
    } else {
        ESP_LOGI(TAG, "unload: english_screen");
        CancelChoiceFeedback();
        CancelAutoPronounce();
        CancelReviewLoadTimeout();
        ResetSubmitState();
        s_task_open_generation.fetch_add(1, std::memory_order_acq_rel);
        s_pronounce_generation.fetch_add(1, std::memory_order_acq_rel);
        s_pronounce_url.clear();
        PodcastPlayer::SetEventCallback(nullptr, nullptr);
        PodcastPlayer::Stop();
        s_session.fetch_add(1, std::memory_order_acq_rel);
        s_request_generation.fetch_add(1, std::memory_order_acq_rel);
        s_screen_active.store(false, std::memory_order_release);
    }
}
