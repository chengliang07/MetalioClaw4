#include "pet_screen.h"
#include <esp_heap_caps.h>

#include <atomic>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "application.h"
#include "assets/lang_config.h"
#include "chat_screen/chat_screen.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "home_screen/home_screen.h"
#include "device_warmup.h"
#include "i18n.h"
#include "math_screen/math_client.h"
#include "pet_client.h"
#include "pet_types.h"
#include "settings.h"

LV_FONT_DECLARE(font_puhui_20_4);
LV_FONT_DECLARE(font_puhui_30_4);

namespace {
// 多久没人理就睡觉：用户明确要求 15 秒，而不是后端字段决定的"总是睡"
constexpr uint32_t kSleepAfterIdleMs = 15000;
// 当前是否处于"本地判定的睡觉"状态（用于状态切换时只刷一次脸）
bool s_local_dormant = false;


constexpr const char* TAG = "PetScreen";
constexpr int32_t kPanelSize = 720;
constexpr uint32_t kColorBg = 0x0B1020;
constexpr uint32_t kColorText = 0xF8FAFC;
constexpr uint32_t kColorSubtle = 0x94A3B8;
// 语音链路真正安静这么久之后，才在对话框里提示唤醒词。
constexpr uint32_t kWakeHintQuietMs = 12000;

enum class RequestKind : uint8_t { Load };

struct PetUi {
    lv_obj_t* screen = nullptr;
    lv_obj_t* art = nullptr;
    lv_obj_t* body = nullptr;
    lv_obj_t* left_eye = nullptr;
    lv_obj_t* right_eye = nullptr;
    lv_obj_t* mouth = nullptr;
    lv_obj_t* left_brow = nullptr;
    lv_obj_t* right_brow = nullptr;
    lv_obj_t* core = nullptr;
    lv_obj_t* antenna_tip = nullptr;
    lv_obj_t* mark = nullptr;
    lv_obj_t* bubble = nullptr;
    lv_obj_t* bubble_card = nullptr;
    lv_obj_t* menu = nullptr;
    lv_obj_t* back_btn = nullptr;
    lv_obj_t* egg_btn = nullptr;
    lv_timer_t* idle_timer = nullptr;
    lv_timer_t* blink_timer = nullptr;
    lv_timer_t* wander_timer = nullptr;
    lv_timer_t* speak_timer = nullptr;
    lv_timer_t* stomp_timer = nullptr;
    bool use_image_art = true;
};

// 说话口型当前帧：由口型定时器在 LVGL 线程内翻转。
bool s_speak_frame = false;

enum class PetMood : uint8_t {
    Idle,
    Sleep,
    Curious,
    Think,
    Happy,
    Celebrate,
    Listen,
    Speak,
    Wave,
    Stretch,
    StompL,
    StompR,
    Heart,
    Wink,
    Yawn,
    YawnBig,
};

const char* PetImagePath(PetMood mood, bool egg) {
    if (egg) {
        return "A:ic_pet_egg.spng";
    }
    switch (mood) {
        case PetMood::Sleep:
            return "A:ic_pet_sleep.spng";
        case PetMood::Curious:
            return "A:ic_pet_curious.spng";
        case PetMood::Think:
            return "A:ic_pet_think.spng";
        case PetMood::Happy:
        case PetMood::Celebrate:
            return "A:ic_pet_happy.spng";
        case PetMood::Listen:
            return "A:ic_pet_listening.spng";
        case PetMood::Speak:
            // 说话两帧：张嘴 / 微张，由 s_speak_frame 轮换做口型。
            return s_speak_frame ? "A:ic_pet_speaking.spng"
                                 : "A:ic_pet_speaking_soft.spng";
        case PetMood::Wave:
            return "A:ic_pet_wave.spng";
        case PetMood::Stretch:
            return "A:ic_pet_stretch.spng";
        case PetMood::StompL:
            return "A:ic_pet_stomp_l.spng";
        case PetMood::StompR:
            return "A:ic_pet_stomp_r.spng";
        case PetMood::Heart:
            return "A:ic_pet_heart.spng";
        case PetMood::Wink:
            return "A:ic_pet_wink.spng";
        case PetMood::Yawn:
            return "A:ic_pet_yawn.spng";
        case PetMood::YawnBig:
            return "A:ic_pet_yawn_big.spng";
        case PetMood::Idle:
        default:
            return "A:ic_pet_idle.spng";
    }
}

const char* BlinkImagePath(uint8_t step) {
    return step == 0 ? "A:ic_pet_blink_half.spng" : "A:ic_pet_blink.spng";
}

struct RequestResult {
    uint32_t session = 0;
    uint32_t generation = 0;
    RequestKind kind = RequestKind::Load;
    bool success = false;
    PetState state;
    std::string error;
    std::string code;
};

PetUi s_ui;
lv_obj_t* s_bound_screen = nullptr;
lv_obj_t* s_return_screen = nullptr;
PetState s_state;
// s_has_state 只表示进程内有可用的缓存快照：用于首屏占位和气泡文案，
// 不再决定"是否刷新"——每次 SCREEN_LIFECYCLE_LOAD 都会后台拉一次。
bool s_has_state = false;
// 最近一次加载失败：保留缓存画面，点宠物作为重试入口（仅 LVGL 线程访问）。
bool s_load_failed = false;
// 网络未就绪/失败时的自动重试：开机阶段 WiFi 连接约需十几秒（最长 60s），
// 预算要覆盖这段等待（20 次 × 3s ≈ 60s），避免开机默认进一丢页时停在
// "网络异常，点我重试"；未绑定/未授权这类账号错误不自动重试。
constexpr int kMaxLoadAutoRetries = 20;
constexpr uint32_t kLoadRetryIntervalMs = 3000;
int s_load_retry_count = 0;
uint32_t s_load_retry_at_ms = 0;
std::string s_stage;
int32_t s_body_base_x = 0;
int32_t s_body_base_y = 0;
int32_t s_body_scale_base = 256;
uint32_t s_last_tap_ms = 0;
uint8_t s_idle_phase = 0;
uint8_t s_blink_step = 0;
PetMood s_mood = PetMood::Idle;
PetMood s_base_mood = PetMood::Idle;
int32_t s_eye_cx[2] = {0, 0};
int32_t s_eye_cy = 0;
int32_t s_eye_w = 30;
int32_t s_eye_h = 38;
int32_t s_mouth_cx = 150;
int32_t s_mouth_cy = 150;
int32_t s_brow_cy = 90;
bool s_has_brows = false;
std::atomic<bool> s_screen_active{false};
// 唤醒词自愈节流（录音/切页后偶发没恢复）
uint32_t s_last_wakeword_check_ms = 0;
std::atomic<bool> s_busy{false};
std::atomic<uint32_t> s_session{0};
std::atomic<uint32_t> s_request_generation{0};

// 互动：随机走动 / 打盹 / 内容触发的表情。
int32_t s_walk_offset = 0;        // 相对 s_body_base_x 的横向偏移
uint8_t s_stomp_phase = 0;        // 跺脚帧序号
uint32_t s_last_active_ms = 0;    // 最近一次交互（点按 / 语音）时刻
bool s_has_transient = false;     // 瞬时表情是否生效
PetMood s_transient_face = PetMood::Idle;
uint32_t s_transient_until_ms = 0;
bool s_has_pending_reaction = false;  // 本轮回答结束后要播的表情
PetMood s_pending_reaction = PetMood::Idle;

// 对话框文案：AI 回复优先，其次临时状态，最后提示语。
std::string s_status_text;
bool s_bubble_reply = false;
uint32_t s_reply_until_ms = 0;
// 一丢说完话的时刻：之后如果一直没人接话，就回到唤醒提示。
uint32_t s_speak_end_ms = 0;
// 一丢说了"先歇着/有事再叫我"这类收尾话：说完就退出会话，不要继续听。
bool s_exit_after_speech = false;


// 语音对话：与聊天页/数字人页共用 Application 的唤醒词、协议与 TTS 播放链路，
// 宠物页只负责字幕和表情。状态由 LVGL 定时器轮询，跨线程不碰 LVGL。
DeviceState s_voice_state = kDeviceStateUnknown;
bool s_voice_enabled = false;
bool s_voice_paused_for_menu = false;
// 是否应该停在那 6 格「丢」弹窗上（从弹窗进过应用后为 true）
bool s_menu_wanted = false;
// 哈欠动画：睁眼半闭 → 张大嘴 → 收回去；要睡了就在收尾时直接睡。
lv_timer_t* s_voice_timer = nullptr;

void StartIdleMotion();
bool IsEggStage();
void StartSpeakFrames();
void StopSpeakFrames();
void MaybeExpireTransient();
void ApplyTransientFace(PetMood mood, uint32_t duration_ms);
void NoteAssistantText(const char* text);
void UpdateBubble();

uint32_t CurrentSession() {
    return s_session.load(std::memory_order_relaxed);
}

bool IsCurrentRequest(const RequestResult& result) {
    return s_screen_active.load(std::memory_order_relaxed) &&
           result.session == CurrentSession() &&
           result.generation ==
               s_request_generation.load(std::memory_order_relaxed);
}

lv_obj_t* CreateBox(lv_obj_t* parent, int32_t x, int32_t y, int32_t width,
                    int32_t height, uint32_t color, int32_t radius) {
    lv_obj_t* box = lv_obj_create(parent);
    lv_obj_remove_style_all(box);
    lv_obj_set_pos(box, x, y);
    lv_obj_set_size(box, width, height);
    lv_obj_set_style_bg_color(box, lv_color_hex(color), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(box, radius, LV_PART_MAIN);
    lv_obj_set_style_border_width(box, 0, LV_PART_MAIN);
    lv_obj_set_style_shadow_width(box, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(box, 0, LV_PART_MAIN);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    return box;
}

lv_obj_t* CreateText(lv_obj_t* parent, int32_t x, int32_t y,
                     const char* text, uint32_t color,
                     const lv_font_t* font) {
    lv_obj_t* label = lv_label_create(parent);
    lv_label_set_text(label, text != nullptr ? text : "");
    lv_obj_set_pos(label, x, y);
    lv_obj_set_style_text_color(label, lv_color_hex(color), LV_PART_MAIN);
    lv_obj_set_style_text_font(label, font, LV_PART_MAIN);
    lv_obj_remove_flag(label, LV_OBJ_FLAG_CLICKABLE);
    return label;
}

void DrawEgg(lv_obj_t* group) {
    CreateBox(group, 40, 20, 120, 170, 0xFFF7E8, 60);
    CreateBox(group, 64, 42, 18, 14, 0xFFFFFF, 7);
    CreateBox(group, 86, 82, 14, 14, 0xBFE8DF, 7);
    CreateBox(group, 62, 120, 10, 10, 0xBFE8DF, 5);
    CreateBox(group, 108, 136, 12, 12, 0xFBBF24, 6);
}

void CenterAt(lv_obj_t* obj, int32_t cx, int32_t cy) {
    if (obj == nullptr) {
        return;
    }
    lv_obj_align(obj, LV_ALIGN_TOP_LEFT,
                 cx - lv_obj_get_width(obj) / 2,
                 cy - lv_obj_get_height(obj) / 2);
}

// 原创「知识小生命」：圆润短小的软体生物，胸口的知识核心随成长变大。
void DrawCreature(lv_obj_t* group, const char* stage) {
    const bool adult = std::strcmp(stage, "adult") == 0;
    const bool teen = std::strcmp(stage, "teen") == 0;

    int body_x = 80, body_y = 78, body_w = 140, body_h = 132;
    int eye_gap = 56, eye_w = 28, eye_h = 36, eye_y = 130;
    int mouth_y = 160, brow_y = 100, brow_w = 24;
    bool brows = true, arms = false, antenna = false;
    int core_d = 14, core_y = 190, glow_d = 22;
    int belly_x = 115, belly_y = 172, belly_w = 70, belly_h = 36;
    int foot_w = 30, foot_h = 12, foot_y = 204, foot_gap = 56;
    int arm_w = 0, arm_h = 0, arm_y = 0;

    if (teen) {
        body_x = 65; body_y = 58; body_w = 170; body_h = 158;
        eye_gap = 60; eye_w = 30; eye_h = 38; eye_y = 118;
        mouth_y = 148; brow_y = 92; brow_w = 28; arms = true;
        core_d = 24; core_y = 194; glow_d = 36;
        belly_x = 100; belly_y = 168; belly_w = 100; belly_h = 52;
        foot_w = 34; foot_h = 13; foot_y = 212; foot_gap = 60;
        arm_w = 30; arm_h = 54; arm_y = 132; antenna = true;
    } else if (adult) {
        body_x = 45; body_y = 45; body_w = 210; body_h = 178;
        eye_gap = 64; eye_w = 32; eye_h = 40; eye_y = 108;
        mouth_y = 142; brow_y = 82; brow_w = 30; arms = true;
        core_d = 34; core_y = 194; glow_d = 50;
        belly_x = 95; belly_y = 168; belly_w = 110; belly_h = 58;
        foot_w = 40; foot_h = 14; foot_y = 216; foot_gap = 64;
        arm_w = 34; arm_h = 62; arm_y = 126; antenna = true;
    }

    const uint32_t body_color = 0x5EC8B0;
    const uint32_t shade_color = 0x46A893;

    if (arms) {
        CreateBox(group, body_x - arm_w + 8, arm_y, arm_w, arm_h,
                  shade_color, arm_w / 2);
        CreateBox(group, body_x + body_w - 8, arm_y, arm_w, arm_h,
                  shade_color, arm_w / 2);
    }

    CreateBox(group, body_x, body_y, body_w, body_h, body_color,
              body_h / 2);
    CreateBox(group, 150 - foot_gap / 2 - foot_w / 2, foot_y, foot_w,
              foot_h, shade_color, foot_h / 2);
    CreateBox(group, 150 + foot_gap / 2 - foot_w / 2, foot_y, foot_w,
              foot_h, shade_color, foot_h / 2);

    CreateBox(group, belly_x, belly_y, belly_w, belly_h, 0xFFF7E8,
              belly_h / 2);

    if (antenna) {
        CreateBox(group, 148, adult ? 18 : 34, 4, adult ? 28 : 24,
                  shade_color, 2);
        s_ui.antenna_tip =
            CreateBox(group, 150 - (adult ? 7 : 6),
                      adult ? 7 : 22, adult ? 14 : 12, adult ? 14 : 12,
                      0xFBBF24, LV_RADIUS_CIRCLE);
        if (adult) {
            CreateBox(group, 126, 28, 6, 6, 0xFBBF24, 3);
            CreateBox(group, 168, 28, 6, 6, 0xFBBF24, 3);
        }
    }

    lv_obj_t* glow = CreateBox(group, 150 - glow_d / 2, core_y - glow_d / 2,
                               glow_d, glow_d, 0xFBBF24, glow_d / 2);
    lv_obj_set_style_bg_opa(glow, LV_OPA_30, LV_PART_MAIN);
    lv_obj_remove_flag(glow, LV_OBJ_FLAG_CLICKABLE);

    s_ui.core = CreateBox(group, 150 - core_d / 2, core_y - core_d / 2,
                          core_d, core_d, 0xFBBF24, core_d / 2);
    lv_obj_set_style_transform_pivot_x(s_ui.core, core_d / 2,
                                       LV_PART_MAIN);
    lv_obj_set_style_transform_pivot_y(s_ui.core, core_d / 2,
                                       LV_PART_MAIN);
    CreateBox(s_ui.core, 3, 4, core_d / 4, core_d / 4, 0xFFFFFF,
              core_d / 8);

    s_eye_cx[0] = 150 - eye_gap / 2;
    s_eye_cx[1] = 150 + eye_gap / 2;
    s_eye_cy = eye_y;
    s_eye_w = eye_w;
    s_eye_h = eye_h;
    s_mouth_cx = 150;
    s_mouth_cy = mouth_y;
    s_brow_cy = brow_y;
    s_has_brows = brows;

    s_ui.left_eye = CreateBox(group, 0, 0, eye_w, eye_h, 0x1F2937,
                              eye_w / 2);
    CenterAt(s_ui.left_eye, s_eye_cx[0], s_eye_cy);
    CreateBox(s_ui.left_eye, 6, 7, 8, 8, 0xFFFFFF, 4);
    s_ui.right_eye = CreateBox(group, 0, 0, eye_w, eye_h, 0x1F2937,
                               eye_w / 2);
    CenterAt(s_ui.right_eye, s_eye_cx[1], s_eye_cy);
    CreateBox(s_ui.right_eye, 6, 7, 8, 8, 0xFFFFFF, 4);

    if (brows) {
        s_ui.left_brow = CreateBox(group, 0, 0, brow_w, 6, 0x1F2937, 3);
        CenterAt(s_ui.left_brow, s_eye_cx[0], brow_y);
        s_ui.right_brow = CreateBox(group, 0, 0, brow_w, 6, 0x1F2937, 3);
        CenterAt(s_ui.right_brow, s_eye_cx[1], brow_y);
    }

    s_ui.mouth = CreateBox(group, 0, 0, 18, 9, 0x1F2937, 4);
    CenterAt(s_ui.mouth, s_mouth_cx, s_mouth_cy);

    s_ui.mark = CreateText(group, 236, 40, "", 0xFBBF24, &font_puhui_30_4);
    lv_obj_add_flag(s_ui.mark, LV_OBJ_FLAG_HIDDEN);
}

void ApplyFace(PetMood mood) {
    s_mood = mood;
    if (mood == PetMood::Speak) {
        StartSpeakFrames();
    } else {
        StopSpeakFrames();
    }
    if (s_ui.use_image_art) {
        if (s_ui.body == nullptr) {
            return;
        }
        lv_image_set_src(s_ui.body, PetImagePath(mood, IsEggStage()));
        return;
    }

    int eye_w = s_eye_w;
    int eye_h = s_eye_h;
    int eye_dy = 0;
    int mouth_w = 18;
    int mouth_h = 9;
    int mouth_dy = 0;
    int brow_l_dy = 0;
    int brow_r_dy = 0;
    bool show_brows = s_has_brows;
    const char* mark = "";

    switch (mood) {
        case PetMood::Sleep:
            eye_w += 4;
            eye_h = 6;
            mouth_w = 12;
            mouth_h = 4;
            show_brows = false;
            mark = "Z";
            break;
        case PetMood::Curious:
            eye_w += 2;
            eye_h += 6;
            eye_dy = -2;
            mouth_w = 12;
            mouth_h = 8;
            brow_l_dy = -2;
            brow_r_dy = -6;
            break;
        case PetMood::Think:
            eye_h -= 8;
            eye_dy = -6;
            mouth_w = 14;
            mouth_h = 6;
            brow_l_dy = -8;
            mark = "?";
            break;
        case PetMood::Happy:
            eye_h = 15;
            eye_dy = 2;
            mouth_w = 28;
            mouth_h = 14;
            mouth_dy = 2;
            brow_l_dy = -4;
            brow_r_dy = -4;
            break;
        case PetMood::Celebrate:
            eye_h -= 4;
            mouth_w = 30;
            mouth_h = 16;
            mouth_dy = 2;
            brow_l_dy = -8;
            brow_r_dy = -8;
            mark = "!";
            break;
        case PetMood::Listen:
            eye_w += 4;
            eye_h += 2;
            mouth_w = 14;
            mouth_h = 8;
            break;
        default:
            break;
    }

    lv_obj_t* eyes[2] = {s_ui.left_eye, s_ui.right_eye};
    for (int i = 0; i < 2; ++i) {
        lv_obj_set_size(eyes[i], eye_w, eye_h);
        lv_obj_set_style_radius(eyes[i], eye_w / 2, LV_PART_MAIN);
        CenterAt(eyes[i], s_eye_cx[i], s_eye_cy + eye_dy);
    }

    if (s_ui.mouth != nullptr) {
        lv_obj_set_size(s_ui.mouth, mouth_w, mouth_h);
        lv_obj_set_style_radius(s_ui.mouth, mouth_h / 2, LV_PART_MAIN);
        CenterAt(s_ui.mouth, s_mouth_cx, s_mouth_cy + mouth_dy);
    }

    lv_obj_t* brows[2] = {s_ui.left_brow, s_ui.right_brow};
    const int brow_dy[2] = {brow_l_dy, brow_r_dy};
    for (int i = 0; i < 2; ++i) {
        if (brows[i] == nullptr) {
            continue;
        }
        if (show_brows) {
            lv_obj_remove_flag(brows[i], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(brows[i], LV_OBJ_FLAG_HIDDEN);
        }
        CenterAt(brows[i], s_eye_cx[i], s_brow_cy + brow_dy[i]);
    }

    if (s_ui.mark != nullptr) {
        lv_label_set_text(s_ui.mark, mark);
        if (mark[0] == '\0') {
            lv_obj_add_flag(s_ui.mark, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_remove_flag(s_ui.mark, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

// 说话口型：两个张嘴档位之间以 180ms 轮换，眼睛保持睁开。
// 只有真的在放 TTS 时才动嘴：调 MCP 工具期间没有声音，嘴保持闭着。
void OnSpeakFrameTick(lv_timer_t* /*timer*/) {
    if (!s_screen_active.load(std::memory_order_relaxed) ||
        s_ui.body == nullptr || !s_ui.use_image_art ||
        s_mood != PetMood::Speak) {
        return;
    }
    const bool playing =
        !Application::GetInstance().GetAudioService().IsIdle();
    if (!playing) {
        if (s_speak_frame) {
            s_speak_frame = false;
        }
        lv_image_set_src(s_ui.body, "A:ic_pet_idle.spng");
        return;
    }
    s_speak_frame = !s_speak_frame;
    lv_image_set_src(s_ui.body, PetImagePath(PetMood::Speak, false));
}

void StartSpeakFrames() {
    if (!s_ui.use_image_art || s_ui.body == nullptr) {
        return;
    }
    if (s_ui.speak_timer == nullptr) {
        s_ui.speak_timer = lv_timer_create(OnSpeakFrameTick, 180, nullptr);
    }
}

void StopSpeakFrames() {
    if (s_ui.speak_timer != nullptr) {
        lv_timer_delete(s_ui.speak_timer);
        s_ui.speak_timer = nullptr;
    }
    s_speak_frame = false;
}

void BuildPetArt(const char* stage) {
    if (s_ui.art == nullptr) {
        return;
    }
    if (s_ui.body != nullptr) {
        lv_anim_delete(s_ui.body, nullptr);
    }
    if (s_ui.core != nullptr) {
        lv_anim_delete(s_ui.core, nullptr);
    }
    lv_obj_clean(s_ui.art);
    s_ui.body = nullptr;
    s_ui.left_eye = nullptr;
    s_ui.right_eye = nullptr;
    s_ui.mouth = nullptr;
    s_ui.left_brow = nullptr;
    s_ui.right_brow = nullptr;
    s_ui.core = nullptr;
    s_ui.antenna_tip = nullptr;
    s_ui.mark = nullptr;
    s_has_brows = false;

    const bool egg = stage == nullptr || std::strcmp(stage, "egg") == 0;
    lv_obj_t* group = s_ui.use_image_art ? lv_image_create(s_ui.art)
                                         : lv_obj_create(s_ui.art);
    lv_obj_remove_style_all(group);
    lv_obj_set_style_bg_opa(group, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(group, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(group, 0, LV_PART_MAIN);
    lv_obj_add_flag(group, LV_OBJ_FLAG_OVERFLOW_VISIBLE);
    lv_obj_remove_flag(group, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(group, LV_OBJ_FLAG_SCROLLABLE);

    if (s_ui.use_image_art) {
        lv_image_set_src(group, PetImagePath(s_base_mood, egg));
        lv_obj_set_size(group, 360, 360);
        s_body_base_x = 180;
        // 整页无底板后，宠物按 720x720 画布居中：中心 = (360, 360)。
        s_body_base_y = 180;
        lv_obj_set_pos(group, s_body_base_x + s_walk_offset, s_body_base_y);
        if (!egg) {
            const int scale = std::strcmp(stage, "adult") == 0
                                  ? 268
                                  : std::strcmp(stage, "teen") == 0 ? 252 : 236;
            s_body_scale_base = scale;
            lv_obj_set_style_transform_pivot_x(group, 180, LV_PART_MAIN);
            lv_obj_set_style_transform_pivot_y(group, 180, LV_PART_MAIN);
            lv_obj_set_style_transform_scale(group, scale, LV_PART_MAIN);
        } else {
            s_body_scale_base = 256;
        }
    } else {
        if (egg) {
            lv_obj_set_size(group, 200, 230);
            s_body_base_x = 230;
            s_body_base_y = 64;
            lv_obj_set_pos(group, s_body_base_x, s_body_base_y);
            lv_obj_set_style_transform_pivot_x(group, 100, LV_PART_MAIN);
            lv_obj_set_style_transform_pivot_y(group, 115, LV_PART_MAIN);
            lv_obj_set_style_transform_scale(group, 480, LV_PART_MAIN);
            DrawEgg(group);
        } else {
            lv_obj_set_size(group, 300, 240);
            const int scale = std::strcmp(stage, "adult") == 0
                                  ? 400
                                  : std::strcmp(stage, "teen") == 0 ? 360 : 320;
            s_body_base_x = 180;
            s_body_base_y = std::strcmp(stage, "adult") == 0
                                ? 58
                                : std::strcmp(stage, "teen") == 0 ? 51 : 22;
            lv_obj_set_pos(group, s_body_base_x, s_body_base_y);
            DrawCreature(group, stage);
            lv_obj_set_style_transform_pivot_x(group, 150, LV_PART_MAIN);
            lv_obj_set_style_transform_pivot_y(group, 120, LV_PART_MAIN);
            lv_obj_set_style_transform_scale(group, scale, LV_PART_MAIN);
        }
    }

    s_ui.body = group;
    screen_make_input_passive(s_ui.art);
    ApplyFace(s_base_mood);
    if (s_screen_active.load(std::memory_order_relaxed)) {
        StartIdleMotion();
    }
}

// 临时状态文案：只存起来，由 UpdateBubble 决定它和 AI 回复谁上屏。
void SetStatus(const char* text) {
    s_status_text = text != nullptr ? text : "";
    UpdateBubble();
}

// ---------------------------------------------------------------------------
// 语音对话
// 会话本身（唤醒词、WebSocket、打断、TTS）全部复用 Application，与 ChatScreen /
// DigitalPeopleScreen 同一条链路；本页只做三件事：
//   1) LOAD 时 SetVoiceUiDesired(true)，UNLOAD 时 false；
//   2) 轮询 DeviceState，把聆听/思考/说话映射成宠物表情；
//   3) 把 user/assistant 文本显示成字幕。
// ---------------------------------------------------------------------------
bool VoiceOverrideActive() {
    return s_voice_state == kDeviceStateListening ||
           s_voice_state == kDeviceStateSpeaking ||
           s_voice_state == kDeviceStateConnecting;
}

PetMood VoiceMood() {
    switch (s_voice_state) {
        case kDeviceStateListening:
            return PetMood::Listen;
        case kDeviceStateConnecting:
            return PetMood::Think;
        case kDeviceStateSpeaking:
            // 说话用张嘴两帧做口型，眼睛保持睁开（旧的 happy 图是闭眼笑）。
            return PetMood::Speak;
        default:
            return s_base_mood;
    }
}

// 字幕：固定三行高度（96px），底边贴按钮上沿，超长自动省略。
void SetSubtitle(const char* text, uint32_t color) {
    if (s_ui.bubble_card == nullptr || s_ui.bubble == nullptr) {
        return;
    }
    if (text == nullptr || text[0] == '\0') {
        lv_label_set_text(s_ui.bubble, "");
        lv_obj_add_flag(s_ui.bubble_card, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_label_set_text(s_ui.bubble, text);
    lv_obj_set_style_text_color(s_ui.bubble, lv_color_hex(color), LV_PART_MAIN);
    lv_obj_remove_flag(s_ui.bubble_card, LV_OBJ_FLAG_HIDDEN);
}

// ---------------------------------------------------------------------------
// 瞬时表情：好奇 / 思考 / 开心等只在几秒内生效，到点回基础态。
// ---------------------------------------------------------------------------
void MaybeExpireTransient() {
    if (!s_has_transient) {
        return;
    }
    if (VoiceOverrideActive()) {
        return;
    }
    if (static_cast<int32_t>(lv_tick_get() - s_transient_until_ms) < 0) {
        return;
    }
    s_has_transient = false;
    if (s_screen_active.load(std::memory_order_relaxed)) {
        ApplyFace(s_base_mood);
    }
}

void ApplyTransientFace(PetMood mood, uint32_t duration_ms) {
    if (!s_screen_active.load(std::memory_order_relaxed)) {
        return;
    }
    ApplyFace(mood);
    s_has_transient = true;
    s_transient_face = mood;
    s_transient_until_ms = lv_tick_get() + duration_ms;
}

// 按回答内容挑表情：命中的关键词越靠前优先级越高。
PetMood ReactionFromText(const char* text) {
    struct Rule {
        const char* key;
        PetMood mood;
    };
    static const Rule kRules[] = {
        {"答对", PetMood::Celebrate},  {"正确", PetMood::Celebrate},
        {"满分", PetMood::Celebrate},  {"全对", PetMood::Celebrate},
        {"哈哈", PetMood::Happy},      {"太棒", PetMood::Happy},
        {"真棒", PetMood::Happy},      {"厉害", PetMood::Happy},
        {"喜欢", PetMood::Happy},      {"开心", PetMood::Happy},
        {"恭喜", PetMood::Happy},      {"不错", PetMood::Happy},
        {"晚安", PetMood::Sleep},      {"早点睡", PetMood::Sleep},
        {"休息", PetMood::Sleep},      {"困了", PetMood::Sleep},
        {"为什么", PetMood::Curious},  {"是什么", PetMood::Curious},
        {"？", PetMood::Curious},      {"?", PetMood::Curious},
        {"想一想", PetMood::Think},    {"算一算", PetMood::Think},
        {"多少", PetMood::Think},      {"几加", PetMood::Think},
    };
    for (const auto& rule : kRules) {
        if (std::strstr(text, rule.key) != nullptr) {
            return rule.mood;
        }
    }
    return PetMood::Idle;
}


// 收尾话术：说了这些就表示本轮对话结束，不该再进"我在听"。
bool TextSaysGoodbye(const char* text) {
    static const char* kByeKeywords[] = {
        "先不打扰", "不打扰了", "先歇", "先休息", "有事再", "有事随时",
        "随时喊我", "先这样", "先聊到", "回头见", "再见", "拜拜",
        "我休息一下", "需要我再叫我",
        // 用户常用"退下"结束对话，模型可能回"好的，我退下啦"等：
        "退下", "退下了", "告退", "我走了", "走啦", "先走",
        "晚安", "下次见", "下次聊", "先不聊", "不聊了", "先聊到这",
        "拜拜啦", "再见啦",
    };
    if (text == nullptr) {
        return false;
    }
    const std::string haystack(text);
    for (const char* keyword : kByeKeywords) {
        if (haystack.find(keyword) != std::string::npos) {
            return true;
        }
    }
    return false;
}

void NoteAssistantText(const char* text) {
    if (text == nullptr || text[0] == '\0') {
        return;
    }
    const PetMood mood = ReactionFromText(text);
    if (mood == PetMood::Idle) {
        return;
    }
    s_pending_reaction = mood;
    s_has_pending_reaction = true;
    ESP_LOGI(TAG, "reaction queued: %d", static_cast<int>(mood));
}

void RefreshVoiceUi() {
    auto& app = Application::GetInstance();
    if (!s_voice_enabled && app.IsDeviceActivated()) {
        app.SetVoiceUiDesired(true);
        s_voice_enabled = true;
        ESP_LOGI(TAG, "voice ui enabled on pet screen");
    }

    const DeviceState state = app.GetDeviceState();
    if (state == s_voice_state) {
        MaybeExpireTransient();
        UpdateBubble();
        return;
    }
    const DeviceState prev = s_voice_state;
    s_voice_state = state;
    if (state == kDeviceStateConnecting || state == kDeviceStateListening ||
        state == kDeviceStateSpeaking) {
        s_last_active_ms = lv_tick_get();
    }
    if (state == kDeviceStateSpeaking) {
        s_has_transient = false;
    }
    ApplyFace(VoiceMood());
    if (prev == kDeviceStateSpeaking && state != kDeviceStateSpeaking) {
        s_speak_end_ms = lv_tick_get();
        if (s_exit_after_speech) {
            s_exit_after_speech = false;
            if (state == kDeviceStateListening) {
                ESP_LOGI(TAG, "exit session after closing phrase");
                app.StopListening();
            }
        }
    }
    if (prev == kDeviceStateSpeaking && state != kDeviceStateSpeaking &&
        s_has_pending_reaction) {
        // 回答说完了，按回答内容做一个 3 秒左右的表情反应。
        ApplyTransientFace(s_pending_reaction, 3200);
        s_has_pending_reaction = false;
        s_exit_after_speech = false;
    }
    UpdateBubble();
    ESP_LOGI(TAG, "voice state -> %d", static_cast<int>(state));
}

void StartWorker(RequestKind kind);

void OnVoiceTick(lv_timer_t* /*timer*/) {
    auto& app = Application::GetInstance();
    if (!s_screen_active.load(std::memory_order_relaxed)) {
        return;
    }
    // 请求卡死时兜底，别让页面一直处于 busy。
    if (s_busy.load(std::memory_order_relaxed) &&
        lv_tick_elaps(s_last_active_ms) > 25000) {
        ESP_LOGW(TAG, "pet request timeout, clearing busy");
        s_busy.store(false, std::memory_order_release);
        // 超时兜底：保留已有缓存画面，给出可重试的提示（点宠物重试）。
        s_load_failed = true;
        if (s_load_retry_count < kMaxLoadAutoRetries &&
            s_load_retry_at_ms == 0) {
            s_load_retry_at_ms = lv_tick_get() + kLoadRetryIntervalMs;
        }
        if (s_screen_active.load(std::memory_order_relaxed)) {
            SetStatus(I18n::T("网络异常，点我重试"));
        }
    }
    // 有声音在放就说明会话还活着（比如工具调用期间状态会短暂回 Idle）。
    // 网络异常自动重试：最多 20 次、间隔 3 秒（用户仍可点气泡手动重试并重置预算）。
    if (s_load_failed && !s_busy.load(std::memory_order_relaxed) &&
        s_screen_active.load(std::memory_order_relaxed) &&
        s_load_retry_count < kMaxLoadAutoRetries &&
        s_load_retry_at_ms != 0 &&
        static_cast<int32_t>(lv_tick_get() - s_load_retry_at_ms) >= 0) {
        s_load_retry_count++;
        s_load_retry_at_ms = lv_tick_get() + kLoadRetryIntervalMs;
        SetStatus(I18n::T("正在加载…"));
        ESP_LOGI(TAG, "auto retry pet load (%d/%d)", s_load_retry_count,
                 kMaxLoadAutoRetries);
        StartWorker(RequestKind::Load);
    }
    if (!Application::GetInstance().GetAudioService().IsIdle()) {
        s_last_active_ms = lv_tick_get();
    }
    // 唤醒词自愈：录音、切换页面后偶发没恢复，空闲时补一次 start。
    if (s_voice_enabled && app.GetDeviceState() == kDeviceStateIdle &&
        !app.GetAudioService().IsWakeWordRunning() &&
        lv_tick_elaps(s_last_wakeword_check_ms) > 3000) {
        s_last_wakeword_check_ms = lv_tick_get();
        ESP_LOGW(TAG, "wake word lost, re-assert voice ui");
        app.SetVoiceUiDesired(true);
    }
    // 空闲满 15 秒自动入睡；有任何交互 s_last_active_ms 会被刷新而醒来
    if (!s_local_dormant && !VoiceOverrideActive() &&
        lv_tick_elaps(s_last_active_ms) >= kSleepAfterIdleMs) {
        s_local_dormant = true;
        s_base_mood = PetMood::Sleep;
        ApplyFace(PetMood::Sleep);
        UpdateBubble();
    }
    RefreshVoiceUi();
}

void StartVoiceUi() {
    s_voice_state = kDeviceStateUnknown;
    RefreshVoiceUi();
    if (s_voice_timer == nullptr) {
        s_voice_timer = lv_timer_create(OnVoiceTick, 300, nullptr);
    }
}

void StopVoiceUi() {
    if (s_voice_timer != nullptr) {
        lv_timer_delete(s_voice_timer);
        s_voice_timer = nullptr;
    }
    if (s_voice_enabled) {
        Application::GetInstance().SetVoiceUiDesired(false);
        s_voice_enabled = false;
    }
    s_voice_state = kDeviceStateUnknown;
}

const char* MoodText(const PetState& state) {
    if (!state.hatched) {
        return I18n::T("复习英语，攒够 3 粮就能孵化");
    }
    // 喂食功能尚未开放：暂时不展示饿了喂粮食这类提示，避免出现无法完成的操作。
    // （后续上线喂食后再恢复 state.satiety / state.dormant 的提示。）
    return nullptr;
}

// 对话框唯一的文案出口：AI 回复 > 临时状态 > 宠物心情 > 唤醒提示。
void UpdateBubble() {
    if (s_ui.bubble_card == nullptr || s_ui.bubble == nullptr) {
        return;
    }
    if (s_voice_state == kDeviceStateConnecting) {
        SetSubtitle(I18n::T("连接中..."), kColorSubtle);
        return;
    }
    if (s_voice_state == kDeviceStateListening) {
        // 对话期间恒定提示「我在听，请说」：用户在会话中思考停顿是正常的，
        // 不能因为安静 2.5 秒就改口说"唤起唤词"，那会被理解为会话已结束。
        SetSubtitle(I18n::T("我在听，请说"), kColorSubtle);
        return;
    }
    if (s_voice_state == kDeviceStateSpeaking) {
        // 说话中不要抢字幕：回复文本由 ShowAssistantText 直接写入。
        return;
    }
    if (s_bubble_reply) {
        if (static_cast<int32_t>(lv_tick_get() - s_reply_until_ms) < 0) {
            return;  // 回答还在展示期，别覆盖
        }
        s_bubble_reply = false;
    }
    if (!s_status_text.empty()) {
        SetSubtitle(s_status_text.c_str(), kColorText);
        return;
    }
    if (s_has_state) {
        const char* mood = MoodText(s_state);
        if (mood != nullptr && mood[0] != '\0') {
            SetSubtitle(mood, kColorText);
            return;
        }
    }
    // 唤醒提示只在真正安静下来之后才出现，避免会话中间的 Idle 闪一下。
    if (lv_tick_elaps(s_last_active_ms) < kWakeHintQuietMs) {
        return;
    }
    SetSubtitle(I18n::T("说「你好一丢」唤醒我"), kColorSubtle);
}

void SetState(const PetState& state) {
    s_state = state;
    s_has_state = true;

    // 睡着条件只由"多久没人理"决定（15 秒，用户明确要求，不用后端 dormant 字段）。
    const bool dormant_now =
        !VoiceOverrideActive() &&
        lv_tick_elaps(s_last_active_ms) >= kSleepAfterIdleMs;
    s_local_dormant = dormant_now;
    // 采纳 pet 分支：饿/待机不再用"思考"脸（斜眼观感差），只有睡/醒两态。
    const PetMood mood = dormant_now ? PetMood::Sleep : PetMood::Idle;
    const bool mood_changed = mood != s_base_mood;
    s_base_mood = mood;
    if (state.stage != s_stage) {
        s_stage = state.stage;
        BuildPetArt(s_stage.c_str());
        if (VoiceOverrideActive()) {
            ApplyFace(VoiceMood());
        }
    } else {
        ApplyFace(VoiceOverrideActive() ? VoiceMood() : mood);
    }
    if (mood_changed && s_screen_active.load(std::memory_order_relaxed)) {
        StartIdleMotion();
    }
    UpdateBubble();
}

void StopIdleTimer() {
    if (s_ui.idle_timer != nullptr) {
        lv_timer_delete(s_ui.idle_timer);
        s_ui.idle_timer = nullptr;
    }
    if (s_ui.blink_timer != nullptr) {
        lv_timer_delete(s_ui.blink_timer);
        s_ui.blink_timer = nullptr;
    }
    if (s_ui.wander_timer != nullptr) {
        lv_timer_delete(s_ui.wander_timer);
        s_ui.wander_timer = nullptr;
    }
    if (s_ui.stomp_timer != nullptr) {
        lv_timer_delete(s_ui.stomp_timer);
        s_ui.stomp_timer = nullptr;
    }
    StopSpeakFrames();
    s_blink_step = 0;
    s_has_transient = false;
    if (s_ui.body != nullptr) {
        lv_anim_delete(s_ui.body, nullptr);
    }
    if (s_ui.core != nullptr) {
        lv_anim_delete(s_ui.core, nullptr);
    }
}

// 进程重启后第一次进入一丢页时，先用上次的宠物快照占位，网络刷新在后台进行，
// 避免开机后首次进入要空等 1~2 秒的网络请求。
constexpr const char* kStateCacheNs = "pet_cache";
constexpr const char* kStateCacheKey = "state";
constexpr const char* kStateCacheVer = "v1";

std::string SerializeState(const PetState& st) {
    char nums[256];
    std::snprintf(nums, sizeof(nums),
                  "\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n%d\n",
                  st.food_balance, st.max_food, st.satiety, st.level, st.xp,
                  st.next_level_xp, st.xp_to_next, st.hatched ? 1 : 0,
                  st.dormant ? 1 : 0, st.hatch_food_required, st.today_earned,
                  st.daily_cap, st.reward_remembered, st.reward_forgotten);
    return std::string(kStateCacheVer) + "\n" + st.name + "\n" + st.mood +
           "\n" + st.stage + nums;
}

bool DeserializeState(const std::string& raw, PetState& out) {
    std::vector<std::string> parts;
    size_t pos = 0;
    while (parts.size() < 18) {
        size_t nl = raw.find('\n', pos);
        if (nl == std::string::npos) {
            parts.push_back(raw.substr(pos));
            break;
        }
        parts.push_back(raw.substr(pos, nl - pos));
        pos = nl + 1;
    }
    if (parts.size() < 18 || parts[0] != kStateCacheVer) {
        return false;
    }
    out.name = parts[1];
    out.mood = parts[2];
    out.stage = parts[3];
    auto num = [&parts](size_t i) { return std::atoi(parts[i].c_str()); };
    out.food_balance = num(4);
    out.max_food = num(5);
    out.satiety = num(6);
    out.level = num(7);
    out.xp = num(8);
    out.next_level_xp = num(9);
    out.xp_to_next = num(10);
    out.hatched = num(11) != 0;
    out.dormant = num(12) != 0;
    out.hatch_food_required = num(13);
    out.today_earned = num(14);
    out.daily_cap = num(15);
    out.reward_remembered = num(16);
    out.reward_forgotten = num(17);
    return true;
}

void LoadStateCache() {
    if (s_has_state) {
        return;
    }
    Settings settings(kStateCacheNs, true);
    const std::string raw = settings.GetString(kStateCacheKey, "");
    if (raw.empty()) {
        return;
    }
    PetState cached;
    if (!DeserializeState(raw, cached)) {
        return;
    }
    s_state = cached;
    s_has_state = true;
    ESP_LOGI(TAG, "pet state restored from cache (level=%d stage=%s)",
             cached.level, cached.stage.c_str());
}

void SaveStateCache(const PetState& st) {
    // Settings 第二参数 true = 可写（投递到 NVS writer 任务，不阻塞调用方）。
    Settings settings(kStateCacheNs, true);
    settings.SetString(kStateCacheKey, SerializeState(st));
}


bool IsEggStage() {
    return s_stage == "egg";
}

void AnimSetY(void* var, int32_t value) {
    lv_obj_set_y(static_cast<lv_obj_t*>(var), s_body_base_y + value);
}

void AnimSetX(void* var, int32_t value) {
    lv_obj_set_x(static_cast<lv_obj_t*>(var), s_body_base_x + value);
}

// 把上一段动作可能改过的旋转/缩放复原，避免动作被打断后一直歪着或变大。
void ResetBodyTransform() {
    lv_obj_t* body = s_ui.body;
    if (body == nullptr) {
        return;
    }
    lv_obj_set_style_transform_rotation(body, 0, LV_PART_MAIN);
    if (!IsEggStage()) {
        lv_obj_set_style_transform_scale(body, s_body_scale_base,
                                         LV_PART_MAIN);
    }
}

void StartIdleMotion() {
    lv_obj_t* body = s_ui.body;
    if (body == nullptr) {
        return;
    }

    lv_anim_delete(body, nullptr);
    lv_obj_set_x(body, s_body_base_x + s_walk_offset);
    lv_obj_set_y(body, s_body_base_y);
    lv_obj_set_style_transform_rotation(body, 0, LV_PART_MAIN);
    if (!IsEggStage()) {
        lv_obj_set_style_transform_scale(body, s_body_scale_base,
                                         LV_PART_MAIN);
    }

    if (s_mood == PetMood::Think) {
        // 思考状态保持静态，减少持续重绘。
        return;
    }

    // 普通待机只保留一种轻微上下呼吸，位移不超过 2 像素。
    const bool slow = IsEggStage() || s_mood == PetMood::Sleep;
    lv_anim_t anim;
    lv_anim_init(&anim);
    lv_anim_set_var(&anim, body);
    lv_anim_set_exec_cb(&anim, AnimSetY);
    lv_anim_set_values(&anim, 0, -2);
    lv_anim_set_duration(&anim, slow ? 2200 : 1500);
    lv_anim_set_playback_duration(&anim, slow ? 2200 : 1500);
    lv_anim_set_repeat_count(&anim, LV_ANIM_REPEAT_INFINITE);
    lv_anim_set_path_cb(&anim, lv_anim_path_ease_in_out);
    lv_anim_start(&anim);
}

void RestartIdleAsync(void* arg) {
    auto* pet = static_cast<lv_obj_t*>(arg);
    if (pet == s_ui.body && s_screen_active.load(std::memory_order_relaxed)) {
        StartIdleMotion();
    }
}

void AnimSetRotation(void* var, int32_t value) {
    lv_obj_set_style_transform_rotation(static_cast<lv_obj_t*>(var), value,
                                        LV_PART_MAIN);
}

void AnimSetScale(void* var, int32_t value) {
    lv_obj_set_style_transform_scale(static_cast<lv_obj_t*>(var), value,
                                     LV_PART_MAIN);
}

void AnimSetScaleX(void* var, int32_t value) {
    lv_obj_set_style_transform_scale_x(static_cast<lv_obj_t*>(var), value,
                                       LV_PART_MAIN);
}

// 所有小动作结束后统一回位：位置、旋转、缩放、表情、呼吸。
void FinishMotion(lv_anim_t* finished) {
    auto* pet = static_cast<lv_obj_t*>(lv_anim_get_user_data(finished));
    if (pet == nullptr) {
        return;
    }
    lv_obj_set_x(pet, s_body_base_x + s_walk_offset);
    lv_obj_set_y(pet, s_body_base_y);
    lv_obj_set_style_transform_rotation(pet, 0, LV_PART_MAIN);
    if (!IsEggStage()) {
        lv_obj_set_style_transform_scale(pet, s_body_scale_base, LV_PART_MAIN);
    }
    if (pet == s_ui.body &&
        s_screen_active.load(std::memory_order_relaxed)) {
        // 动作结束回到当前该显示的表情：瞬时表情（点按开心等）不被盖掉。
        ApplyFace(VoiceOverrideActive()
                      ? VoiceMood()
                      : (s_has_transient ? s_transient_face : s_base_mood));
        lv_async_call(RestartIdleAsync, pet);
    }
}

// 原地向上弹一下（腿）。
void PlayPetRoll() {
    lv_obj_t* body = s_ui.body;
    if (body == nullptr) {
        return;
    }
    lv_anim_delete(body, nullptr);

    lv_anim_t anim;
    lv_anim_init(&anim);
    lv_anim_set_var(&anim, body);
    lv_anim_set_user_data(&anim, body);
    lv_anim_set_exec_cb(&anim, AnimSetY);
    lv_anim_set_values(&anim, 0, -10);
    lv_anim_set_duration(&anim, 160);
    lv_anim_set_playback_duration(&anim, 160);
    lv_anim_set_playback_delay(&anim, 40);
    lv_anim_set_path_cb(&anim, lv_anim_path_ease_in_out);
    lv_anim_set_completed_cb(&anim, FinishMotion);
    lv_anim_start(&anim);
}

// 跺脚：左右脚分开交替抬起来，脚落地时身体跟着沉一下。
void EndStomp() {
    if (s_ui.stomp_timer != nullptr) {
        lv_timer_delete(s_ui.stomp_timer);
        s_ui.stomp_timer = nullptr;
    }
    lv_obj_t* body = s_ui.body;
    if (body != nullptr) {
        lv_obj_set_y(body, s_body_base_y);
    }
    if (body == s_ui.body &&
        s_screen_active.load(std::memory_order_relaxed)) {
        ApplyFace(VoiceOverrideActive()
                      ? VoiceMood()
                      : (s_has_transient ? s_transient_face : s_base_mood));
        lv_async_call(RestartIdleAsync, body);
    }
}

void OnStompTick(lv_timer_t* /*timer*/) {
    lv_obj_t* body = s_ui.body;
    if (!s_screen_active.load(std::memory_order_relaxed) ||
        body == nullptr) {
        EndStomp();
        return;
    }
    ++s_stomp_phase;
    const bool left = (s_stomp_phase & 1) == 0;
    s_mood = left ? PetMood::StompL : PetMood::StompR;
    lv_image_set_src(body, PetImagePath(s_mood, false));
    lv_obj_set_y(body, s_body_base_y + (left ? -3 : 0));
    if (s_stomp_phase >= 6) {
        EndStomp();
    }
}

void PlayStomp() {
    lv_obj_t* body = s_ui.body;
    if (body == nullptr) {
        return;
    }
    lv_anim_delete(body, nullptr);
    ResetBodyTransform();
    s_stomp_phase = 0;
    if (s_ui.stomp_timer == nullptr) {
        s_ui.stomp_timer = lv_timer_create(OnStompTick, 140, nullptr);
    }
}

// 挥手：一只手平举，身体轻轻点两下头。
void PlayWave() {
    lv_obj_t* body = s_ui.body;
    if (body == nullptr) {
        return;
    }
    lv_anim_delete(body, nullptr);
    ResetBodyTransform();
    s_mood = PetMood::Wave;
    lv_image_set_src(body, PetImagePath(PetMood::Wave, false));

    lv_anim_t anim;
    lv_anim_init(&anim);
    lv_anim_set_var(&anim, body);
    lv_anim_set_user_data(&anim, body);
    lv_anim_set_exec_cb(&anim, AnimSetY);
    lv_anim_set_values(&anim, 0, -4);
    lv_anim_set_duration(&anim, 220);
    lv_anim_set_playback_duration(&anim, 220);
    lv_anim_set_repeat_count(&anim, 2);
    lv_anim_set_path_cb(&anim, lv_anim_path_ease_in_out);
    lv_anim_set_completed_cb(&anim, FinishMotion);
    lv_anim_start(&anim);
}

// 伸懒腰：两只手平举，身体跟着拔高。
void PlayStretch() {
    lv_obj_t* body = s_ui.body;
    if (body == nullptr || IsEggStage()) {
        return;
    }
    lv_anim_delete(body, nullptr);
    ResetBodyTransform();
    s_mood = PetMood::Stretch;
    lv_image_set_src(body, PetImagePath(PetMood::Stretch, false));

    lv_anim_t anim;
    lv_anim_init(&anim);
    lv_anim_set_var(&anim, body);
    lv_anim_set_user_data(&anim, body);
    lv_anim_set_exec_cb(&anim, AnimSetScale);
    lv_anim_set_values(&anim, s_body_scale_base, s_body_scale_base + 56);
    lv_anim_set_duration(&anim, 420);
    lv_anim_set_playback_duration(&anim, 420);
    lv_anim_set_playback_delay(&anim, 160);
    lv_anim_set_path_cb(&anim, lv_anim_path_ease_in_out);
    lv_anim_set_completed_cb(&anim, FinishMotion);
    lv_anim_start(&anim);
}

// 随机互动：在舞台内左右走动、无聊时打盹、偶尔好奇/思考。
void SleepNow() {
    s_has_transient = false;
    ApplyFace(PetMood::Sleep);
}

void WalkToRandom() {
    lv_obj_t* body = s_ui.body;
    if (body == nullptr) {
        return;
    }
    int32_t target = static_cast<int32_t>(esp_random() % 181) - 90;
    if (target > s_walk_offset - 30 && target < s_walk_offset + 30) {
        // 目标太近，走到另一侧才有“走过去”的感觉。
        target = s_walk_offset >= 0 ? -72 : 72;
    }
    const int32_t from = s_walk_offset;
    s_walk_offset = target;

    ResetBodyTransform();
    lv_anim_delete(body, AnimSetY);
    lv_anim_t anim;
    lv_anim_init(&anim);
    lv_anim_set_var(&anim, body);
    lv_anim_set_user_data(&anim, body);
    lv_anim_set_exec_cb(&anim, AnimSetX);
    lv_anim_set_values(&anim, from, target);
    lv_anim_set_duration(&anim,
                         700 + static_cast<uint32_t>(esp_random() % 500));
    lv_anim_set_path_cb(&anim, lv_anim_path_ease_in_out);
    lv_anim_set_completed_cb(&anim, [](lv_anim_t* finished) {
        auto* pet = static_cast<lv_obj_t*>(lv_anim_get_user_data(finished));
        if (pet == s_ui.body &&
            s_screen_active.load(std::memory_order_relaxed)) {
            StartIdleMotion();
        }
    });
    lv_anim_start(&anim);
}

// 点按：随机做一个小动作，不再顺手打开语音会话（语音只靠唤醒词）。
void PlayRandomReaction() {
    if (s_ui.stomp_timer != nullptr) {
        EndStomp();
    }
    ResetBodyTransform();
    const uint32_t roll = esp_random() % 100;
    if (roll < 20) {
        WalkToRandom();
    } else if (roll < 40) {
        PlayPetRoll();       // 跳一下
    } else if (roll < 58) {
        PlayWave();          // 一只手平举
    } else if (roll < 88) {
        ApplyTransientFace(PetMood::Heart, 1800);   // 爱心眼
        PlayPetRoll();
    } else if (roll < 97) {
        ApplyTransientFace(PetMood::Happy, 1600);
        PlayPetRoll();
    } else {
        ApplyTransientFace(PetMood::Wink, 2000);    // 眨一只眼
    }
}

void OnWanderTick(lv_timer_t* /*timer*/) {
    if (!s_screen_active.load(std::memory_order_relaxed) ||
        s_ui.body == nullptr || IsEggStage()) {
        return;
    }
    if (VoiceOverrideActive() || s_busy.load(std::memory_order_relaxed)) {
        return;
    }
    if (s_mood == PetMood::Speak || s_has_transient ||
        s_ui.stomp_timer != nullptr) {
        return;
    }
    if (s_mood == PetMood::Sleep) {
        return;  // 睡着就等点按或说话唤醒
    }
    const uint32_t idle_ms = lv_tick_elaps(s_last_active_ms);
    const uint32_t roll = esp_random() % 100;
    if (idle_ms > 180000 && roll < 12) {
        SleepNow();
        return;
    }
    if (roll < 35) {
        WalkToRandom();
        return;
    }
    if (roll < 50) {
        PlayWave();
        return;
    }
    if (roll < 62) {
        // 只给"好奇"（瞳孔居中）；"思考"会让眼睛偏到一侧，看着像斜眼。
        ApplyTransientFace(PetMood::Curious, 2600);
    }
}

void StartIdleTimer() {
    StartIdleMotion();
    if (s_ui.idle_timer == nullptr && !s_ui.use_image_art) {
        auto on_idle_tick = [](lv_timer_t*) {
            if (!s_screen_active.load(std::memory_order_relaxed) ||
                s_ui.left_eye == nullptr ||
                s_base_mood != PetMood::Idle ||
                s_mood == PetMood::Happy ||
                s_mood == PetMood::Celebrate) {
                return;
            }
            if (!Application::GetInstance().GetAudioService().IsIdle()) {
                ApplyFace(PetMood::Listen);
                return;
            }
            s_idle_phase = (s_idle_phase + 1) % 3;
            ApplyFace(s_idle_phase == 1
                          ? PetMood::Curious
                          : s_idle_phase == 2 ? PetMood::Think
                                              : PetMood::Idle);
        };
        s_ui.idle_timer = lv_timer_create(on_idle_tick, 6000, nullptr);
        if (s_ui.idle_timer != nullptr) {
            lv_timer_set_repeat_count(s_ui.idle_timer,
                                      LV_ANIM_REPEAT_INFINITE);
        }
    }
    if (s_ui.blink_timer == nullptr) {
        auto on_blink_tick = [](lv_timer_t* timer) {
            if (!s_screen_active.load(std::memory_order_relaxed) ||
                s_ui.body == nullptr || IsEggStage() ||
                s_mood == PetMood::Sleep || s_mood == PetMood::Happy ||
                s_mood == PetMood::Celebrate || s_mood == PetMood::Speak ||
                s_mood == PetMood::Wave || s_mood == PetMood::Stretch ||
                s_mood == PetMood::StompL || s_mood == PetMood::StompR) {
                s_blink_step = 0;
                lv_timer_set_period(timer, 4500);
                return;
            }
            if (s_blink_step == 0) {
                lv_image_set_src(s_ui.body, BlinkImagePath(0));
                s_blink_step = 1;
                lv_timer_set_period(timer, 90);
            } else if (s_blink_step == 1) {
                lv_image_set_src(s_ui.body, BlinkImagePath(1));
                s_blink_step = 2;
                lv_timer_set_period(timer, 90);
            } else {
                s_blink_step = 0;
                lv_image_set_src(s_ui.body,
                                 PetImagePath(s_mood, IsEggStage()));
                lv_timer_set_period(timer, 4500);
            }
        };
        s_ui.blink_timer = lv_timer_create(on_blink_tick, 4500, nullptr);
    }
    if (s_ui.wander_timer == nullptr && s_ui.use_image_art) {
        s_ui.wander_timer = lv_timer_create(OnWanderTick, 6000, nullptr);
    }
}

void OnBackClicked(lv_event_t* /*event*/);
void OnPetClicked(lv_event_t* /*event*/);
void OnBubbleClicked(lv_event_t* /*event*/);
void OnEggClicked(lv_event_t* /*event*/);
void OnSwipeBack();
void OnScreenUnloaded(lv_event_t* event);
void OnScreenDeleted(lv_event_t* event);
void StartWorker(RequestKind kind);

void BuildHeader(lv_obj_t* screen) {
    lv_obj_t* back = lv_button_create(screen);
    s_ui.back_btn = back;
    lv_obj_remove_style_all(back);
    lv_obj_set_size(back, 72, 72);
    lv_obj_set_pos(back, 16, 22);
    lv_obj_set_style_bg_opa(back, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(back, LV_OPA_TRANSP,
                            LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_set_style_radius(back, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_shadow_width(back, 0, LV_PART_MAIN);
    screen_swipe_back_ignore(back, true);
    lv_obj_add_event_cb(back, OnBackClicked, LV_EVENT_CLICKED, nullptr);
    // 返回键只保留点击区域，图标不显示。

    lv_obj_t* title = lv_label_create(screen);
    lv_label_set_text(title, I18n::T("我的一丢"));
    lv_obj_set_style_text_font(title, &font_puhui_30_4, LV_PART_MAIN);
    lv_obj_set_style_text_color(title, lv_color_hex(kColorText),
                                LV_PART_MAIN);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 24);
    screen_make_input_passive(title);

    // 右上角：蛋形应用入口，点开 6 个猫头鹰应用格。
    lv_obj_t* egg = lv_button_create(screen);
    s_ui.egg_btn = egg;
    lv_obj_remove_style_all(egg);
    // 图标只有 42px，点击区放大到 96px，避免每次都要精准点。
    lv_obj_set_size(egg, 96, 96);
    lv_obj_set_pos(egg, 620, 0);
    lv_obj_set_style_bg_opa(egg, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_bg_color(egg, lv_color_hex(0xFFFFFF),
                              LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(egg, LV_OPA_20, LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_set_style_radius(egg, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    screen_swipe_back_ignore(egg, true);
    lv_obj_add_event_cb(egg, OnEggClicked, LV_EVENT_CLICKED, nullptr);
    lv_obj_t* egg_icon = lv_image_create(egg);
    lv_image_set_src(egg_icon, "A:ic_pet_egg_icon.spng");
    lv_obj_remove_flag(egg_icon, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_center(egg_icon);
}

// ---------------------------------------------------------------------------
// 应用弹窗：6 个彩色猫头鹰头像，各自对应一个应用入口。
// ---------------------------------------------------------------------------
enum class MenuAction : uint8_t {
    None,
    English,
    Oral,
    Podcast,
    Checkin,
    Math,
    Plan,
};

struct MenuEntry {
    const char* icon;
    const char* label;
    MenuAction action;
};

const MenuEntry kMenuEntries[] = {
    {"A:ic_pet_head_word.spng", "单词丢", MenuAction::English},
    {"A:ic_pet_head_oral.spng", "口语丢", MenuAction::Oral},
    {"A:ic_pet_head_math.spng", "数学丢", MenuAction::Math},
    {"A:ic_pet_head_podcast.spng", "播客丢", MenuAction::Podcast},
    {"A:ic_pet_head_plan.spng", "计划丢", MenuAction::Plan},
    {"A:ic_pet_head_task.spng", "打卡丢", MenuAction::Checkin},
};

void CloseMenu() {
    if (s_ui.menu != nullptr) {
        lv_obj_delete(s_ui.menu);
        s_ui.menu = nullptr;
    }
    // 菜单是为了点开应用才暂停语音的；如果只是关掉菜单，就把语音恢复回来。
    if (s_voice_paused_for_menu) {
        s_voice_paused_for_menu = false;
        if (s_screen_active.load(std::memory_order_relaxed)) {
            StartVoiceUi();
        }
    }
}

// 弹窗是在自己的事件回调里关掉的，直接删父对象不安全，统一延后一拍。
void CloseMenuAsync(void* /*arg*/) {
    CloseMenu();
}

void OnMenuEntryClicked(lv_event_t* event) {
    const auto action = static_cast<MenuAction>(reinterpret_cast<uintptr_t>(
        lv_event_get_user_data(event)));
    // 要跳去别的应用了：不要恢复语音，交给页面 unload 收尾。
    s_voice_paused_for_menu = false;
    s_menu_wanted = true;
    lv_async_call(CloseMenuAsync, nullptr);
    switch (action) {
        case MenuAction::English:
            HomeScreen::RequestOpenEnglishFromCurrentScreen();
            break;
        case MenuAction::Oral:
            HomeScreen::RequestOpenOralFromCurrentScreen();
            break;
        case MenuAction::Podcast:
            HomeScreen::RequestOpenPodcastFromCurrentScreen();
            break;
        case MenuAction::Checkin:
            HomeScreen::RequestOpenModuleById("checkin");
            break;
        case MenuAction::Math:
            HomeScreen::RequestOpenModuleById("math");
            break;
        case MenuAction::Plan:
            HomeScreen::RequestOpenModuleById("plan");
            break;
        default:
            break;  // 数学 / 计划 还没开发
    }
}

void OnMenuBackdropClicked(lv_event_t* /*event*/) {
    // 用户自己点掉弹窗：以后返回就停在猫头鹰本体。
    s_menu_wanted = false;
    lv_async_call(CloseMenuAsync, nullptr);
}

void BuildMenu() {
    if (s_ui.menu != nullptr || s_ui.screen == nullptr) {
        return;
    }

    // 半透明遮罩：点空白处关闭弹窗。
    lv_obj_t* overlay = lv_obj_create(s_ui.screen);
    s_ui.menu = overlay;
    lv_obj_remove_style_all(overlay);
    lv_obj_set_pos(overlay, 0, 0);
    lv_obj_set_size(overlay, kPanelSize, kPanelSize);
    lv_obj_set_style_bg_color(overlay, lv_color_hex(0x000000), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(overlay, LV_OPA_60, LV_PART_MAIN);
    lv_obj_set_style_pad_all(overlay, 0, LV_PART_MAIN);
    lv_obj_remove_flag(overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(overlay, OnMenuBackdropClicked, LV_EVENT_CLICKED,
                        nullptr);

    lv_obj_t* panel = lv_obj_create(overlay);
    lv_obj_remove_style_all(panel);
    lv_obj_set_size(panel, 560, 304);
    lv_obj_center(panel);
    lv_obj_set_style_bg_color(panel, lv_color_hex(0x141C2E), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(panel, 28, LV_PART_MAIN);
    lv_obj_set_style_border_width(panel, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(panel, lv_color_hex(0x26324A),
                                  LV_PART_MAIN);
    lv_obj_set_style_pad_all(panel, 0, LV_PART_MAIN);
    lv_obj_remove_flag(panel, LV_OBJ_FLAG_SCROLLABLE);

    // 格子放大：图标区更好点中（原来 150x136 偏小，容易点空）。
    constexpr int32_t kCellW = 168;
    constexpr int32_t kCellH = 132;  // 图标 72 + 间距 6 + 文字 26 + 行间隔 28  // 图标 72 + 间距 6 + 文字 26，收紧空白
    constexpr int32_t kLeft = 28;
    // 上下留白对齐：格子上沿到面板顶 = 第二排文字到底边。
    constexpr int32_t kTop = 26;
    for (int i = 0; i < 6; ++i) {
        const int col = i % 3;
        const int row = i / 3;
        lv_obj_t* cell = lv_button_create(panel);
        lv_obj_remove_style_all(cell);
        lv_obj_set_pos(cell, kLeft + col * kCellW, kTop + row * kCellH);
        lv_obj_set_size(cell, kCellW, kCellH - 8);
        lv_obj_set_style_bg_opa(cell, LV_OPA_TRANSP, LV_PART_MAIN);
        lv_obj_set_style_bg_color(cell, lv_color_hex(0xFFFFFF),
                                  LV_PART_MAIN | LV_STATE_PRESSED);
        lv_obj_set_style_bg_opa(cell, LV_OPA_10,
                                LV_PART_MAIN | LV_STATE_PRESSED);
        lv_obj_set_style_radius(cell, 20, LV_PART_MAIN);
        screen_swipe_back_ignore(cell, true);
        lv_obj_add_event_cb(cell, OnMenuEntryClicked, LV_EVENT_CLICKED,
                            reinterpret_cast<void*>(static_cast<uintptr_t>(
                                kMenuEntries[i].action)));

        lv_obj_t* icon = lv_image_create(cell);
        lv_image_set_src(icon, kMenuEntries[i].icon);
        // spng 不支持运行时缩放（设 scale 会变空白），保持原始尺寸。
        lv_obj_align(icon, LV_ALIGN_TOP_MID, 0, 12);
        screen_make_input_passive(icon);
        lv_obj_add_flag(icon, LV_OBJ_FLAG_EVENT_BUBBLE);

        lv_obj_t* label = lv_label_create(cell);
        lv_label_set_text(label, I18n::T(kMenuEntries[i].label));
        lv_obj_set_style_text_font(label, &font_puhui_20_4, LV_PART_MAIN);
        lv_obj_set_style_text_color(label, lv_color_hex(0xCBD5E1),
                                    LV_PART_MAIN);
        // 标签紧贴图标下沿：图标与文字之间不再留大空隙（按实际图片高度算）
        lv_obj_update_layout(icon);
        const int32_t icon_h = lv_obj_get_height(icon);
        lv_obj_align(label, LV_ALIGN_TOP_MID, 0, 12 + icon_h + 6);
        screen_make_input_passive(label);
        lv_obj_add_flag(label, LV_OBJ_FLAG_EVENT_BUBBLE);
    }
}

// 调试用：远程打开"6 个丢"弹窗（截图验收 UI 时用）
void OpenMenuForDebug() {
    if (s_ui.screen == nullptr) {
        return;
    }
    BuildMenu();
}


void OnEggClicked(lv_event_t* /*event*/) {
    // 打开菜单时顺手把三个丢的接口焐热，点进去就不用等冷启动
    DeviceWarmup::WarmOnce();
    // 弹菜单前先停掉语音会话：唤醒态下会话占用比平时大，进应用前先释放。
    if (s_ui.menu == nullptr && s_voice_enabled) {
        StopVoiceUi();
        s_voice_paused_for_menu = true;
    }
    BuildMenu();
}

void BuildContent(lv_obj_t* screen) {
    // 不再套面板：宠物直接画在页面背景上，居中占满画面。
    s_ui.art = lv_obj_create(screen);
    lv_obj_remove_style_all(s_ui.art);
    lv_obj_set_pos(s_ui.art, 0, 0);
    lv_obj_set_size(s_ui.art, kPanelSize, kPanelSize);
    lv_obj_set_style_bg_opa(s_ui.art, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_ui.art, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_ui.art, 0, LV_PART_MAIN);
    lv_obj_add_flag(s_ui.art, LV_OBJ_FLAG_OVERFLOW_VISIBLE);
    lv_obj_remove_flag(s_ui.art, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_ui.art, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* hit = lv_obj_create(screen);
    lv_obj_remove_style_all(hit);
    lv_obj_set_pos(hit, 140, 140);
    lv_obj_set_size(hit, 440, 440);
    lv_obj_set_style_bg_opa(hit, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(hit, 0, LV_PART_MAIN);
    lv_obj_remove_flag(hit, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(hit, OnPetClicked, LV_EVENT_CLICKED, nullptr);

    // 对话框贴在页面底部，透明底，只有文字。
    s_ui.bubble_card = lv_obj_create(screen);
    lv_obj_t* bubble_card = s_ui.bubble_card;
    lv_obj_remove_style_all(bubble_card);
    // 提示文字贴近猫头鹰：原来 624 与猫头鹰底部(约515)之间空了约 120px，
    // 视觉上断开。上移到 556，间距约 40px。
    lv_obj_set_pos(bubble_card, 40, 596);  // 再下移 40px：原 556 离猫头鹰脚太近
    lv_obj_set_size(bubble_card, 640, 76);
    lv_obj_set_style_bg_opa(bubble_card, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(bubble_card, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(bubble_card, 0, LV_PART_MAIN);
    lv_obj_remove_flag(bubble_card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(bubble_card, LV_OBJ_FLAG_HIDDEN);
    // 加载失败时气泡就是"点我重试"的按钮；其余时候点击无副作用。
    screen_swipe_back_ignore(bubble_card, true);
    lv_obj_add_event_cb(bubble_card, OnBubbleClicked, LV_EVENT_CLICKED,
                        nullptr);

    s_ui.bubble = lv_label_create(bubble_card);
    lv_label_set_text(s_ui.bubble, "");
    lv_label_set_long_mode(s_ui.bubble, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_size(s_ui.bubble, 640, 76);
    lv_obj_set_style_text_font(s_ui.bubble, &font_puhui_20_4,
                               LV_PART_MAIN);
    lv_obj_set_style_text_color(s_ui.bubble, lv_color_hex(kColorText),
                                LV_PART_MAIN);
    lv_obj_set_style_text_align(s_ui.bubble, LV_TEXT_ALIGN_CENTER,
                                LV_PART_MAIN);
    lv_obj_align(s_ui.bubble, LV_ALIGN_TOP_MID, 0, 0);
    screen_make_input_passive(s_ui.bubble);
}

bool BeginRequest(RequestResult*& context) {
    bool expected = false;
    if (!s_busy.compare_exchange_strong(expected, true)) {
        delete context;
        return false;
    }
    context->session = CurrentSession();
    context->generation =
        s_request_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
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

const char* ErrorText(const RequestResult& result) {
    if (result.code == "E_EGG_NOT_HATCHED") {
        return I18n::T("宠物还在蛋里，请先孵化");
    }
    if (result.code == "E_NOT_ENOUGH_FOOD_FOR_HATCH") {
        return I18n::T("粮食不足，无法孵化");
    }
    if (result.code == "E_ALREADY_HATCHED") {
        return I18n::T("宠物已经孵化");
    }
    if (result.code == "E_NO_FOOD") {
        return I18n::T("粮食不足，去复习英语吧");
    }
    if (result.code == "E_NOT_HUNGRY") {
        return I18n::T("宠物还不饿");
    }
    if (!result.error.empty()) {
        return result.error.c_str();
    }
    return I18n::T("宠物服务暂时不可用");
}

void PostRequestResult(RequestResult* result) {
    if (lv_async_call(
            [](void* data) {
                std::unique_ptr<RequestResult> resolved(
                    static_cast<RequestResult*>(data));
                if (!IsCurrentRequest(*resolved)) {
                    return;
                }
                s_busy.store(false, std::memory_order_release);
                if (!resolved->success) {
                    if (resolved->kind == RequestKind::Load) {
                        // 失败保留缓存状态；账号类错误不自动重试，网络类错误在预算内
                        // 自动重试并显示“正在加载…”，预算耗尽才提示“点我重试”。
                        s_load_failed = true;
                        const bool account_issue =
                            resolved->error.find("未绑定") !=
                                std::string::npos ||
                            resolved->error.find("未授权") !=
                                std::string::npos;
                        if (account_issue) {
                            s_load_retry_count = kMaxLoadAutoRetries;
                            s_load_retry_at_ms = 0;
                            SetStatus(ErrorText(*resolved));
                        } else if (s_load_retry_count < kMaxLoadAutoRetries) {
                            s_load_retry_at_ms =
                                lv_tick_get() + kLoadRetryIntervalMs;
                            SetStatus(I18n::T("正在加载…"));
                        } else {
                            s_load_retry_at_ms = 0;
                            SetStatus(I18n::T("网络异常，点我重试"));
                        }
                        ESP_LOGW(TAG, "pet load failed: %s",
                                 resolved->error.c_str());
                    } else {
                        SetStatus(ErrorText(*resolved));
                    }
                    return;
                }
                s_load_failed = false;
                s_load_retry_count = 0;
                s_load_retry_at_ms = 0;
                SetStatus("");
                SetState(resolved->state);
            },
            result) != LV_RESULT_OK) {
        s_busy.store(false, std::memory_order_release);
        delete result;
    }
}

void StartWorker(RequestKind kind) {
    auto* context = new RequestResult{};
    context->kind = kind;
    if (!BeginRequest(context)) {
        return;
    }


    if (CreateWorkerTask(
            [](void* arg) {
                auto* result = static_cast<RequestResult*>(arg);
                result->success =
                    PetClient::Fetch(result->state, result->error);
                    if (result->success) {
                        SaveStateCache(result->state);
                    }
                PostRequestResult(result);
                FinishWorkerTask();
            },
            "pet_request", 8192, context) != pdPASS) {
        s_busy.store(false, std::memory_order_release);
        s_load_failed = true;
        delete context;
        if (s_load_retry_count < kMaxLoadAutoRetries) {
            s_load_retry_at_ms = lv_tick_get() + kLoadRetryIntervalMs;
        }
        SetStatus(I18n::T("宠物请求启动失败，点我重试"));
    }
}

void OnPetClicked(lv_event_t* /*event*/) {
    const uint32_t now = lv_tick_get();
    if (now - s_last_tap_ms < 400) {
        return;
    }
    s_last_tap_ms = now;
    s_last_active_ms = now;
    s_has_transient = false;
    // 正在说话时点身体 = 打断，不再叠一个动作。
    if (s_voice_state == kDeviceStateSpeaking) {
        ESP_LOGI(TAG, "tap while speaking -> abort speaking");
        Application::GetInstance().AbortSpeaking(kAbortReasonNone);
        UpdateBubble();
        return;
    }
    // 上次刷新失败时，点宠物当"重试"入口；成功前继续显示缓存。
    if (s_load_failed && !s_busy.load(std::memory_order_relaxed)) {
        s_load_failed = false;
        s_load_retry_count = 0;
        s_load_retry_at_ms = 0;
        SetStatus(I18n::T("正在刷新…"));
        StartWorker(RequestKind::Load);
        return;
    }
    Application::GetInstance().PlaySound(Lang::Sounds::OGG_POPUP);
    // 睡着时点一下先睁眼醒来，不要闭着眼睛做动作。
    if (s_mood == PetMood::Sleep) {
        ApplyTransientFace(PetMood::Curious, 2200);
        return;
    }
    // 点宠物只做随机互动（走动 / 弹跳 / 开心 / 好奇），不再开语音会话。
    PlayRandomReaction();
}

void OnBubbleClicked(lv_event_t* /*event*/) {
    if (!s_load_failed || s_busy.load(std::memory_order_relaxed)) {
        return;
    }
    s_load_failed = false;
    s_load_retry_count = 0;
    s_load_retry_at_ms = 0;
    s_last_active_ms = lv_tick_get();
    SetStatus(I18n::T("正在刷新…"));
    StartWorker(RequestKind::Load);
}

void ReturnHome() {
    s_session.fetch_add(1, std::memory_order_acq_rel);
    s_request_generation.fetch_add(1, std::memory_order_acq_rel);
    s_screen_active.store(false, std::memory_order_release);
    StopIdleTimer();

    HomeScreen::ClearCurrentModuleId();
    lv_obj_t* old_screen = lv_screen_active();
    lv_obj_t* target = s_return_screen;
    s_return_screen = nullptr;
    if (target == nullptr || target == old_screen) {
        target = HomeScreen::Create();
    }
    lv_screen_load(target);
    if (target == ChatScreen::CurrentScreen()) {
        ChatScreen::ResumeAfterTemporaryLeave();
    }
    if (old_screen != nullptr && old_screen != target) {
        lv_obj_delete_async(old_screen);
    }
}

void OnBackClicked(lv_event_t* /*event*/) {
    ReturnHome();
}

void OnSwipeBack() {
    ReturnHome();
}

void OnScreenUnloaded(lv_event_t* event) {
    lv_obj_t* target = static_cast<lv_obj_t*>(lv_event_get_target(event));
    if (target != s_bound_screen) {
        return;
    }
    s_screen_active.store(false, std::memory_order_release);
    s_busy.store(false, std::memory_order_release);
    s_load_failed = false;
    // 失败/加载提示不跨页面实例残留；下次进页面重新拉取时再按结果设置。
    s_status_text.clear();
    s_session.fetch_add(1, std::memory_order_acq_rel);
    s_request_generation.fetch_add(1, std::memory_order_acq_rel);
    StopVoiceUi();
    StopIdleTimer();
    CloseMenu();
}

void OnScreenDeleted(lv_event_t* event) {
    lv_obj_t* target = static_cast<lv_obj_t*>(lv_event_get_target(event));
    if (target != s_ui.screen) {
        return;
    }
    StopVoiceUi();
    StopIdleTimer();
    s_load_failed = false;
    s_status_text.clear();
    s_walk_offset = 0;
    s_has_pending_reaction = false;
    s_voice_paused_for_menu = false;
    s_ui = PetUi{};
    s_bound_screen = nullptr;
}

}  // namespace

lv_obj_t* PetScreen::Create(lv_obj_t* return_screen) {
    lv_obj_t* screen = lv_obj_create(nullptr);
    lv_obj_set_size(screen, kPanelSize, kPanelSize);
    lv_obj_set_style_bg_color(screen, lv_color_hex(kColorBg),
                              LV_PART_MAIN);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_pad_all(screen, 0, LV_PART_MAIN);
    lv_obj_set_style_border_width(screen, 0, LV_PART_MAIN);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);

    s_ui = PetUi{};
    s_ui.screen = screen;
    s_return_screen = return_screen;
    // 保留进程内最近一次成功获取的状态，重新进入时先显示缓存，
    // 再由 LifecycleCallback 异步刷新服务端数据。
    // 首次进入没有缓存时也先画猫头鹰，不要用蛋占位等接口。
    BuildHeader(screen);
    BuildContent(screen);
    // 进页面先给猫头鹰：只有服务端明确说还没孵化时才画蛋，
    // 接口慢的那几秒不要拿蛋当加载占位。
    const char* initial_stage = "chick";
    if (s_has_state) {
        if (!s_state.hatched) {
            initial_stage = "egg";
        } else if (!s_state.stage.empty()) {
            initial_stage = s_state.stage.c_str();
        }
    } else if (!s_stage.empty() && s_stage != "egg") {
        initial_stage = s_stage.c_str();
    }
    BuildPetArt(initial_stage);
    // 舞台是后建的，盖住了顶栏两个按钮的下沿，这里把它们提到最上层。
    if (s_ui.back_btn != nullptr) {
        lv_obj_move_foreground(s_ui.back_btn);
    }
    if (s_ui.egg_btn != nullptr) {
        lv_obj_move_foreground(s_ui.egg_btn);
    }
    UpdateBubble();

    s_bound_screen = screen;
    lv_obj_add_event_cb(screen, OnScreenUnloaded,
                        LV_EVENT_SCREEN_UNLOADED, nullptr);
    lv_obj_add_event_cb(screen, OnScreenDeleted, LV_EVENT_DELETE, nullptr);
    // 按需求取消右滑返回：只能点左上角返回键。
    return screen;
}

void PetScreen::LifecycleCallback(screen_lifecycle_event_t event) {
    if (event == SCREEN_LIFECYCLE_LOAD) {
        ESP_LOGI(TAG, "load: pet_screen");
        s_screen_active.store(true, std::memory_order_release);
        s_busy.store(false, std::memory_order_release);
        s_session.fetch_add(1, std::memory_order_acq_rel);
        s_request_generation.fetch_add(1, std::memory_order_acq_rel);
        // 进页时就把“安静计时”清零，唤醒提示可以立刻出现；
        // 一旦真的开始对话，时间戳会被语音事件刷新。
        // 进页面算"刚刚有过交互"：醒来状态，15 秒没人理才睡；
        // 唤醒提示由 idle 分支自己按 kWakeHintQuietMs 计时，不需要提前扣时间。
        s_last_active_ms = lv_tick_get();
        s_local_dormant = false;
        s_has_transient = false;
        s_has_pending_reaction = false;
        StartIdleTimer();
        // 先画进程内缓存（首屏占位），再每次进入页面都后台刷新一次；
        // 失败时保留缓存并提示"点我重试"（见 PostRequestResult / OnPetClicked）。
        LoadStateCache();
        if (s_has_state) {
            SetState(s_state);
        } else {
            SetStatus(I18n::T("正在加载…"));
        }
        s_load_failed = false;
        StartWorker(RequestKind::Load);
        // 从某个丢返回时，默认回到 6 个丢的弹窗，而不是猫头鹰本体。
        if (s_menu_wanted && s_ui.menu == nullptr) {
            BuildMenu();
        }
        // 放在 SetState 之后：语音提示会覆盖掉“加载中”等旧状态文案。
        StartVoiceUi();
    } else {
        ESP_LOGI(TAG, "unload: pet_screen");
        s_screen_active.store(false, std::memory_order_release);
        s_busy.store(false, std::memory_order_release);
        s_load_failed = false;
        s_status_text.clear();
        s_session.fetch_add(1, std::memory_order_acq_rel);
        s_request_generation.fetch_add(1, std::memory_order_acq_rel);
        // 从弹窗点进应用后，返回时还要停在那 6 格弹窗上，所以这里保留菜单。
        StopVoiceUi();
        StopIdleTimer();
    }
}

// ---------------------------------------------------------------------------
// 语音字幕入口：由 LVAdapterDisplay 在持有 esp_lv_adapter 锁后调用。
// ---------------------------------------------------------------------------
bool PetScreen::IsActive() {
    return s_bound_screen != nullptr &&
           s_screen_active.load(std::memory_order_relaxed);
}

void PetScreen::ShowUserText(const char* text) {
    // 对话中只显示 AI 的回答，用户说的话不显示；但用户说"退下/拜拜/先这样"时，
    // 本轮回复播完就结束会话回到待唤醒，不能等模型用词恰好命中关键词，
    // 否则会停在"我在听"但其实对端已经结束。
    if (!IsActive() || text == nullptr || text[0] == '\0') {
        return;
    }
    if (TextSaysGoodbye(text)) {
        s_exit_after_speech = true;
        ESP_LOGI(TAG, "user closing phrase detected, will exit after speech");
    }
}

void PetScreen::ShowAssistantText(const char* text) {
    if (!IsActive() || text == nullptr || text[0] == '\0') {
        return;
    }
    SetSubtitle(text, kColorText);
    s_status_text.clear();
    s_bubble_reply = true;
    s_reply_until_ms = lv_tick_get() + 9000;
    s_last_active_ms = lv_tick_get();
    // 说了"先歇着/有事再叫我"这类话：本轮说完就退出，不要再进聆听。
    if (TextSaysGoodbye(text)) {
        s_exit_after_speech = true;
        ESP_LOGI(TAG, "closing phrase detected, will exit after speech");
    }
    // 回答内容决定说话结束后播哪个表情（开心 / 好奇 / 思考 / 庆祝 / 犯困）。
    NoteAssistantText(text);
}

void PetScreen::ShowHint(const char* text) {
    if (!s_screen_active.load(std::memory_order_relaxed)) {
        return;
    }
    SetStatus(text != nullptr ? text : "");
    UpdateBubble();
}

void PetScreen::ClearText() {
    if (!IsActive()) {
        return;
    }
    SetSubtitle("", 0);
}

void PetScreen::DebugOpenMenu() { lv_async_call([](void*) { OpenMenuForDebug(); }, nullptr); }

void PetScreen::PlayMotionById(const char* motion) {
    if (motion == nullptr) {
        return;
    }
    auto* payload = new std::string(motion);
    if (lv_async_call(
            [](void* arg) {
                std::unique_ptr<std::string> name(
                    static_cast<std::string*>(arg));
                if (name == nullptr ||
                    !s_screen_active.load(std::memory_order_relaxed)) {
                    return;
                }
                const std::string& m = *name;
                if (m == "stomp") {
                    PlayStomp();
                } else if (m == "hop") {
                    PlayPetRoll();
                } else if (m == "wave") {
                    PlayWave();
                } else if (m == "stretch") {
                    PlayStretch();
                } else if (m == "sleep") {
                    SleepNow();
                } else if (m == "heart") {
                    ApplyTransientFace(PetMood::Heart, 2200);
                    PlayPetRoll();
                } else if (m == "wink") {
                    ApplyTransientFace(PetMood::Wink, 2000);
                }
                s_last_active_ms = lv_tick_get();
            },
            payload) != LV_RESULT_OK) {
        delete payload;
    }
}
