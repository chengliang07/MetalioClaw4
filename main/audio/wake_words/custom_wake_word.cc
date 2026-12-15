#include "custom_wake_word.h"
#include "audio_service.h"
#include "system_info.h"
#include "assets.h"

#include <esp_log.h>
#include <esp_heap_caps.h>
#include <esp_mn_iface.h>
#include <esp_mn_models.h>
#include <esp_mn_speech_commands.h>
#include <cJSON.h>
#include <chrono>
#include <new>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>


#define TAG "CustomWakeWord"


CustomWakeWord::CustomWakeWord()
    : wake_word_pcm_(), wake_word_opus_() {
}

// 释放唤醒词占用的全部资源（multinet 模型、编码任务栈、srmodel）。
//
// 真机实测：这一页每次进入都会 Initialize() 加载约 2.87MB PSRAM，而原来的
// Deinitialize() 是基类的空实现 —— 等于从不释放，进出十几次就把内存吃光。
// 这里把析构里的清理提取出来，Deinitialize() 与析构共用，且可重复调用。
void CustomWakeWord::Deinitialize() {
    running_ = false;
    deinitializing_.store(true, std::memory_order_release);
    // 先 join 编码任务：它直接引用 this 的成员（wake_word_mutex_/wake_word_opus_
    // 及 PCM 帧），必须先等它退出，再释放模型/缓冲，否则析构期间会踩已释放内存。
    // 正常情况下编码 2 秒 PCM 只需几十毫秒，这里留 5s 余量。
    for (int i = 0; i < 500 && encode_task_running_.load(std::memory_order_acquire); ++i) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (encode_task_running_.load(std::memory_order_acquire)) {
        ESP_LOGW(TAG, "Deinitialize: encode task still running after 5s");
    }

    if (multinet_model_data_ != nullptr) {
        if (multinet_ != nullptr) {
            multinet_->destroy(multinet_model_data_);
        }
        multinet_model_data_ = nullptr;
    }
    multinet_ = nullptr;
    mn_name_ = nullptr;

    // 只释放自己 esp_srmodel_init 的模型；上层传入的 models_list 归上层所有。
    if (models_owned_ && models_ != nullptr) {
        esp_srmodel_deinit(models_);
    }
    models_ = nullptr;
    models_owned_ = false;
}

CustomWakeWord::~CustomWakeWord() {
    Deinitialize();
}

void CustomWakeWord::ParseWakenetModelConfig() {
    // Read index.json
    auto& assets = Assets::GetInstance();
    void* ptr = nullptr;
    size_t size = 0;
    if (!assets.GetAssetData("index.json", ptr, size)) {
        ESP_LOGE(TAG, "Failed to read index.json");
        return;
    }
    cJSON* root = cJSON_ParseWithLength(static_cast<char*>(ptr), size);
    if (root == nullptr) {
        ESP_LOGE(TAG, "Failed to parse index.json");
        return;
    }
    cJSON* multinet_model = cJSON_GetObjectItem(root, "multinet_model");
    if (cJSON_IsObject(multinet_model)) {
        cJSON* language = cJSON_GetObjectItem(multinet_model, "language");
        cJSON* duration = cJSON_GetObjectItem(multinet_model, "duration");
        cJSON* threshold = cJSON_GetObjectItem(multinet_model, "threshold");
        cJSON* commands = cJSON_GetObjectItem(multinet_model, "commands");
        if (cJSON_IsString(language)) {
            language_ = language->valuestring;
        }
        if (cJSON_IsNumber(duration)) {
            duration_ = duration->valueint;
        }
        if (cJSON_IsNumber(threshold)) {
            threshold_ = threshold->valuedouble;
        }
        if (cJSON_IsArray(commands)) {
            for (int i = 0; i < cJSON_GetArraySize(commands); i++) {
                cJSON* command = cJSON_GetArrayItem(commands, i);
                if (cJSON_IsObject(command)) {
                    cJSON* command_name = cJSON_GetObjectItem(command, "command");
                    cJSON* text = cJSON_GetObjectItem(command, "text");
                    cJSON* action = cJSON_GetObjectItem(command, "action");
                    if (cJSON_IsString(command_name) && cJSON_IsString(text) && cJSON_IsString(action)) {
                        commands_.push_back({command_name->valuestring, text->valuestring, action->valuestring});
                        ESP_LOGI(TAG, "Command: %s, Text: %s, Action: %s", command_name->valuestring, text->valuestring, action->valuestring);
                    }
                }
            }
        }
    }
    cJSON_Delete(root);
}


