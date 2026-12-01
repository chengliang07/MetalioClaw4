#include "plan_screen.h"

#include <atomic>
#include <cstdio>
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
#include "plan_client.h"
#include "plan_types.h"

LV_FONT_DECLARE(font_puhui_20_4);
LV_FONT_DECLARE(font_puhui_30_4);

namespace {

constexpr const char* TAG = "PlanScreen";

constexpr int32_t kPanelSize = 720;
constexpr int kSampleRate = 16000;
constexpr int kSamplesPerFrame = kSampleRate * 60 / 1000;
constexpr int kBytesPerSample = 2;
constexpr int kMaxRecordSeconds = 30;
constexpr size_t kMaxRecordBytes =
    static_cast<size_t>(kSampleRate) * kBytesPerSample * kMaxRecordSeconds;
constexpr int kMinRecordMs = 800;

constexpr uint32_t kColorBg = 0x0B1020;
constexpr uint32_t kColorCard = 0x16203A;
constexpr uint32_t kColorText = 0xF8FAFC;
constexpr uint32_t kColorSubtle = 0x94A3B8;
constexpr uint32_t kColorAccent = 0x60A5FA;
constexpr uint32_t kColorRecord = 0xDC2626;
constexpr uint32_t kColorDone = 0x34D399;

enum class Phase : uint8_t { List, Recording, Preview, Busy, Edit };

struct Ui {
    lv_obj_t* screen = nullptr;
    lv_obj_t* list = nullptr;
    lv_obj_t* status = nullptr;
    lv_obj_t* day_btn = nullptr;
    lv_obj_t* week_btn = nullptr;
    lv_obj_t* record_btn = nullptr;
    lv_obj_t* cancel_btn = nullptr;
    lv_obj_t* upload_btn = nullptr;
    lv_obj_t* edit_overlay = nullptr;
    lv_obj_t* edit_text = nullptr;
    lv_obj_t* edit_status = nullptr;
    lv_obj_t* edit_done_btn = nullptr;
    lv_obj_t* edit_voice_btn = nullptr;
};

Ui s_ui;
lv_obj_t* s_return_screen = nullptr;
std::vector<PlanTask> s_tasks;
std::string s_period = "day";
size_t s_edit_index = 0;
bool s_edit_recording = false;
std::string s_wav;
std::atomic<bool> s_active{false};
std::atomic<bool> s_stop_recording{false};
std::atomic<uint32_t> s_session{0};
std::atomic<bool> s_busy{false};
std::atomic<uint32_t> s_upload_gen{0};
lv_timer_t* s_busy_timer = nullptr;
uint32_t s_busy_start_ms = 0;
bool s_busy_for_edit = false;
Phase s_phase = Phase::List;

void BuildList();
void ApplyPhase(Phase phase);
void RefreshEditText();
void StartFetch();
void StartRecording(bool for_edit);
void StopRecording();
void StartUpload();
void StartEditUpload();
void CancelRecording();
void BuildEditOverlay();
void CloseEditOverlay();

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
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, nullptr);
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

void ApplyPhase(Phase phase) {
    s_phase = phase;
    const bool list_mode = (phase == Phase::List);
    SetHidden(s_ui.upload_btn, true);
    SetHidden(s_ui.cancel_btn, true);
    SetHidden(s_ui.record_btn, false);
    lv_obj_remove_state(s_ui.record_btn, LV_STATE_DISABLED);
    switch (phase) {
        case Phase::Recording:
            lv_obj_set_style_bg_color(s_ui.record_btn,
                                      lv_color_hex(kColorRecord),
                                      LV_PART_MAIN);
            SetButtonLabel(s_ui.record_btn, I18n::T("停止"));
            break;
        case Phase::Preview:
            SetHidden(s_ui.record_btn, true);
            SetHidden(s_ui.cancel_btn, false);
            SetHidden(s_ui.upload_btn, false);
            break;
        case Phase::Busy:
            lv_obj_add_state(s_ui.record_btn, LV_STATE_DISABLED);
            lv_obj_set_style_bg_color(s_ui.record_btn, lv_color_hex(0x475569),
                                      LV_PART_MAIN);
            SetButtonLabel(s_ui.record_btn, I18n::T("处理中…"));
            break;
        case Phase::Edit:
        case Phase::List:
        default:
            lv_obj_set_style_bg_color(s_ui.record_btn,
                                      lv_color_hex(kColorAccent),
                                      LV_PART_MAIN);
            SetButtonLabel(s_ui.record_btn, I18n::T("说计划"));
            break;
    }
    (void)list_mode;
}

