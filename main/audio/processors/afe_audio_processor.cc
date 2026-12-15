#include "afe_audio_processor.h"
#include <cmath>
#include <esp_log.h>

#define PROCESSOR_RUNNING 0x01

#define TAG "AfeAudioProcessor"

AfeAudioProcessor::AfeAudioProcessor()
    : afe_data_(nullptr) {
    event_group_ = xEventGroupCreate();
}

bool AfeAudioProcessor::Initialize(AudioCodec* codec, int frame_duration_ms, srmodel_list_t* models_list) {
    if (codec == nullptr) {
        ESP_LOGE(TAG, "Initialize failed: codec is null");
        return false;
    }
    // 上一次 Deinitialize 若超时，fetch 任务可能还在销毁旧 AFE：必须等它确认完成，
    // 不能因为 afe_data_ 还非空就直接 return true 把“正在销毁”的实例当可用。
    if (!release_acked_.load(std::memory_order_acquire)) {
        ESP_LOGW(TAG, "Initialize: waiting for previous AFE release handshake");
        for (int i = 0; i < 200 && !release_acked_.load(std::memory_order_acquire); ++i) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        if (!release_acked_.load(std::memory_order_acquire)) {
            ESP_LOGE(TAG, "Initialize failed: previous AFE release not acknowledged");
            return false;
        }
    }
    codec_ = codec;
    frame_samples_ = frame_duration_ms * 16000 / 1000;

    // Pre-allocate output buffer capacity
    output_buffer_.reserve(frame_samples_);

    int ref_num = codec_->input_reference() ? 1 : 0;

    std::string input_format;
    for (int i = 0; i < codec_->input_channels() - ref_num; i++) {
        input_format.push_back('M');
    }
    for (int i = 0; i < ref_num; i++) {
        input_format.push_back('R');
    }

    srmodel_list_t *models = nullptr;
    if (models_list == nullptr) {
        models = esp_srmodel_init("model");
    } else {
        models = models_list;
    }

    char* ns_model_name = models != nullptr ? esp_srmodel_filter(models, ESP_NSNET_PREFIX, NULL) : nullptr;
    char* vad_model_name = models != nullptr ? esp_srmodel_filter(models, ESP_VADN_PREFIX, NULL) : nullptr;
    
    // 低成本档：真机实测语音会话（唤醒词+AEC+NS+Opus+TLS）一次吃掉约 190KB
    // 内部 RAM，剩 36KB 时 MQTT 的 TLS 就写不出去了（表现为全模块"发送失败"）。
    // LOW_COST 版本用更少内部缓冲；如回声/唤醒灵敏度变差，改回 HIGH_PERF 即可。
    afe_config_t* afe_config = afe_config_init(input_format.c_str(), NULL, AFE_TYPE_VC, AFE_MODE_LOW_COST);
    if (afe_config == nullptr) {
        ESP_LOGE(TAG, "Initialize failed: afe_config_init returned null");
        return false;
    }
    afe_config->aec_mode = AEC_MODE_SR_LOW_COST;
    // 打断开启时 AFE 与 TTS 同时运行。VAD 用最不敏感的档位，
    // 避免扬声器残留回声被当成用户说话而反复自打断。
    afe_config->vad_mode = VAD_MODE_3;
    afe_config->vad_min_noise_ms = 300;
    if (vad_model_name != nullptr) {
        afe_config->vad_model_name = vad_model_name;
    }

    if (ns_model_name != nullptr) {
        afe_config->ns_init = true;
        afe_config->ns_model_name = ns_model_name;
        // NET 模式要额外加载神经网络降噪模型；改成 WEBRTC 降噪省内部 RAM。
        afe_config->afe_ns_mode = AFE_NS_MODE_WEBRTC;
    } else {
        afe_config->ns_init = false;
    }

    afe_config->agc_init = false;
    afe_config->memory_alloc_mode = AFE_MEMORY_ALLOC_MORE_PSRAM;

    // AEC + VAD 均在创建时初始化；运行时动态启停会重分配 AFE 内部缓冲，
    // 在 P4 + PSRAM 上容易触发重启。
    afe_config->aec_init = true;
    afe_config->vad_init = true;

    bool created = false;
    {
        std::lock_guard<std::mutex> lock(afe_mutex_);
        if (afe_data_ != nullptr) {
            // 上面已确认没有挂起的释放请求：这是仍然存活的实例（重复 Initialize），
            // 保持幂等语义复用它；释放本次新建的 config。
            ESP_LOGW(TAG, "Initialize: AFE already alive, reuse existing instance");
            afe_config_free(afe_config);
            return true;
        }
        afe_iface_ = esp_afe_handle_from_config(afe_config);
        if (afe_iface_ != nullptr) {
            afe_data_ = afe_iface_->create_from_config(afe_config);
        }
        created = (afe_iface_ != nullptr && afe_data_ != nullptr);
        if (!created) {
            ESP_LOGE(TAG, "Initialize failed: AFE create_from_config failed");
            afe_data_ = nullptr;
            afe_iface_ = nullptr;
        }
        afe_config_free(afe_config);
    }
    if (!created) {
        return false;
    }

    // 任务只建一次：释放 AFE 后任务停在 PROCESSOR_RUNNING 上，重建时复用。
    if (task_handle_ == nullptr) {
        BaseType_t task_created = xTaskCreate([](void* arg) {
            auto this_ = (AfeAudioProcessor*)arg;
            this_->AudioProcessorTask();
            vTaskDelete(NULL);
        }, "audio_communication", 4096, this, 3, &task_handle_);
        if (task_created != pdPASS) {
            ESP_LOGE(TAG, "Initialize failed: cannot create audio processor task");
            task_handle_ = nullptr;
            DestroyAfe();
            return false;
        }
    }
    return true;
}