bool CustomWakeWord::Initialize(AudioCodec* codec, srmodel_list_t* models_list) {
    if (codec == nullptr) {
        ESP_LOGE(TAG, "Initialize failed: codec is null");
        return false;
    }
    if (multinet_model_data_ != nullptr) {
        ESP_LOGW(TAG, "Initialize skipped: multinet already exists");
        return true;
    }
    deinitializing_.store(false, std::memory_order_release);
    codec_ = codec;
    commands_.clear();

    // models_ 只在首次获取；初始化失败时下面会清掉自有模型，重试时重新加载。
    if (models_ == nullptr) {
        if (models_list == nullptr) {
            language_ = "cn";
            models_ = esp_srmodel_init("model");
            models_owned_ = (models_ != nullptr);
        } else {
            models_ = models_list;
            models_owned_ = false;
            ParseWakenetModelConfig();
        }
    }
    // 失败回收：只释放自己 esp_srmodel_init 的模型；上层传入的 models_list 归上层。
    auto release_models_on_failure = [this]() {
        if (models_owned_ && models_ != nullptr) {
            esp_srmodel_deinit(models_);
        }
        models_ = nullptr;
        models_owned_ = false;
    };

#ifdef CONFIG_CUSTOM_WAKE_WORD
    // 正常启动时 application 会传入 model 分区模型列表，从而走 index.json 分支，
    // 里面可能还是旧命令词（例如"你好小智"）。这里统一以编译期配置为准，
    // 否则界面上显示"一丢"但实际叫不醒。
    language_ = "cn";
    threshold_ = CONFIG_CUSTOM_WAKE_WORD_THRESHOLD / 100.0f;
    commands_.clear();
    commands_.push_back({CONFIG_CUSTOM_WAKE_WORD, CONFIG_CUSTOM_WAKE_WORD_DISPLAY, "wake"});
#endif

    if (models_ == nullptr || models_->num == -1) {
        ESP_LOGE(TAG, "Failed to initialize wakenet model");
        release_models_on_failure();
        return false;
    }

    // 初始化 multinet (命令词识别)
    mn_name_ = esp_srmodel_filter(models_, ESP_MN_PREFIX, language_.c_str());
    if (mn_name_ == nullptr) {
        ESP_LOGW(TAG, "Language '%s' multinet not found, falling back to any multinet model", language_.c_str());
        mn_name_ = esp_srmodel_filter(models_, ESP_MN_PREFIX, NULL);
    }
    if (mn_name_ == nullptr) {
        ESP_LOGE(TAG, "Failed to initialize multinet, mn_name is nullptr");
        ESP_LOGI(TAG, "Please refer to https://pcn7cs20v8cr.feishu.cn/wiki/CpQjwQsCJiQSWSkYEvrcxcbVnwh to add custom wake word");
        release_models_on_failure();
        return false;
    }

    multinet_ = esp_mn_handle_from_name(mn_name_);
    if (multinet_ == nullptr) {
        ESP_LOGE(TAG, "Failed to get multinet handle for %s", mn_name_);
        mn_name_ = nullptr;
        release_models_on_failure();
        return false;
    }
    multinet_model_data_ = multinet_->create(mn_name_, duration_);
    if (multinet_model_data_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create multinet model %s", mn_name_);
        multinet_ = nullptr;
        release_models_on_failure();
        return false;
    }
    multinet_->set_det_threshold(multinet_model_data_, threshold_);
    esp_mn_commands_clear();
    for (int i = 0; i < commands_.size(); i++) {
        esp_mn_commands_add(i + 1, commands_[i].command.c_str());
    }
    esp_mn_commands_update();
    
    multinet_->print_active_speech_commands(multinet_model_data_);
    return true;
}

void CustomWakeWord::OnWakeWordDetected(std::function<void(const std::string& wake_word)> callback) {
    wake_word_detected_callback_ = callback;
}

void CustomWakeWord::Start() {
    running_ = true;
}

void CustomWakeWord::Stop() {
    running_ = false;
}