// ---------------------------------------------------------------------------
// 列表
// ---------------------------------------------------------------------------
void OnCheckClicked(lv_event_t* event);
void OnDeleteClicked(lv_event_t* event);
void OnRowClicked(lv_event_t* event);
void OnRecordClicked(lv_event_t* event);
void OnCancelClicked(lv_event_t* event);
void OnUploadClicked(lv_event_t* event);
void OnBackClicked(lv_event_t* event);
void OnRefreshClicked(lv_event_t* event);
void OnDayClicked(lv_event_t* event);
void OnWeekClicked(lv_event_t* event);
void OnScreenUnloaded(lv_event_t* event);
void OnScreenDeleted(lv_event_t* event);

void BuildList() {
    if (s_ui.list == nullptr) {
        return;
    }
    lv_obj_clean(s_ui.list);

    if (s_tasks.empty()) {
        // 空状态只写状态栏文案，不在 flex 列表里塞 align 出来的控件。
        SetStatus(I18n::T("还没有计划，点下面「说计划」讲一讲"));
        return;
    }

    for (size_t i = 0; i < s_tasks.size(); ++i) {
        const PlanTask& task = s_tasks[i];
        lv_obj_t* card = lv_button_create(s_ui.list);
        lv_obj_remove_style_all(card);
        lv_obj_set_size(card, 648, 92);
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
        lv_obj_set_pos(circle, 18, 18);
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
        lv_obj_set_pos(text, 90, 30);
        lv_obj_set_size(text, 440, 32);
        lv_obj_set_style_text_font(text, &font_puhui_20_4, LV_PART_MAIN);
        lv_obj_set_style_text_color(
            text, lv_color_hex(task.done ? kColorSubtle : kColorText),
            LV_PART_MAIN);
        lv_obj_remove_flag(text, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t* del = lv_button_create(card);
        lv_obj_remove_style_all(del);
        lv_obj_set_pos(del, 570, 22);
        lv_obj_set_size(del, 52, 52);
        lv_obj_set_style_radius(del, 14, LV_PART_MAIN);
        lv_obj_set_style_bg_color(del, lv_color_hex(0x334155),
                                  LV_PART_MAIN);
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
// 编辑弹层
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
    lv_obj_add_event_cb(overlay, OnCancelClicked, LV_EVENT_CLICKED, nullptr);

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

    s_ui.edit_voice_btn = MakeButton(panel, 24, 168, 268, 78,
                                     I18n::T("语音修改"), kColorAccent,
                                     OnRecordClicked);
    s_ui.edit_done_btn = MakeButton(panel, 308, 168, 268, 78,
                                    I18n::T("标记完成"), kColorDone,
                                    OnCheckClicked);
    MakeButton(panel, 24, 262, 268, 78, I18n::T("删除这条"), 0x7F1D1D,
               OnDeleteClicked);
    MakeButton(panel, 308, 262, 268, 78, I18n::T("关闭"), 0x334155,
               OnCancelClicked);

    s_ui.edit_status = lv_label_create(panel);
    lv_label_set_text(s_ui.edit_status, I18n::T("可以点「语音修改」重新说这条"));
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
        s_ui.edit_voice_btn = nullptr;
    }
    s_edit_recording = false;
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
                SetStatus(s_tasks.empty()
                              ? I18n::T("还没有计划，点下面「说计划」讲一讲")
                              : "");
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
    if (s_tasks.empty()) {
        SetStatus(I18n::T("加载计划..."));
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
// 录音
// ---------------------------------------------------------------------------
struct RecordResult {
    uint32_t session = 0;
    bool ok = false;
    bool for_edit = false;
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
                if (!resolved->ok) {
                    ApplyPhase(Phase::List);
                    SetEditStatus(resolved->error.c_str());
                    SetStatus(resolved->error.c_str());
                    return;
                }
                s_wav = std::move(resolved->wav);
                if (resolved->for_edit) {
                    StartEditUpload();
                } else {
                    ApplyPhase(Phase::Preview);
                    char buf[64];
                    std::snprintf(buf, sizeof(buf), "%s %d.%d s",
                                  I18n::T("已录"),
                                  resolved->duration_ms / 1000,
                                  (resolved->duration_ms / 100) % 10);
                    SetStatus(buf);
                }
            },
            result) != LV_RESULT_OK) {
        delete result;
    }
}

