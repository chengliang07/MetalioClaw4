#include "alarm_service.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include <driver/gpio.h>
#include <esp_log.h>
#include <esp_netif_sntp.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "application.h"
#include "assets/lang_config.h"
#include "boards/common/board.h"
#include "display/display.h"
#include "settings.h"

#define TAG "Alarm"

namespace {
constexpr int kMaxAlarms = 8;
constexpr int64_t kValidEpoch = 1700000000LL;  // 2023-11 之后才认为时间有效
constexpr gpio_num_t kVibrateGpio = GPIO_NUM_22;
constexpr int kVibrateMs = 1200;

// 震动：直接用 GPIO 拉高，独立任务里做，避免阻塞调用方
void VibrateTask(void* /*arg*/) {
    gpio_config_t cfg = {};
    cfg.pin_bit_mask = 1ULL << kVibrateGpio;
    cfg.mode = GPIO_MODE_OUTPUT;
    cfg.pull_up_en = GPIO_PULLUP_DISABLE;
    cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    cfg.intr_type = GPIO_INTR_DISABLE;
    gpio_config(&cfg);
    gpio_set_level(kVibrateGpio, 1);
    vTaskDelay(pdMS_TO_TICKS(kVibrateMs));
    gpio_set_level(kVibrateGpio, 0);
    vTaskDelete(nullptr);
}

// 固定东八区，用纯算术换算，不依赖 newlib 的时区实现
// （localtime_r/mktime 在真机上偶发崩溃，且我们不需要其它时区）。
constexpr int64_t kTzOffsetSec = 8 * 3600;

int64_t FloorDiv(int64_t a, int64_t b) {
    int64_t q = a / b;
    if ((a % b != 0) && ((a < 0) != (b < 0))) {
        --q;
    }
    return q;
}

void HmFromEpoch(int64_t epoch, int* hour, int* minute) {
    int64_t local = epoch + kTzOffsetSec;
    int64_t sec_in_day = local - FloorDiv(local, 86400) * 86400;
    if (hour != nullptr) {
        *hour = static_cast<int>(sec_in_day / 3600);
    }
    if (minute != nullptr) {
        *minute = static_cast<int>((sec_in_day % 3600) / 60);
    }
}

std::string FormatClock(int64_t epoch) {
    int hour = 0;
    int minute = 0;
    HmFromEpoch(epoch, &hour, &minute);
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%02d:%02d", hour, minute);
    return std::string(buf);
}
}  // namespace


namespace {
// esp_timer 的任务栈很小（约 3.5KB），而播报要解码 OGG 并驱动声卡，
// 直接在定时器回调里做会栈溢出崩溃。这里把"到点动作"丢到独立的 8KB 任务里。
struct FireCtx {
    std::string label;
};

void AlarmFireTask(void* arg) {
    auto* ctx = static_cast<FireCtx*>(arg);
    if (ctx != nullptr) {
        AlarmService::FireNow(ctx->label);
        delete ctx;
    }
    vTaskDelete(nullptr);
}
}  // namespace


// ---- 跨页面 UI：提醒卡片 + "已设闹钟"小图标 ----
// 必须画在 lv_layer_top 上：任何页面都能看到，不依赖当前页是否有通知栏。
// 所有 LVGL 操作都通过 lv_async_call 回到 LVGL 线程执行。
#include <font_awesome.h>
#include <lvgl.h>

LV_FONT_DECLARE(font_awesome_20_4);
LV_FONT_DECLARE(font_awesome_30_4);
LV_FONT_DECLARE(font_puhui_20_4);
LV_FONT_DECLARE(font_puhui_30_4);