void CustomWakeWord::Feed(const std::vector<int16_t>& data) {
    if (multinet_model_data_ == nullptr || !running_) {
        return;
    }

    esp_mn_state_t mn_state;
    // If input channels is 2, we need to fetch the left channel data
    if (codec_->input_channels() == 2) {
        auto mono_data = std::vector<int16_t>(data.size() / 2);
        for (size_t i = 0, j = 0; i < mono_data.size(); ++i, j += 2) {
            mono_data[i] = data[j];
        }

        StoreWakeWordData(mono_data);
        mn_state = multinet_->detect(multinet_model_data_, const_cast<int16_t*>(mono_data.data()));
    } else {
        StoreWakeWordData(data);
        mn_state = multinet_->detect(multinet_model_data_, const_cast<int16_t*>(data.data()));
    }
    
    if (mn_state == ESP_MN_STATE_DETECTING) {
        return;
    } else if (mn_state == ESP_MN_STATE_DETECTED) {
        esp_mn_results_t *mn_result = multinet_->get_results(multinet_model_data_);
        for (int i = 0; i < mn_result->num && running_; i++) {
            ESP_LOGI(TAG, "Custom wake word detected: command_id=%d, string=%s, prob=%f", 
                    mn_result->command_id[i], mn_result->string, mn_result->prob[i]);
            auto& command = commands_[mn_result->command_id[i] - 1];
            if (command.action == "wake") {
                last_detected_wake_word_ = command.text;
                running_ = false;
                
                if (wake_word_detected_callback_) {
                    wake_word_detected_callback_(last_detected_wake_word_);
                }
                // 播放期打断：没有 AEC/VAD 可用时，唤醒词命中是唯一可靠的本地
                // “用户开口”信号。只在 SetBargeInVad 开启时通知上层。
                if (barge_in_vad_enabled_.load(std::memory_order_relaxed)) {
                    std::function<void()> barge_in_cb;
                    {
                        std::lock_guard<std::mutex> lock(barge_in_mutex_);
                        barge_in_cb = barge_in_vad_callback_;
                    }
                    if (barge_in_cb) {
                        barge_in_cb();
                    }
                }
            }
        }
        multinet_->clean(multinet_model_data_);
    } else if (mn_state == ESP_MN_STATE_TIMEOUT) {
        ESP_LOGD(TAG, "Command word detection timeout, cleaning state");
        multinet_->clean(multinet_model_data_);
    }
}

size_t CustomWakeWord::GetFeedSize() {
    if (multinet_model_data_ == nullptr) {
        return 0;
    }
    return multinet_->get_samp_chunksize(multinet_model_data_);
}

void CustomWakeWord::StoreWakeWordData(const std::vector<int16_t>& data) {
    std::lock_guard<std::mutex> lock(wake_word_mutex_);
    // store audio data to wake_word_pcm_
    wake_word_pcm_.push_back(data);
    // keep about 2 seconds of data, detect duration is 30ms (sample_rate == 16000, chunksize == 512)
    while (wake_word_pcm_.size() > 2000 / 30) {
        wake_word_pcm_.pop_front();
    }
}

void CustomWakeWord::SetBargeInVadCallback(std::function<void()> callback) {
    bool enabled = false;
    {
        std::lock_guard<std::mutex> lock(barge_in_mutex_);
        barge_in_vad_callback_ = std::move(callback);
        enabled = (barge_in_vad_callback_ != nullptr);
    }
    barge_in_vad_enabled_.store(enabled, std::memory_order_relaxed);
}

std::vector<std::vector<int16_t>> CustomWakeWord::TakeBargeInPreroll() {
    // 把最近缓存的唤醒词 PCM 帧整体取走（供打断时补发开头音频 / 直接丢弃）。
    std::lock_guard<std::mutex> lock(wake_word_mutex_);
    std::vector<std::vector<int16_t>> preroll;
    preroll.reserve(wake_word_pcm_.size());
    for (auto& frame : wake_word_pcm_) {
        preroll.emplace_back(std::move(frame));
    }
    wake_word_pcm_.clear();
    return preroll;
}