void StartRecording(bool for_edit) {
    s_edit_recording = for_edit;
    ApplyPhase(Phase::Recording);
    SetStatus(I18n::T("正在录音，讲完点「停止」"));
    SetEditStatus(I18n::T("正在录音…"));
    s_stop_recording.store(false, std::memory_order_release);

    auto* context = new RecordResult{};
    context->session = s_session.load(std::memory_order_relaxed);
    context->for_edit = for_edit;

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
                       s_active.load(std::memory_order_relaxed)) {
                    if (!as.ReadAudioData(frame, kSampleRate,
                                          kSamplesPerFrame)) {
                        vTaskDelay(pdMS_TO_TICKS(5));
                        continue;
                    }
                    const size_t bytes = frame.size() * sizeof(int16_t);
                    if (written + bytes > kMaxRecordBytes) {
                        break;
                    }
                    std::memcpy(buffer + written, frame.data(), bytes);
                    written += bytes;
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
            "plan_record", 8192, context, 4, nullptr) != pdPASS) {
        delete context;
        ApplyPhase(Phase::List);
        SetStatus(I18n::T("录音启动失败"));
    }
}

void StopRecording() {
    s_stop_recording.store(true, std::memory_order_release);
    SetStatus(I18n::T("正在保存录音…"));
}

void CancelRecording() {
    s_wav.clear();
    CloseEditOverlay();
    ApplyPhase(Phase::List);
    SetStatus(I18n::T("已取消"));
}

// ---------------------------------------------------------------------------
// 上传
// ---------------------------------------------------------------------------
constexpr uint32_t kUploadGiveUpMs = 90000;

void StopBusyTimer() {
    if (s_busy_timer != nullptr) {
        lv_timer_delete(s_busy_timer);
        s_busy_timer = nullptr;
    }
}

void OnBusyTick(lv_timer_t* /*timer*/) {
    const uint32_t elapsed = lv_tick_elaps(s_busy_start_ms);
    if (elapsed >= kUploadGiveUpMs) {
        // 等太久了：撤掉等待态，别把页面锁死；后台仍可能稍后落库，刷新即可。
        s_upload_gen.fetch_add(1, std::memory_order_acq_rel);
        s_busy.store(false, std::memory_order_release);
        StopBusyTimer();
        ApplyPhase(Phase::List);
        SetStatus(I18n::T("处理超时了，稍后点刷新看看"));
        SetEditStatus(I18n::T("处理超时了，稍后点刷新看看"));
        return;
    }
    const char* text = I18n::T("正在上传录音…");
    if (elapsed > 25000) {
        text = I18n::T("后台还在拆条，请稍等…");
    } else if (elapsed > 8000) {
        text = I18n::T("正在识别语音…");
    }
    SetStatus(text);
    if (s_busy_for_edit) {
        SetEditStatus(text);
    }
}

void StartBusyTimer(bool for_edit) {
    s_busy_for_edit = for_edit;
    s_busy_start_ms = lv_tick_get();
    StopBusyTimer();
    s_busy_timer = lv_timer_create(OnBusyTick, 1000, nullptr);
}

struct UploadResult {
    uint32_t session = 0;
    uint32_t gen = 0;
    bool ok = false;
    bool for_edit = false;
    std::string error;
    std::string id;
    std::string wav;
    std::string period;
    std::string date;
    std::vector<PlanTask> tasks;
    PlanTask task;
};