namespace {
lv_obj_t* s_alarm_overlay = nullptr;  // 半透明遮罩
lv_obj_t* s_alarm_card = nullptr;
lv_timer_t* s_alarm_card_timer = nullptr;
lv_obj_t* s_alarm_indicator = nullptr;  // 数字
lv_obj_t* s_alarm_icon = nullptr;       // 闹钟图标

void HideCardNow();

void HideCardNow() {
    if (s_alarm_card_timer != nullptr) {
        lv_timer_delete(s_alarm_card_timer);
        s_alarm_card_timer = nullptr;
    }
    if (s_alarm_card != nullptr) {
        lv_obj_delete(s_alarm_card);
        s_alarm_card = nullptr;
    }
    if (s_alarm_overlay != nullptr) {
        lv_obj_delete(s_alarm_overlay);
        s_alarm_overlay = nullptr;
    }
}

void OnCardClicked(lv_event_t* /*e*/) {
    // 点一下就关掉，不用等 15 秒
    HideCardNow();
}

void CardDeleteTimer(lv_timer_t* timer) {
    s_alarm_card_timer = nullptr;
    HideCardNow();
    lv_timer_delete(timer);
}

void ShowCardAsync(void* arg) {
    auto* text = static_cast<std::string*>(arg);
    if (text == nullptr) {
        return;
    }
    HideCardNow();
    lv_obj_t* top = lv_layer_top();
    if (top == nullptr) {
        delete text;
        return;
    }

    // 1) 半透明遮罩：先压暗整屏，让提醒有"弹出来"的层次
    lv_obj_t* overlay = lv_obj_create(top);
    lv_obj_remove_style_all(overlay);
    lv_obj_set_size(overlay, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(overlay, lv_color_hex(0x000000), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(overlay, LV_OPA_50, LV_PART_MAIN);
    lv_obj_add_flag(overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(overlay, OnCardClicked, LV_EVENT_CLICKED, nullptr);
    lv_obj_clear_flag(overlay, LV_OBJ_FLAG_SCROLLABLE);

    // 2) 白色圆角卡片，竖向排布
    lv_obj_t* card = lv_obj_create(overlay);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(card, 560, LV_SIZE_CONTENT);
    lv_obj_center(card);
    lv_obj_set_style_bg_color(card, lv_color_hex(0xFFFFFF), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(card, 36, LV_PART_MAIN);
    lv_obj_set_style_border_width(card, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(card, 32, LV_PART_MAIN);
    lv_obj_set_style_pad_row(card, 18, LV_PART_MAIN);
    lv_obj_set_style_shadow_width(card, 40, LV_PART_MAIN);
    lv_obj_set_style_shadow_color(card, lv_color_hex(0x000000), LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(card, LV_OPA_30, LV_PART_MAIN);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(card, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(card, OnCardClicked, LV_EVENT_CLICKED, nullptr);

    // 3) 橙色圆形图标
    lv_obj_t* badge = lv_obj_create(card);
    lv_obj_remove_flag(badge, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(badge, 96, 96);
    lv_obj_set_style_radius(badge, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(badge, lv_color_hex(0xF59E0B), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(badge, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(badge, 0, LV_PART_MAIN);
    lv_obj_t* icon = lv_label_create(badge);
    lv_label_set_text(icon, FONT_AWESOME_ALARM_CLOCK);
    lv_obj_set_style_text_font(icon, &font_awesome_30_4, LV_PART_MAIN);
    lv_obj_set_style_text_color(icon, lv_color_hex(0xFFFFFF), LV_PART_MAIN);
    lv_obj_center(icon);

    // 4) 标题：闹钟提醒 + 当前时间
    int hour = 0;
    int minute = 0;
    HmFromEpoch(static_cast<int64_t>(time(nullptr)), &hour, &minute);
    char title_buf[32];
    std::snprintf(title_buf, sizeof(title_buf), "闹钟提醒  %02d:%02d", hour, minute);
    lv_obj_t* title = lv_label_create(card);
    lv_label_set_text(title, title_buf);
    lv_obj_set_style_text_font(title, &font_puhui_20_4, LV_PART_MAIN);
    lv_obj_set_style_text_color(title, lv_color_hex(0x6B7280), LV_PART_MAIN);

    // 5) 内容
    lv_obj_t* msg = lv_label_create(card);
    lv_label_set_text(msg, text->c_str());
    lv_obj_set_width(msg, 480);
    lv_label_set_long_mode(msg, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(msg, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_set_style_text_font(msg, &font_puhui_30_4, LV_PART_MAIN);
    lv_obj_set_style_text_color(msg, lv_color_hex(0x111827), LV_PART_MAIN);

    // 6) 操作提示
    lv_obj_t* hint = lv_label_create(card);
    lv_label_set_text(hint, "轻点关闭");
    lv_obj_set_style_text_font(hint, &font_puhui_20_4, LV_PART_MAIN);
    lv_obj_set_style_text_color(hint, lv_color_hex(0x9CA3AF), LV_PART_MAIN);

    s_alarm_overlay = overlay;
    s_alarm_card = card;
    s_alarm_card_timer = lv_timer_create(CardDeleteTimer, 15000, nullptr);
    lv_timer_set_repeat_count(s_alarm_card_timer, 1);
    delete text;
}

void UpdateIndicatorAsync(void* arg) {
    const int count = static_cast<int>(reinterpret_cast<intptr_t>(arg));
    lv_obj_t* top = lv_layer_top();
    if (top == nullptr) {
        return;
    }
    if (count <= 0) {
        if (s_alarm_icon != nullptr) {
            lv_obj_delete(s_alarm_icon);
            s_alarm_icon = nullptr;
        }
        if (s_alarm_indicator != nullptr) {
            lv_obj_delete(s_alarm_indicator);
            s_alarm_indicator = nullptr;
        }
        return;
    }

    // 图标用 font_awesome（puhui 里没有 emoji 字形，直接用 "â°" 只会剩下数字）
    if (s_alarm_icon == nullptr) {
        s_alarm_icon = lv_label_create(top);
        lv_label_set_text(s_alarm_icon, FONT_AWESOME_ALARM_CLOCK);
        lv_obj_set_style_text_font(s_alarm_icon, &font_awesome_20_4, LV_PART_MAIN);
        lv_obj_set_style_text_color(s_alarm_icon, lv_color_hex(0xF59E0B), LV_PART_MAIN);
        // 右上角“蛋”按钮在 (620,0) 96x96；图标再往左一些，避开蛋
        lv_obj_align(s_alarm_icon, LV_ALIGN_TOP_RIGHT, -196, 30);
    }
    if (s_alarm_indicator == nullptr) {
        s_alarm_indicator = lv_label_create(top);
        lv_obj_set_style_text_font(s_alarm_indicator, &font_puhui_20_4, LV_PART_MAIN);
        lv_obj_set_style_text_color(s_alarm_indicator, lv_color_hex(0xF59E0B), LV_PART_MAIN);
        lv_obj_align(s_alarm_indicator, LV_ALIGN_TOP_RIGHT, -172, 30);
    }
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%d", count);
    lv_label_set_text(s_alarm_indicator, buf);
}
}  // namespace

AlarmService& AlarmService::Get() {
    static AlarmService instance;
    return instance;
}

int64_t AlarmService::NowEpoch() { return static_cast<int64_t>(time(nullptr)); }

int AlarmService::DayIndex(int64_t epoch) {
    return static_cast<int>(epoch / 86400);
}

bool AlarmService::TimeSynced() const {
    return NowEpoch() >= kValidEpoch;
}

void AlarmService::StartTimeSync() {
    if (sntp_started_) {
        return;
    }
    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG("ntp.aliyun.com");
    cfg.start = true;
    cfg.sync_cb = [](struct timeval* tv) {
        time_t now = static_cast<time_t>(tv->tv_sec);
        struct tm tm_local = {};
        localtime_r(&now, &tm_local);
        char buf[40];
        strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm_local);
        ESP_LOGI(TAG, "SNTP synced, local time = %s", buf);
    };
    esp_err_t err = esp_netif_sntp_init(&cfg);
    if (err == ESP_OK || err == ESP_ERR_INVALID_STATE) {
        sntp_started_ = true;
        ESP_LOGI(TAG, "SNTP started (ntp.aliyun.com)");
    } else {
        // 开机阶段 WiFi 可能还没连上，初始化会失败；不要放弃，过一会儿在 Tick 里重试
        ESP_LOGW(TAG, "SNTP init failed: %s (will retry)", esp_err_to_name(err));
    }
}

void AlarmService::Start() {
    if (started_) {
        return;
    }
    started_ = true;

    // 时区必须是东八区，否则 localtime() 按 UTC 算，
    // 用户说"早上七点"会被当成 UTC 7:00（= 北京时间 15:00）。
    setenv("TZ", "CST-8", 1);
    tzset();

    Load();
    StartTimeSync();

    const esp_timer_create_args_t args = {
        .callback = [](void*) { AlarmService::Get().Tick(); },
        .arg = nullptr,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "alarm_tick",
        .skip_unhandled_events = true,
    };
    esp_timer_handle_t timer = nullptr;
    if (esp_timer_create(&args, &timer) == ESP_OK) {
        esp_timer_start_periodic(timer, 1000 * 1000);  // 1s
        ESP_LOGI(TAG, "alarm tick started, %u alarm(s) loaded",
                 static_cast<unsigned>(alarms_.size()));
    }

    // 开机时若已有闹钟，等 LVGL 就绪后显示小图标
    if (!alarms_.empty()) {
        const int count = static_cast<int>(alarms_.size());
        xTaskCreate(
            [](void* arg) {
                vTaskDelay(pdMS_TO_TICKS(6000));
                lv_async_call(UpdateIndicatorAsync,
                              reinterpret_cast<void*>(static_cast<intptr_t>(
                                  reinterpret_cast<intptr_t>(arg))));
                vTaskDelete(nullptr);
            },
            "alarm_icon", 2048, reinterpret_cast<void*>(static_cast<intptr_t>(count)),
            3, nullptr);
    }
}

void AlarmService::Load() {
    alarms_.clear();
    Settings settings("alarm", false);
    next_id_ = settings.GetInt("next_id", 1);
    for (int i = 0; i < kMaxAlarms; ++i) {
        char key[8];
        std::snprintf(key, sizeof(key), "a%d", i);
        std::string raw = settings.GetString(key, "");
        if (raw.empty()) {
            continue;
        }
        // 格式：id|hour|minute|daily|enabled|at_epoch|label
        // 手工按 '|' 切分，避免 sscanf 的 %lld（同样不受 nano 格式支持）
        std::string fields[7];
        int field_count = 0;
        size_t pos = 0;
        while (field_count < 7) {
            size_t next = raw.find('|', pos);
            if (next == std::string::npos) {
                fields[field_count++] = raw.substr(pos);
                break;
            }
            fields[field_count++] = raw.substr(pos, next - pos);
            pos = next + 1;
        }
        if (field_count < 6) {
            continue;
        }
        Alarm alarm;
        alarm.id = std::atoi(fields[0].c_str());
        alarm.hour = std::atoi(fields[1].c_str());
        alarm.minute = std::atoi(fields[2].c_str());
        alarm.daily = std::atoi(fields[3].c_str()) != 0;
        alarm.enabled = std::atoi(fields[4].c_str()) != 0;
        alarm.at_epoch = static_cast<int64_t>(std::strtoll(fields[5].c_str(), nullptr, 10));
        alarm.label = (field_count >= 7) ? fields[6] : std::string();
        alarms_.push_back(alarm);
    }
}

void AlarmService::Save() const {
    Settings settings("alarm", true);
    settings.SetInt("next_id", next_id_);
    for (int i = 0; i < kMaxAlarms; ++i) {
        char key[8];
        std::snprintf(key, sizeof(key), "a%d", i);
        if (i < static_cast<int>(alarms_.size())) {
            const Alarm& a = alarms_[i];
            // 不要用 printf 拼：ESP-IDF 用 newlib nano 格式，不支持 %lld，
            // 参数会错位导致 %s 读到垃圾指针（真机在此崩溃）。
            std::string rec;
            rec += std::to_string(a.id);
            rec += '|' + std::to_string(a.hour);
            rec += '|' + std::to_string(a.minute);
            rec += a.daily ? "|1" : "|0";
            rec += a.enabled ? "|1" : "|0";
            rec += '|' + std::to_string(a.at_epoch);
            rec += '|' + a.label;
            settings.SetString(key, rec);
        } else {
            settings.EraseKey(key);
        }
    }
    // 刷新"已设闹钟"小图标（数量变化时）
    lv_async_call(UpdateIndicatorAsync,
                  reinterpret_cast<void*>(static_cast<intptr_t>(alarms_.size())));

    // 不在这里同步 Flush：Settings 的写操作本身就投递到后台队列，
    // 在 MCP 工具回调（协议任务、栈小且内存紧张）里同步等落盘很容易出问题。
}

bool AlarmService::ComputeDailyNext(int hour, int minute, int64_t* out_epoch) {
    const int64_t now = NowEpoch();
    const int64_t local = now + kTzOffsetSec;
    const int64_t day = FloorDiv(local, 86400);
    const int64_t sec_in_day = local - day * 86400;
    const int64_t target = static_cast<int64_t>(hour) * 3600 + minute * 60;
    int64_t next_day = day;
    if (target <= sec_in_day) {
        next_day += 1;
    }
    const int64_t candidate = next_day * 86400 + target - kTzOffsetSec;
    if (candidate <= now) {
        return false;
    }
    *out_epoch = candidate;
    return true;
}

int AlarmService::SetAfterMinutes(int minutes, const std::string& label,
                                  int64_t* trigger_epoch) {
    if (minutes <= 0 || minutes > 24 * 60) {
        return -1;
    }
    if (!TimeSynced()) {
        return -1;
    }
    if (static_cast<int>(alarms_.size()) >= kMaxAlarms) {
        return -1;
    }
    Alarm alarm;
    alarm.id = next_id_++;
    alarm.at_epoch = NowEpoch() + static_cast<int64_t>(minutes) * 60;
    alarm.daily = false;
    alarm.label = label.empty() ? "时间到了" : label;
    HmFromEpoch(alarm.at_epoch, &alarm.hour, &alarm.minute);
    HmFromEpoch(alarm.at_epoch, &alarm.hour, &alarm.minute);
    alarms_.push_back(alarm);
    Save();
    if (trigger_epoch != nullptr) {
        *trigger_epoch = alarm.at_epoch;
    }
    ESP_LOGI(TAG, "set relative alarm id=%d in %d min at %s", alarm.id, minutes,
             FormatClock(alarm.at_epoch).c_str());
    return alarm.id;
}

int AlarmService::SetAtTime(int hour, int minute, bool daily,
                            const std::string& label, int64_t* trigger_epoch) {
    if (hour < 0 || hour > 23 || minute < 0 || minute > 59) {
        return -1;
    }
    if (!TimeSynced()) {
        return -1;
    }
    if (static_cast<int>(alarms_.size()) >= kMaxAlarms) {
        return -1;
    }
    int64_t next = 0;
    if (!ComputeDailyNext(hour, minute, &next)) {
        return -1;
    }
    Alarm alarm;
    alarm.id = next_id_++;
    alarm.hour = hour;
    alarm.minute = minute;
    alarm.daily = daily;
    alarm.at_epoch = next;
    alarm.label = label.empty() ? "时间到了" : label;
    alarms_.push_back(alarm);
    Save();
    if (trigger_epoch != nullptr) {
        *trigger_epoch = next;
    }
    ESP_LOGI(TAG, "set %s alarm id=%d at %02d:%02d (next %s)",
             daily ? "daily" : "once", alarm.id, hour, minute,
             FormatClock(next).c_str());
    return alarm.id;
}

bool AlarmService::Cancel(int id, int* cancelled_count) {
    int count = 0;
    if (id <= 0) {
        count = static_cast<int>(alarms_.size());
        alarms_.clear();
    } else {
        for (auto it = alarms_.begin(); it != alarms_.end();) {
            if (it->id == id) {
                it = alarms_.erase(it);
                ++count;
            } else {
                ++it;
            }
        }
    }
    if (count > 0) {
        Save();
    }
    if (cancelled_count != nullptr) {
        *cancelled_count = count;
    }
    return count > 0;
}

std::string AlarmService::Describe() const {
    if (alarms_.empty()) {
        return "当前没有闹钟。";
    }
    std::string out = "当前闹钟：";
    for (const auto& a : alarms_) {
        char buf[160];
        if (a.daily) {
            std::snprintf(buf, sizeof(buf), "\n- #%d 每天 %02d:%02d %s", a.id,
                          a.hour, a.minute, a.label.c_str());
        } else {
            std::snprintf(buf, sizeof(buf), "\n- #%d %s %s", a.id,
                          FormatClock(a.at_epoch).c_str(), a.label.c_str());
        }
        out += buf;
    }
    return out;
}

void AlarmService::Tick() {
    // 还没对时：每 30 秒重试一次 SNTP（开机时 WiFi 往往还没连上，一次性初始化会失败）
    if (!TimeSynced()) {
        static int64_t last_retry_ms = 0;
        const int64_t now_ms = esp_timer_get_time() / 1000;
        if (now_ms - last_retry_ms > 30000) {
            last_retry_ms = now_ms;
            StartTimeSync();
        }
        return;
    }
    if (alarms_.empty()) {
        return;
    }
    if (!TimeSynced()) {
        StartTimeSync();
        return;
    }
    const int64_t now = NowEpoch();
    bool changed = false;
    for (auto it = alarms_.begin(); it != alarms_.end();) {
        Alarm& alarm = *it;
        if (!alarm.enabled || now < alarm.at_epoch) {
            ++it;
            continue;
        }
        Fire(alarm);
        if (alarm.daily) {
            int64_t next = 0;
            if (ComputeDailyNext(alarm.hour, alarm.minute, &next)) {
                alarm.at_epoch = next;
            } else {
                alarm.at_epoch = now + 86400;
            }
            alarm.last_fired_day = DayIndex(now);
            changed = true;
            ++it;
        } else {
            it = alarms_.erase(it);
            changed = true;
        }
    }
    if (changed) {
        Save();
    }
}

void AlarmService::FireNow(const std::string& label) {
    // 屏幕卡片：不依赖具体页面，当前页面顶部通知即可
    // 顶层浮层：任何页面都能看到（ShowNotification 只在部分页面有效）
    lv_async_call(ShowCardAsync, new std::string("⏰ " + label));

    auto codec = Board::GetInstance().GetAudioCodec();
    ESP_LOGI(TAG, "fire audio: codec=%d enabled=%d volume=%d",
             codec != nullptr ? 1 : 0, codec != nullptr ? (codec->output_enabled() ? 1 : 0) : -1,
             codec != nullptr ? codec->output_volume() : -1);

    // 音量过低时临时提高，响完还原：用户把音量调到 0 时也要能听到闹钟
    const int saved_volume = (codec != nullptr) ? codec->output_volume() : -1;
    if (codec != nullptr && saved_volume < 40) {
        codec->SetOutputVolume(60);
        ESP_LOGI(TAG, "fire audio: volume %d -> 60", saved_volume);
    }

    // 连续 3 次提示音：单次太短容易被忽略
    auto& audio = Application::GetInstance().GetAudioService();
    for (int i = 0; i < 5; ++i) {
        audio.PlaySound(Lang::Sounds::OGG_EXCLAMATION);
        vTaskDelay(pdMS_TO_TICKS(600));
    }
    ESP_LOGI(TAG, "fire audio: played 5 beeps");

    if (codec != nullptr && saved_volume >= 0 && saved_volume < 40) {
        codec->SetOutputVolume(saved_volume);
        ESP_LOGI(TAG, "fire audio: volume restored to %d", saved_volume);
    }

    // 震动分三段，音量 0 或静音时也能感知
    xTaskCreate(VibrateTask, "alarm_vib", 3072, nullptr, 4, nullptr);
}

void AlarmService::Fire(const Alarm& alarm) {
    ESP_LOGI(TAG, "FIRE id=%d label=%s", alarm.id, alarm.label.c_str());
    // 不在 esp_timer 回调里做重活：拷一份 label 交给独立任务
    auto* ctx = new FireCtx{alarm.label};
    if (xTaskCreate(AlarmFireTask, "alarm_fire", 8192, ctx, 4, nullptr) != pdPASS) {
        delete ctx;
        ESP_LOGE(TAG, "failed to create alarm fire task");
    }
}