void CustomWakeWord::EncodeWakeWordData() {
    // 原实现复用一块静态栈 + 固定任务缓冲，且不等待上一次编码任务结束：
    // 连续唤醒或析构时可能踩栈/踩已释放内存；这里改为每次动态创建任务，
    // 启动前先等上一次任务退出，并把 PCM 帧整体搬走，避免与 Feed 并发读写。
    if (deinitializing_.load(std::memory_order_acquire)) {
        ESP_LOGW(TAG, "EncodeWakeWordData skipped: deinitializing");
        return;
    }
    for (int i = 0; i < 200 && encode_task_running_.load(std::memory_order_acquire); ++i) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (encode_task_running_.load(std::memory_order_acquire)) {
        ESP_LOGW(TAG, "Previous encode task still running, skip EncodeWakeWordData");
        return;
    }

    struct EncodeContext {
        CustomWakeWord* self;
        std::vector<std::vector<int16_t>> frames;
    };

    auto* ctx = new (std::nothrow) EncodeContext();
    if (ctx == nullptr) {
        ESP_LOGE(TAG, "Failed to allocate encode context");
        std::lock_guard<std::mutex> lock(wake_word_mutex_);
        wake_word_opus_.clear();
        wake_word_opus_.push_back(std::vector<uint8_t>());
        wake_word_cv_.notify_all();
        return;
    }
    ctx->self = this;
    {
        std::lock_guard<std::mutex> lock(wake_word_mutex_);
        ctx->frames.reserve(wake_word_pcm_.size());
        for (auto& pcm : wake_word_pcm_) {
            ctx->frames.emplace_back(std::move(pcm));
        }
        wake_word_pcm_.clear();
        wake_word_opus_.clear();
    }

    encode_task_running_.store(true, std::memory_order_release);
    const size_t stack_size = 4096 * 7;
    // 28KB 编码栈没必要占内部 RAM：优先放 PSRAM（同 AfeWakeWord），拿不到再退回
    // 内部 RAM。xTaskCreateWithCaps 创建的栈必须用 vTaskDeleteWithCaps 归还。
    auto encode_task = [](void* arg) {
        auto* ctx = static_cast<EncodeContext*>(arg);
        auto* self = ctx->self;
        {
            auto start_time = esp_timer_get_time();
            auto encoder = std::make_unique<OpusEncoderWrapper>(16000, 1, OPUS_FRAME_DURATION_MS);
            encoder->SetComplexity(0); // 0 is the fastest

            int packets = 0;
            for (auto& pcm : ctx->frames) {
                encoder->Encode(std::move(pcm), [self](std::vector<uint8_t>&& opus) {
                    std::lock_guard<std::mutex> lock(self->wake_word_mutex_);
                    self->wake_word_opus_.emplace_back(std::move(opus));
                    self->wake_word_cv_.notify_all();
                });
                packets++;
            }

            auto end_time = esp_timer_get_time();
            ESP_LOGI(TAG, "Encode wake word opus %d packets in %ld ms", packets, (long)((end_time - start_time) / 1000));

            std::lock_guard<std::mutex> lock(self->wake_word_mutex_);
            self->wake_word_opus_.push_back(std::vector<uint8_t>());
            self->wake_word_cv_.notify_all();
        }
        delete ctx;
        self->wake_word_encode_task_ = nullptr;
        self->encode_task_running_.store(false, std::memory_order_release);
        vTaskDeleteWithCaps(NULL);
    };
    BaseType_t created = xTaskCreateWithCaps(
        encode_task, "encode_wake_word", stack_size, ctx, 2,
        &wake_word_encode_task_, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (created != pdPASS) {
        ESP_LOGW(TAG, "psram encode stack alloc failed, fallback to internal");
        created = xTaskCreateWithCaps(
            encode_task, "encode_wake_word", stack_size, ctx, 2,
            &wake_word_encode_task_, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (created != pdPASS) {
        ESP_LOGE(TAG, "Failed to create wake word encode task");
        delete ctx;
        wake_word_encode_task_ = nullptr;
        encode_task_running_.store(false, std::memory_order_release);
        // 放结束哨兵，避免 GetWakeWordOpus 一直等到超时。
        std::lock_guard<std::mutex> lock(wake_word_mutex_);
        wake_word_opus_.push_back(std::vector<uint8_t>());
        wake_word_cv_.notify_all();
    }
}

bool CustomWakeWord::GetWakeWordOpus(std::vector<uint8_t>& opus) {
    std::unique_lock<std::mutex> lock(wake_word_mutex_);
    // 编码任务异常/被杀时不能让主事件循环永久阻塞；加 3s 超时并返回 false。
    if (!wake_word_cv_.wait_for(lock, std::chrono::milliseconds(3000), [this]() {
            return !wake_word_opus_.empty();
        })) {
        ESP_LOGW(TAG, "GetWakeWordOpus timed out");
        return false;
    }
    opus.swap(wake_word_opus_.front());
    wake_word_opus_.pop_front();
    return !opus.empty();
}