AfeAudioProcessor::~AfeAudioProcessor() {
    DestroyAfe();
    vEventGroupDelete(event_group_);
}

void AfeAudioProcessor::DestroyAfe() {
    std::lock_guard<std::mutex> lock(afe_mutex_);
    if (afe_data_ != nullptr) {
        if (afe_iface_ != nullptr) {
            afe_iface_->destroy(afe_data_);
        }
        afe_data_ = nullptr;
    }
    afe_iface_ = nullptr;
    release_requested_.store(false, std::memory_order_release);
}

bool AfeAudioProcessor::Deinitialize() {
    // 先停采集并清 buffer，再由 AFE 自己的 fetch 线程执行 destroy，避免 fetch 中途
    // 被释放。显式握手：fetch 任务处理 release_requested_ 后置 release_acked_ 确认，
    // 这里等到确认（而不是只看 afe_data_ 是否为空、到点就放弃）。
    Stop();
    if (task_handle_ == nullptr) {
        DestroyAfe();
        release_acked_.store(true, std::memory_order_release);
        return true;
    }
    {
        std::lock_guard<std::mutex> lock(afe_mutex_);
        if (afe_data_ == nullptr) {
            release_requested_.store(false, std::memory_order_release);
            release_acked_.store(true, std::memory_order_release);
            return true;
        }
    }
    release_acked_.store(false, std::memory_order_release);
    release_requested_.store(true, std::memory_order_release);
    // fetch_with_delay 最长 100ms + 任务轮询 50ms，正常 150ms 内完成；留 1s 余量。
    for (int i = 0; i < 100; ++i) {
        if (release_acked_.load(std::memory_order_acquire)) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    ESP_LOGW(TAG, "Deinitialize: AFE release handshake timed out");
    return false;
}

size_t AfeAudioProcessor::GetFeedSize() {
    std::lock_guard<std::mutex> lock(afe_mutex_);
    if (afe_data_ == nullptr || afe_iface_ == nullptr) {
        return 0;
    }
    return afe_iface_->get_feed_chunksize(afe_data_);
}

void AfeAudioProcessor::Feed(std::vector<int16_t>&& data) {
    std::lock_guard<std::mutex> lock(afe_mutex_);
    if (afe_data_ == nullptr || afe_iface_ == nullptr) {
        return;
    }
    // 回声诊断：累计输入麦克风与参考通道能量（1 秒打印一次）
    if (codec_ != nullptr && codec_->input_channels() >= 2) {
        for (size_t i = 0; i + 1 < data.size(); i += 2) {
            const int32_t mic = data[i];
            const int32_t ref = data[i + 1];
            diag_mic_sq_ += static_cast<uint64_t>(mic * mic);
            diag_ref_sq_ += static_cast<uint64_t>(ref * ref);
            diag_in_samples_++;
        }
        diag_frames_++;
    }
    afe_iface_->feed(afe_data_, data.data());
}

void AfeAudioProcessor::Start() {
    // 重新进入采集时清掉上一轮的 VAD/音频残留，避免旧状态立即触发打断。
    is_speaking_ = false;
    speech_frames_ = 0;
    output_buffer_.clear();
    {
        std::lock_guard<std::mutex> lock(afe_mutex_);
        if (afe_data_ == nullptr || afe_iface_ == nullptr) {
            ESP_LOGW(TAG, "Start ignored: AFE not initialized");
            return;
        }
        // 释放请求尚未完成时绝不能复用：fetch 任务随时会销毁它。让 Start 失败，
        // 上层保持“未初始化”并走 Initialize 的握手/重建重试路径。
        if (release_requested_.load(std::memory_order_acquire)) {
            ESP_LOGW(TAG, "Start ignored: AFE release pending");
            return;
        }
        afe_iface_->reset_buffer(afe_data_);
    }
    xEventGroupSetBits(event_group_, PROCESSOR_RUNNING);
}

void AfeAudioProcessor::SetEchoGate(bool enable) {
    echo_gate_ = enable;
    if (enable) {
        // 重新进入播放：前 60 帧（约 1 秒）只用于收敛回声基线，
        // 期间不判定打断，避免播放起始阶段被回声误触发。
        echo_gate_frames_ = 0;
        echo_baseline_ = 0.0f;
    }
}

void AfeAudioProcessor::Stop() {
    xEventGroupClearBits(event_group_, PROCESSOR_RUNNING);
    std::lock_guard<std::mutex> lock(afe_mutex_);
    if (afe_data_ != nullptr) {
        afe_iface_->reset_buffer(afe_data_);
    }
}

bool AfeAudioProcessor::IsRunning() {
    return xEventGroupGetBits(event_group_) & PROCESSOR_RUNNING;
}

void AfeAudioProcessor::OnOutput(std::function<void(std::vector<int16_t>&& data)> callback) {
    output_callback_ = callback;
}

void AfeAudioProcessor::OnVadStateChange(std::function<void(bool speaking)> callback) {
    vad_state_change_callback_ = callback;
}

void AfeAudioProcessor::AudioProcessorTask() {
    {
        std::lock_guard<std::mutex> lock(afe_mutex_);
        if (afe_iface_ != nullptr && afe_data_ != nullptr) {
            auto fetch_size = afe_iface_->get_fetch_chunksize(afe_data_);
            auto feed_size = afe_iface_->get_feed_chunksize(afe_data_);
            ESP_LOGI(TAG, "Audio communication task started, feed size: %d fetch size: %d",
                feed_size, fetch_size);
        }
    }

    while (true) {
        // 轮询间隔缩短到 50ms：Deinitialize 清运行位后能尽快进入释放分支。
        xEventGroupWaitBits(event_group_, PROCESSOR_RUNNING, pdFALSE, pdTRUE,
                            pdMS_TO_TICKS(50));
        if (release_requested_.load(std::memory_order_acquire)) {
            DestroyAfe();
            // 确认顺序：先清请求、再置 ack，Initialize 看到 ack 时 AFE 已销毁。
            release_acked_.store(true, std::memory_order_release);
            continue;
        }

        // 未在运行（idle / 语音处理已停）时不要 fetch：否则 AFE 会每 150ms 打
        // "Ringbuffer of AFE is empty" 告警并空转，白耗 CPU/电源。
        if ((xEventGroupGetBits(event_group_) & PROCESSOR_RUNNING) == 0) {
            continue;
        }

        const esp_afe_sr_iface_t* iface = nullptr;
        esp_afe_sr_data_t* data = nullptr;
        {
            std::lock_guard<std::mutex> lock(afe_mutex_);
            iface = afe_iface_;
            data = afe_data_;
        }
        if (iface == nullptr || data == nullptr) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        auto res = iface->fetch_with_delay(data, pdMS_TO_TICKS(100));
        if (release_requested_.load(std::memory_order_acquire)) {
            DestroyAfe();
            release_acked_.store(true, std::memory_order_release);
            continue;
        }
        if ((xEventGroupGetBits(event_group_) & PROCESSOR_RUNNING) == 0) {
            continue;
        }
        if (res == nullptr || res->ret_value == ESP_FAIL) {
            if (res != nullptr) {
                ESP_LOGI(TAG, "Error code: %d", res->ret_value);
            }
            continue;
        }

        if (res->data != nullptr && res->data_size > 0) {
            const int16_t* out = reinterpret_cast<const int16_t*>(res->data);
            const int out_samples = res->data_size / static_cast<int>(sizeof(int16_t));
            for (int i = 0; i < out_samples; ++i) {
                const int32_t v = out[i];
                diag_out_sq_ += static_cast<uint64_t>(v * v);
                diag_out_samples_++;
            }
        }
        if (diag_in_samples_ >= 16000) {
          if (diag_enabled_) {
            const uint32_t mic_rms = static_cast<uint32_t>(
                sqrt(static_cast<double>(diag_mic_sq_) / diag_in_samples_));
            const uint32_t ref_rms = static_cast<uint32_t>(
                sqrt(static_cast<double>(diag_ref_sq_) / diag_in_samples_));
            const uint32_t out_rms = diag_out_samples_ > 0
                ? static_cast<uint32_t>(
                      sqrt(static_cast<double>(diag_out_sq_) / diag_out_samples_))
                : 0;
            ESP_LOGI(TAG,
                     "echo diag: mic=%u ref=%u aec_out=%u vad=%d gate=%d peak=%d",
                     mic_rms, ref_rms, out_rms,
                     res->vad_state == VAD_SPEECH ? 1 : 0, last_gate_speech_,
                     static_cast<int>(echo_peak_ratio_));
            echo_peak_ratio_ = 0.0f;
          }
            diag_frames_ = 0;
            diag_mic_sq_ = 0;
            diag_ref_sq_ = 0;
            diag_in_samples_ = 0;
            diag_out_sq_ = 0;
            diag_out_samples_ = 0;
        }

        // 双讲门限：AEC 只能压掉约 9dB 回声，VAD 仍可能被残留回声触发。
        // 这里用回声基线做门限：只有明显高于当前回声电平的人声才算打断。
        bool speech = res->vad_state == VAD_SPEECH;
        last_gate_speech_ = speech ? 1 : 0;
        float frame_rms = 0.0f;
        if (echo_gate_ && res->data != nullptr && res->data_size > 0) {
            const int16_t* out = reinterpret_cast<const int16_t*>(res->data);
            const int count = res->data_size / static_cast<int>(sizeof(int16_t));
            uint64_t sum = 0;
            for (int i = 0; i < count; ++i) {
                sum += static_cast<uint64_t>(static_cast<int32_t>(out[i]) * out[i]);
            }
            frame_rms = sqrt(static_cast<double>(sum) / count);
            if (echo_gate_frames_ < 30) {
                // 收敛期：快速跟踪回声电平，期间一律不判定打断
                ++echo_gate_frames_;
                speech = false;
                echo_baseline_ = echo_baseline_ * 0.9f + frame_rms * 0.1f;
                if (echo_baseline_ < 100.0f) {
                    echo_baseline_ = 100.0f;
                }
            } else {
                const float ratio =
                    frame_rms / (echo_baseline_ > 1.0f ? echo_baseline_ : 1.0f);
                if (ratio > echo_peak_ratio_) {
                    echo_peak_ratio_ = ratio;
                }
                // 合成参考只能压约 9dB，残留回声仍可能触发 VAD。
                // 2.5 倍（约 +8dB）是"正常音量能打断"和"不被扬声器回声
                // 误触发"之间的折中，仍然只认持续人声。
                if (speech && ratio < 2.5f) {
                    speech = false;
                }
                if (!speech) {
                    // 快升慢降：跟上句子内重音，避免响音节突破门限
                    const float rate = frame_rms > echo_baseline_ ? 0.10f : 0.005f;
                    echo_baseline_ += (frame_rms - echo_baseline_) * rate;
                }
            }
        }

        // VAD state change：连续语音约 300ms 才上报，滤掉短促回声。
        if (vad_state_change_callback_) {
            if (speech) {
                if (speech_frames_ < 30) {
                    speech_frames_++;
                }
                if (!is_speaking_ && speech_frames_ >= 12) {
                    is_speaking_ = true;
                    vad_state_change_callback_(true);
                }
            } else if (res->vad_state == VAD_SILENCE && is_speaking_) {
                speech_frames_ = 0;
                is_speaking_ = false;
                vad_state_change_callback_(false);
            } else if (res->vad_state == VAD_SILENCE) {
                speech_frames_ = 0;
            }
        }

        if (output_callback_) {
            size_t samples = res->data_size / sizeof(int16_t);
            
            // Add data to buffer
            output_buffer_.insert(output_buffer_.end(), res->data, res->data + samples);
            
            // Output complete frames when buffer has enough data
            while (output_buffer_.size() >= frame_samples_) {
                if (output_buffer_.size() == frame_samples_) {
                    // If buffer size equals frame size, move the entire buffer
                    output_callback_(std::move(output_buffer_));
                    output_buffer_.clear();
                    output_buffer_.reserve(frame_samples_);
                } else {
                    // If buffer size exceeds frame size, copy one frame and remove it
                    output_callback_(std::vector<int16_t>(output_buffer_.begin(), output_buffer_.begin() + frame_samples_));
                    output_buffer_.erase(output_buffer_.begin(), output_buffer_.begin() + frame_samples_);
                }
            }
        }
    }
}

void AfeAudioProcessor::EnableDeviceAec(bool enable) {
    std::lock_guard<std::mutex> lock(afe_mutex_);
    if (afe_iface_ == nullptr || afe_data_ == nullptr) {
        ESP_LOGE(TAG, "EnableDeviceAec: AFE not initialized");
        return;
    }
    // AEC/VAD 已随实例常驻。这里只保留接口兼容，不再动态 enable/disable：
    // 动态切换会重分配 PSRAM 缓冲并导致重启。打断开关由上层决定是否
    // 使用 VAD 结果和上行门控。
    (void)enable;
}