void PostUpload(UploadResult* result) {
    if (lv_async_call(
            [](void* data) {
                std::unique_ptr<UploadResult> resolved(
                    static_cast<UploadResult*>(data));
                if (resolved->session !=
                    s_session.load(std::memory_order_relaxed) ||
                    resolved->gen !=
                        s_upload_gen.load(std::memory_order_relaxed)) {
                    return;
                }
                s_busy.store(false, std::memory_order_release);
                StopBusyTimer();
                if (!resolved->ok) {
                    if (!resolved->for_edit && !resolved->wav.empty()) {
                        // 保留录音，退回「取消 / 确认上传」，学生可以直接重传。
                        s_wav = std::move(resolved->wav);
                        ApplyPhase(Phase::Preview);
                    } else {
                        ApplyPhase(Phase::List);
                    }
                    SetStatus(resolved->error.c_str());
                    SetEditStatus(resolved->error.c_str());
                    return;
                }
                if (resolved->for_edit) {
                    if (s_edit_index < s_tasks.size() &&
                        !resolved->task.id.empty()) {
                        s_tasks[s_edit_index] = resolved->task;
                    }
                    BuildList();
                    RefreshEditText();
                    ApplyPhase(Phase::Edit);
                    SetEditStatus(I18n::T("已更新这条"));
                    return;
                }
                s_tasks = std::move(resolved->tasks);
                BuildList();
                ApplyPhase(Phase::List);
                SetStatus(s_tasks.empty()
                              ? I18n::T("没听清，再说一次计划")
                              : I18n::T("已拆成待办，可以开始打卡了"));
            },
            result) != LV_RESULT_OK) {
        s_busy.store(false, std::memory_order_release);
        delete result;
    }
}

void StartUpload() {
    if (s_wav.empty()) {
        SetStatus(I18n::T("没有可上传的录音"));
        return;
    }
    if (s_busy.exchange(true)) {
        return;
    }
    ApplyPhase(Phase::Busy);
    SetStatus(I18n::T("正在转成待办…"));

    auto* context = new UploadResult{};
    context->session = s_session.load(std::memory_order_relaxed);
    context->gen = s_upload_gen.fetch_add(1, std::memory_order_acq_rel) + 1;
    context->period = s_period;
    context->date = PlanClient::Today();
    StartBusyTimer(false);
    context->wav = std::move(s_wav);
    s_wav.clear();
    if (xTaskCreate(
            [](void* arg) {
                auto* result = static_cast<UploadResult*>(arg);
                // 传副本：失败时还能把原始录音还给页面重传。
                result->ok = PlanClient::Ingest(result->period, result->date,
                                                result->wav, result->tasks,
                                                result->error);
                PostUpload(result);
                vTaskDelete(nullptr);
            },
            "plan_ingest", 8192, context, 4, nullptr) != pdPASS) {
        s_busy.store(false, std::memory_order_release);
        delete context;
        ApplyPhase(Phase::List);
        SetStatus(I18n::T("上传启动失败"));
    }
}

void StartEditUpload() {
    if (s_wav.empty() || s_edit_index >= s_tasks.size()) {
        ApplyPhase(Phase::Edit);
        return;
    }
    if (s_busy.exchange(true)) {
        return;
    }
    ApplyPhase(Phase::Busy);
    SetEditStatus(I18n::T("正在改写这条…"));

    auto* context = new UploadResult{};
    context->session = s_session.load(std::memory_order_relaxed);
    context->gen = s_upload_gen.fetch_add(1, std::memory_order_acq_rel) + 1;
    context->for_edit = true;
    StartBusyTimer(true);
    context->id = s_tasks[s_edit_index].id;
    context->task = s_tasks[s_edit_index];
    context->wav = std::move(s_wav);
    s_wav.clear();
    if (xTaskCreate(
            [](void* arg) {
                auto* result = static_cast<UploadResult*>(arg);
                PlanTask updated = result->task;
                result->ok = PlanClient::EditWithVoice(
                    result->id, std::move(result->wav), updated,
                    result->error);
                result->task = updated;
                PostUpload(result);
                vTaskDelete(nullptr);
            },
            "plan_edit", 8192, context, 4, nullptr) != pdPASS) {
        s_busy.store(false, std::memory_order_release);
        delete context;
        ApplyPhase(Phase::Edit);
        SetEditStatus(I18n::T("上传启动失败"));
    }
}


// ---------------------------------------------------------------------------
// 行内操作：勾选 / 删除 / 打开编辑
// ---------------------------------------------------------------------------
struct OpResult {
    uint32_t session = 0;
    bool ok = false;
    bool for_delete = false;
    bool desired_done = false;
    std::string id;
    std::string error;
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
                    // 失败就把本地状态拉回服务端版本。
                    StartFetch();
                }
            },
            result) != LV_RESULT_OK) {
        delete result;
    }
}

void StartOp(const std::string& id, bool for_delete, bool desired_done) {
    auto* context = new OpResult{};
    context->session = s_session.load(std::memory_order_relaxed);
    context->id = id;
    context->for_delete = for_delete;
    context->desired_done = desired_done;

    if (xTaskCreate(
            [](void* arg) {
                auto* result = static_cast<OpResult*>(arg);
                if (result->for_delete) {
                    result->ok = PlanClient::Remove(result->id, result->error);
                } else {
                    result->ok = PlanClient::SetDone(result->id,
                                                     result->desired_done,
                                                     result->error);
                }
                PostOp(result);
                vTaskDelete(nullptr);
            },
            "plan_op", 6144, context, 4, nullptr) != pdPASS) {
        delete context;
        SetStatus(I18n::T("操作启动失败"));
    }
}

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
    ApplyPhase(Phase::List);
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
    ApplyPhase(Phase::Edit);
    SetEditStatus(I18n::T("可以点「语音修改」重新说这条"));
}

void OnRecordClicked(lv_event_t* /*event*/) {
    const bool for_edit = (s_ui.edit_overlay != nullptr);
    if (s_phase == Phase::Recording) {
        StopRecording();
        return;
    }
    if (for_edit && s_edit_index < s_tasks.size()) {
        StartRecording(true);
    } else {
        StartRecording(false);
    }
}

void OnCancelClicked(lv_event_t* /*event*/) {
    if (s_phase == Phase::Recording) {
        StopRecording();
        return;
    }
    if (s_ui.edit_overlay != nullptr) {
        CloseEditOverlay();
        ApplyPhase(Phase::List);
        return;
    }
    CancelRecording();
}

void OnUploadClicked(lv_event_t* /*event*/) {
    StartUpload();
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

void OnBackClicked(lv_event_t* /*event*/) {
    if (s_phase == Phase::Recording) {
        StopRecording();
        return;
    }
    if (s_ui.edit_overlay != nullptr) {
        CloseEditOverlay();
        ApplyPhase(Phase::List);
        return;
    }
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

void OnScreenUnloaded(lv_event_t* event) {
    lv_obj_t* target = static_cast<lv_obj_t*>(lv_event_get_target(event));
    if (target != s_ui.screen) {
        return;
    }
    s_stop_recording.store(true, std::memory_order_release);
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
    // 保留 s_tasks 作为下次进入的缓存，进来先画再刷。
    s_wav.clear();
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
    s_phase = Phase::List;
    s_period = "day";

    lv_obj_t* back = MakeButton(screen, 16, 20, 72, 72, "", 0x1E2A45,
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
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 24);
    screen_make_input_passive(title);

    s_ui.day_btn = MakeButton(screen, 452, 26, 96, 56, I18n::T("今日"),
                              kColorAccent, OnDayClicked);
    s_ui.week_btn = MakeButton(screen, 560, 26, 96, 56, I18n::T("本周"),
                               0x1E2A45, OnWeekClicked);

    s_ui.list = lv_obj_create(screen);
    lv_obj_remove_style_all(s_ui.list);
    lv_obj_set_pos(s_ui.list, 20, 96);
    lv_obj_set_size(s_ui.list, 680, 480);
    lv_obj_set_style_bg_opa(s_ui.list, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_pad_row(s_ui.list, 10, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_ui.list, 0, LV_PART_MAIN);
    lv_obj_set_flex_flow(s_ui.list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scrollbar_mode(s_ui.list, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_scroll_dir(s_ui.list, LV_DIR_VER);

    s_ui.record_btn = MakeButton(screen, 240, 592, 240, 84,
                                 I18n::T("说计划"), kColorAccent,
                                 OnRecordClicked);
    s_ui.cancel_btn = MakeButton(screen, 84, 596, 190, 76, I18n::T("取消"),
                                 0x334155, OnCancelClicked);
    s_ui.upload_btn = MakeButton(screen, 446, 596, 190, 76, I18n::T("确认上传"),
                                 kColorAccent, OnUploadClicked);
    SetHidden(s_ui.cancel_btn, true);
    SetHidden(s_ui.upload_btn, true);

    s_ui.status = lv_label_create(screen);
    lv_label_set_text(s_ui.status, "");
    lv_obj_set_width(s_ui.status, 660);
    lv_obj_set_pos(s_ui.status, 30, 682);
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
        ApplyPhase(Phase::List);
        BuildList();
        StartFetch();
    } else {
        ESP_LOGI(TAG, "unload: plan_screen");
        s_stop_recording.store(true, std::memory_order_release);
        s_active.store(false, std::memory_order_release);
        s_session.fetch_add(1, std::memory_order_acq_rel);
        s_busy.store(false, std::memory_order_release);
    }
}
