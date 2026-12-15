#include "audio_service.h"
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <cstring>
#include "board.h"
#include "application.h"

// 主事件循环的本地打断信号（定义见 application.cc）。AudioService 作为
// SetBargeInVad 的默认回调统一置位，避免各唤醒词实现各自依赖 Application 全局变量。
extern std::atomic<bool> g_barge_in_pending;
extern std::atomic<Application*> g_barge_in_app;

#if CONFIG_USE_AUDIO_PROCESSOR
#include "processors/afe_audio_processor.h"
#else
#include "processors/no_audio_processor.h"
#endif

#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32P4
#include "wake_words/afe_wake_word.h"
#include "wake_words/custom_wake_word.h"
#else
#include "wake_words/esp_wake_word.h"
#endif

#define TAG "AudioService"

namespace {
// 旧调用方直接 ReadAudioData 时使用的自动短租约窗口：帧长 60~100ms，
// 300ms 足够覆盖连续读麦，又能在停止读麦后较快把麦克风还给输入任务。
constexpr int64_t kDirectMicIdleUs = 300 * 1000;
}  // namespace


AudioService::AudioService() {
    event_group_ = xEventGroupCreate();
}

AudioService::~AudioService() {
    if (event_group_ != nullptr) {
        vEventGroupDelete(event_group_);
    }
}


void AudioService::Initialize(AudioCodec* codec) {
    codec_ = codec;
    codec_->Start();

    // 预分配 AEC 自供参考环形缓冲（2 秒），运行期不再扩容，避免读写竞争
    aec_ref_ring_.assign(32000, 0);

    /* Setup the audio codec */
    opus_decoder_ = std::make_unique<OpusDecoderWrapper>(codec->output_sample_rate(), 1, OPUS_FRAME_DURATION_MS);
    opus_encoder_ = std::make_unique<OpusEncoderWrapper>(16000, 1, OPUS_FRAME_DURATION_MS);
    opus_encoder_->SetComplexity(0);

    if (codec->input_sample_rate() != 16000) {
        input_resampler_.Configure(codec->input_sample_rate(), 16000);
        reference_resampler_.Configure(codec->input_sample_rate(), 16000);
    }

#if CONFIG_USE_AUDIO_PROCESSOR
    audio_processor_ = std::make_unique<AfeAudioProcessor>();
#else
    audio_processor_ = std::make_unique<NoAudioProcessor>();
#endif

    audio_processor_->OnOutput([this](std::vector<int16_t>&& data) {
        if (voice_upload_muted_) {
            // 回声诊断期间不上传任何麦克风数据，避免设备听到自己
            return;
        }
        if (barge_in_active_ && !voice_detected_ &&
            esp_timer_get_time() > voice_active_until_us_) {
            // TTS 播放期间不上传回声，但保留最后 300ms 作为打断预录，
            // 等 VAD 确认外部人声后补发，避免打断句子的开头被吃掉。
            {
                std::lock_guard<std::mutex> lock(preroll_mutex_);
                barge_in_preroll_samples_ += data.size();
                barge_in_preroll_.push_back(std::move(data));
                while (barge_in_preroll_samples_ > 4800 &&
                       !barge_in_preroll_.empty()) {
                    barge_in_preroll_samples_ -= barge_in_preroll_.front().size();
                    barge_in_preroll_.pop_front();
                }
            }
            return;
        }
        if (barge_in_active_ && voice_detected_ && !preroll_flushed_.exchange(true)) {
            std::deque<std::vector<int16_t>> preroll;
            {
                std::lock_guard<std::mutex> lock(preroll_mutex_);
                preroll.swap(barge_in_preroll_);
                barge_in_preroll_samples_ = 0;
            }
            for (auto& frame : preroll) {
                PushTaskToEncodeQueue(kAudioTaskTypeEncodeToSendQueue,
                                      std::move(frame));
            }
        }
        PushTaskToEncodeQueue(kAudioTaskTypeEncodeToSendQueue, std::move(data));
    });

    audio_processor_->OnVadStateChange([this](bool speaking) {
        voice_detected_ = speaking;
        // 语音结束后保留 400ms 尾巴，保证最后一个字能完整上行。
        voice_active_until_us_ = esp_timer_get_time() + 400000;
        if (callbacks_.on_vad_change) {
            callbacks_.on_vad_change(speaking);
        }
    });

    esp_timer_create_args_t audio_power_timer_args = {
        .callback = [](void* arg) {
            AudioService* audio_service = (AudioService*)arg;
            audio_service->CheckAndUpdateAudioPowerState();
        },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "audio_power_timer",
        .skip_unhandled_events = true,
    };
    esp_timer_create(&audio_power_timer_args, &audio_power_timer_);
}

void AudioService::Start() {
    service_stopped_ = false;
    xEventGroupClearBits(event_group_, AS_EVENT_AUDIO_TESTING_RUNNING | AS_EVENT_WAKE_WORD_RUNNING |
        AS_EVENT_AUDIO_PROCESSOR_RUNNING | AS_EVENT_ALL_TASKS_RUNNING);

    esp_timer_start_periodic(audio_power_timer_, 1000000);

#if CONFIG_USE_AUDIO_PROCESSOR
    /* Start the audio input task */
    xTaskCreatePinnedToCore([](void* arg) {
        AudioService* audio_service = (AudioService*)arg;
        audio_service->AudioInputTask();
        vTaskDelete(NULL);
    }, "audio_input", 2048 * 3, this, 8, &audio_input_task_handle_, 0);

    /* Start the audio output task */
    xTaskCreate([](void* arg) {
        AudioService* audio_service = (AudioService*)arg;
        audio_service->AudioOutputTask();
        vTaskDelete(NULL);
    }, "audio_output", 2048 * 2, this, 4, &audio_output_task_handle_);
#else
    /* Start the audio input task */
    xTaskCreate([](void* arg) {
        AudioService* audio_service = (AudioService*)arg;
        audio_service->AudioInputTask();
        vTaskDelete(NULL);
    }, "audio_input", 2048 * 2, this, 8, &audio_input_task_handle_);

    /* Start the audio output task */
    xTaskCreate([](void* arg) {
        AudioService* audio_service = (AudioService*)arg;
        audio_service->AudioOutputTask();
        vTaskDelete(NULL);
    }, "audio_output", 2048, this, 4, &audio_output_task_handle_);
#endif

    /* Start the opus codec task */
    xTaskCreate([](void* arg) {
        AudioService* audio_service = (AudioService*)arg;
        audio_service->OpusCodecTask();
        vTaskDelete(NULL);
    }, "opus_codec", 2048 * 13, this, 2, &opus_codec_task_handle_);
}

void AudioService::Stop() {
    esp_timer_stop(audio_power_timer_);
    service_stopped_ = true;
    xEventGroupSetBits(event_group_, AS_EVENT_AUDIO_TESTING_RUNNING |
        AS_EVENT_WAKE_WORD_RUNNING |
        AS_EVENT_AUDIO_PROCESSOR_RUNNING);

    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    audio_encode_queue_.clear();
    audio_decode_queue_.clear();
    audio_playback_queue_.clear();
    audio_testing_queue_.clear();
    audio_queue_cv_.notify_all();
}

bool AudioService::ReadAudioData(std::vector<int16_t>& data, int sample_rate, int samples) {
    if (codec_ == nullptr || samples <= 0) {
        return false;
    }
    const TaskHandle_t me = xTaskGetCurrentTaskHandle();
    const bool from_input_task =
        me == input_task_handle_active_.load(std::memory_order_acquire);
    if (!from_input_task) {
        // 兼容未调用 AcquireMicrophone 的既有录音页面：登记自动短租约，
        // AudioInputTask 看到近期有直接读麦就让出，不再和录音任务抢同一路 I2S。
        last_direct_read_us_.store(esp_timer_get_time(), std::memory_order_release);
    }
    // 串行化所有 I2S 读取：即使上层漏了租约/停输入，也不会两个任务同时读 codec。
    std::lock_guard<std::mutex> read_lock(codec_read_mutex_);
    if (from_input_task && DirectMicActive()) {
        // 直接录音任务正在占用麦克风：输入任务本轮让出（返回 false 后上层会短暂
        // 延时重试），避免把录音数据分走。
        return false;
    }

    if (!codec_->input_enabled()) {
        esp_timer_stop(audio_power_timer_);
        esp_timer_start_periodic(audio_power_timer_, AUDIO_POWER_CHECK_INTERVAL_MS * 1000);
        codec_->EnableInput(true);
    }

    if (codec_->input_sample_rate() != sample_rate) {
        data.resize(samples * codec_->input_sample_rate() / sample_rate * codec_->input_channels());
        if (!codec_->InputData(data)) {
            return false;
        }
        if (codec_->input_channels() == 2) {
            auto mic_channel = std::vector<int16_t>(data.size() / 2);
            auto reference_channel = std::vector<int16_t>(data.size() / 2);
            for (size_t i = 0, j = 0; i < mic_channel.size(); ++i, j += 2) {
                mic_channel[i] = data[j];
                reference_channel[i] = data[j + 1];
            }
            auto resampled_mic = std::vector<int16_t>(input_resampler_.GetOutputSamples(mic_channel.size()));
            auto resampled_reference = std::vector<int16_t>(reference_resampler_.GetOutputSamples(reference_channel.size()));
            input_resampler_.Process(mic_channel.data(), mic_channel.size(), resampled_mic.data());
            reference_resampler_.Process(reference_channel.data(), reference_channel.size(), resampled_reference.data());
            data.resize(resampled_mic.size() + resampled_reference.size());
            for (size_t i = 0, j = 0; i < resampled_mic.size(); ++i, j += 2) {
                data[j] = resampled_mic[i];
                data[j + 1] = resampled_reference[i];
            }
        } else {
            auto resampled = std::vector<int16_t>(input_resampler_.GetOutputSamples(data.size()));
            input_resampler_.Process(data.data(), data.size(), resampled.data());
            data = std::move(resampled);
        }
    } else {
        data.resize(samples * codec_->input_channels());
        if (!codec_->InputData(data)) {
            return false;
        }
    }

    // 自供 AEC 参考：把模组静音的 R 通道替换成设备自己播放过的 PCM，
    // 按设定延迟回放，让 AEC 有可对齐的参考信号。
    if (self_aec_ref_ && codec_->input_channels() == 2 && !aec_ref_ring_.empty()) {
        constexpr int64_t kRing = 32000;
        const uint32_t w = aec_ref_write_.load(std::memory_order_acquire);
        const int n = static_cast<int>(data.size() / 2);
        const int64_t delay = static_cast<int64_t>(aec_ref_delay_ms_.load()) * 16;
        const int64_t start = static_cast<int64_t>(w) - delay - n;
        for (int i = 0; i < n; ++i) {
            const int64_t idx = start + i;
            data[2 * i + 1] = (idx >= 0) ? aec_ref_ring_[idx % kRing] : 0;
        }
    }

    /* Update the last input time */
    last_input_time_ = std::chrono::steady_clock::now();
    debug_statistics_.input_count++;

#if CONFIG_USE_AUDIO_DEBUGGER
    // 音频调试：发送原始音频数据
    if (audio_debugger_ == nullptr) {
        audio_debugger_ = std::make_unique<AudioDebugger>();
    }
    audio_debugger_->Feed(data);
#endif

    return true;
}

bool AudioService::DirectMicActive() const {
    if (input_paused_.load(std::memory_order_acquire)) {
        return true;
    }
    const int64_t last = last_direct_read_us_.load(std::memory_order_acquire);
    if (last == 0) {
        return false;
    }
    return (esp_timer_get_time() - last) < kDirectMicIdleUs;
}

bool AudioService::AcquireMicrophone(const char* owner, int timeout_ms) {
    const int64_t deadline = esp_timer_get_time() +
        static_cast<int64_t>(timeout_ms > 0 ? timeout_ms : 0) * 1000;
    const TaskHandle_t me = xTaskGetCurrentTaskHandle();
    std::unique_lock<std::mutex> lock(mic_mutex_);
    while (mic_owner_ != nullptr && mic_owner_ != me) {
        if (esp_timer_get_time() >= deadline) {
            ESP_LOGW(TAG, "AcquireMicrophone(%s) timeout, held by %s",
                     owner != nullptr ? owner : "?",
                     mic_owner_name_.c_str());
            return false;
        }
        mic_cv_.wait_for(lock, std::chrono::milliseconds(10));
    }
    mic_owner_ = me;
    mic_owner_name_ = owner != nullptr ? owner : "direct";
    // 先挂起 AudioInputTask，再等它离开当前这次 ReadAudioData。
    input_paused_.store(true, std::memory_order_release);
    lock.unlock();

    for (;;) {
        {
            std::unique_lock<std::mutex> read_lock(codec_read_mutex_, std::try_to_lock);
            if (read_lock.owns_lock()) {
                // 当前没有读麦在进行；AudioInputTask 之后进入 ReadAudioData 时
                // 会看到 DirectMicActive() 并直接让出。
                break;
            }
        }
        if (esp_timer_get_time() >= deadline) {
            std::lock_guard<std::mutex> lk(mic_mutex_);
            ESP_LOGW(TAG, "AcquireMicrophone(%s): audio input did not yield in time",
                     mic_owner_name_.c_str());
            if (mic_owner_ == me) {
                mic_owner_ = nullptr;
                mic_owner_name_.clear();
                input_paused_.store(false, std::memory_order_release);
            }
            mic_cv_.notify_all();
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    return true;
}

void AudioService::ReleaseMicrophone(bool force) {
    const TaskHandle_t me = xTaskGetCurrentTaskHandle();
    bool released = false;
    {
        std::lock_guard<std::mutex> lock(mic_mutex_);
        if (mic_owner_ == me || force || mic_owner_ == nullptr) {
            if (mic_owner_ != nullptr && mic_owner_ != me) {
                ESP_LOGW(TAG, "ReleaseMicrophone(force): releasing %s",
                         mic_owner_name_.c_str());
            }
            mic_owner_ = nullptr;
            mic_owner_name_.clear();
            input_paused_.store(false, std::memory_order_release);
            released = true;
        } else {
            ESP_LOGW(TAG, "ReleaseMicrophone ignored: held by %s",
                     mic_owner_name_.c_str());
        }
    }
    if (released) {
        mic_cv_.notify_all();
    }
}

void AudioService::AudioInputTask() {
    xEventGroupSetBits(event_group_, AS_EVENT_INPUT_TASK_RUNNING);
    // 记录输入任务身份：ReadAudioData 据此区分“输入任务”和“直接录音调用方”。
    input_task_handle_active_.store(xTaskGetCurrentTaskHandle(), std::memory_order_release);
    while (true) {
        if (service_stopped_) {
            break;
        }
        // 有直接录音任务在占用麦克风时，输入任务不读 I2S，避免两任务分走同一路数据。
        if (DirectMicActive()) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        EventBits_t bits = xEventGroupWaitBits(event_group_, AS_EVENT_AUDIO_TESTING_RUNNING |
            AS_EVENT_WAKE_WORD_RUNNING | AS_EVENT_AUDIO_PROCESSOR_RUNNING,
            pdFALSE, pdFALSE, portMAX_DELAY);

        if (service_stopped_) {
            break;
        }
        if (DirectMicActive()) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        if (audio_input_need_warmup_) {
            audio_input_need_warmup_ = false;
            vTaskDelay(pdMS_TO_TICKS(120));
            continue;
        }

        /* Used for audio testing in NetworkConfiguring mode by clicking the BOOT button */
        if (bits & AS_EVENT_AUDIO_TESTING_RUNNING) {
            if (audio_testing_queue_.size() >= AUDIO_TESTING_MAX_DURATION_MS / OPUS_FRAME_DURATION_MS) {
                ESP_LOGW(TAG, "Audio testing queue is full, stopping audio testing");
                EnableAudioTesting(false);
                continue;
            }
            std::vector<int16_t> data;
            int samples = OPUS_FRAME_DURATION_MS * 16000 / 1000;
            if (ReadAudioData(data, 16000, samples)) {
                // If input channels is 2, we need to fetch the left channel data
                if (codec_->input_channels() == 2) {
                    auto mono_data = std::vector<int16_t>(data.size() / 2);
                    for (size_t i = 0, j = 0; i < mono_data.size(); ++i, j += 2) {
                        mono_data[i] = data[j];
                    }
                    data = std::move(mono_data);
                }
                PushTaskToEncodeQueue(kAudioTaskTypeEncodeToTestingQueue, std::move(data));
                continue;
            }
        }

        /* Feed the wake word */
        if (bits & AS_EVENT_WAKE_WORD_RUNNING) {
            int samples = 0;
            {
                std::lock_guard<std::mutex> lock(wake_word_mutex_);
                if (wake_word_initialized_ && wake_word_) {
                    samples = wake_word_->GetFeedSize();
                }
            }
            if (samples > 0) {
                std::vector<int16_t> data;
                if (ReadAudioData(data, 16000, samples)) {
                    std::lock_guard<std::mutex> lock(wake_word_mutex_);
                    if (wake_word_initialized_ && wake_word_) {
                        wake_word_->Feed(data);
                    }
                    continue;
                }
            }
            // AFE 正在销毁 / 读失败：勿 break 整任务，也勿忙等
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        /* Feed the audio processor */
        if (bits & AS_EVENT_AUDIO_PROCESSOR_RUNNING) {
            std::vector<int16_t> data;
            int samples = audio_processor_->GetFeedSize();
            if (samples > 0) {
                if (ReadAudioData(data, 16000, samples)) {
                    audio_processor_->Feed(std::move(data));
                    continue;
                }
            }
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        ESP_LOGE(TAG, "Should not be here, bits: %lx", bits);
        vTaskDelay(pdMS_TO_TICKS(50));
        continue;
    }

    xEventGroupClearBits(event_group_, AS_EVENT_INPUT_TASK_RUNNING);
    input_task_handle_active_.store(nullptr, std::memory_order_release);
    ESP_LOGW(TAG, "Audio input task stopped");
}

void AudioService::AudioOutputTask() {
    xEventGroupSetBits(event_group_, AS_EVENT_OUTPUT_TASK_RUNNING);
    // PlayPcm 整段流按 60ms 分块写 codec，复用同一块 chunk 缓冲。
    std::vector<int16_t> pcm_chunk;
    while (true) {
        std::unique_lock<std::mutex> lock(audio_queue_mutex_);
        audio_queue_cv_.wait(lock, [this]() { return !audio_playback_queue_.empty() || service_stopped_; });
        if (service_stopped_) {
            break;
        }

        auto task = std::move(audio_playback_queue_.front());
        audio_playback_queue_.pop_front();
        audio_queue_cv_.notify_all();
        lock.unlock();

        if (!codec_->output_enabled()) {
            esp_timer_stop(audio_power_timer_);
            esp_timer_start_periodic(audio_power_timer_, AUDIO_POWER_CHECK_INTERVAL_MS * 1000);
            codec_->EnableOutput(true);
        }
        // PlayPcm 整段流：一个任务持有一整段 PCM（最长约 60s / 1.9MB PSRAM），
        // 这里按 60ms 分块写 codec，既有实时节流（codec 写阻塞），又不再生成
        // 约 1000 个队列任务。新 PlayPcm / ClearPlaybackQueue 会递增 generation，
        // 旧段在下一块（≤60ms）自行停止。
        if (task->type == kAudioTaskTypePlayPcmStream) {
            const uint32_t stream_gen = task->stream_generation;
            const int out_rate = codec_->output_sample_rate();
            const size_t chunk_samples =
                out_rate > 0 ? static_cast<size_t>(out_rate) * 60 / 1000 : 0;
            if (chunk_samples == 0 ||
                stream_gen != pcm_stream_generation_.load(std::memory_order_acquire)) {
                continue;
            }
            pcm_stream_active_.store(true, std::memory_order_release);
            pcm_chunk.reserve(chunk_samples);
            for (size_t off = 0; off < task->pcm.size(); off += chunk_samples) {
                if (service_stopped_ ||
                    stream_gen != pcm_stream_generation_.load(std::memory_order_acquire)) {
                    break;
                }
                const size_t count = std::min(chunk_samples, task->pcm.size() - off);
                pcm_chunk.assign(task->pcm.begin() + static_cast<long>(off),
                                 task->pcm.begin() + static_cast<long>(off + count));
                codec_->OutputData(pcm_chunk);
                // 自供 AEC 参考：PlayPcm 的录音回放同样要进参考环，避免 AEC 把它当人声。
                if (self_aec_ref_ && !aec_ref_ring_.empty()) {
                    constexpr uint32_t kRing = 32000;
                    uint32_t w = aec_ref_write_.load(std::memory_order_relaxed);
                    for (int16_t sample : pcm_chunk) {
                        aec_ref_ring_[w % kRing] = sample;
                        ++w;
                    }
                    aec_ref_write_.store(w, std::memory_order_release);
                }
                last_output_time_ = std::chrono::steady_clock::now();
                debug_statistics_.playback_count++;
            }
            pcm_stream_active_.store(false, std::memory_order_release);
            continue;
        }
        if (task->generation != 0 &&
            task->generation != playback_generation_.load(std::memory_order_relaxed)) {
            continue;
        }
        codec_->OutputData(task->pcm);

        // 服务端 AEC：记录这一帧下行音频的播放时间戳（FIFO，供上行帧对齐）
        if (task->timestamp > 0) {
            std::lock_guard<std::mutex> ts_lock(audio_queue_mutex_);
            if (timestamp_queue_.size() >= 3) {
                timestamp_queue_.pop_front();
            }
            timestamp_queue_.push_back(task->timestamp);
        }

        // 自供 AEC 参考：记录实际播放的 PCM。延迟固定使用已验证的最佳值。
        if (self_aec_ref_ && !task->pcm.empty()) {
            constexpr uint32_t kRing = 32000;
            uint32_t w = aec_ref_write_.load(std::memory_order_relaxed);
            for (int16_t sample : task->pcm) {
                aec_ref_ring_[w % kRing] = sample;
                ++w;
            }
            aec_ref_write_.store(w, std::memory_order_release);
        }

        /* Update the last output time */
        last_output_time_ = std::chrono::steady_clock::now();
        debug_statistics_.playback_count++;
    }

    xEventGroupClearBits(event_group_, AS_EVENT_OUTPUT_TASK_RUNNING);
    ESP_LOGW(TAG, "Audio output task stopped");
}

void AudioService::OpusCodecTask() {
    xEventGroupSetBits(event_group_, AS_EVENT_CODEC_TASK_RUNNING);
    while (true) {
        std::unique_lock<std::mutex> lock(audio_queue_mutex_);
        audio_queue_cv_.wait(lock, [this]() {
            return service_stopped_ ||
                (!audio_encode_queue_.empty() && audio_send_queue_.size() < MAX_SEND_PACKETS_IN_QUEUE) ||
                (!audio_decode_queue_.empty() && audio_playback_queue_.size() < MAX_PLAYBACK_TASKS_IN_QUEUE);
        });
        if (service_stopped_) {
            break;
        }

        /* Decode the audio from decode queue */
        if (!audio_decode_queue_.empty() && audio_playback_queue_.size() < MAX_PLAYBACK_TASKS_IN_QUEUE) {
            auto packet = std::move(audio_decode_queue_.front());
            audio_decode_queue_.pop_front();
            audio_queue_cv_.notify_all();
            lock.unlock();

            auto task = std::make_unique<AudioTask>();
            task->type = kAudioTaskTypeDecodeToPlaybackQueue;
            task->timestamp = packet->timestamp;
            task->generation = packet->generation;

            bool decoded = false;
            {
                // 与 ResetDecoder()/SetDecodeSampleRate() 互斥：避免另一线程重建
                // opus_decoder_ 或 ResetState 时这里正在 Decode（空指针/UAF/状态错乱）。
                // 注意：本锁必须在重新获取 audio_queue_mutex_ 之前释放，保持锁序为
                // audio_queue_mutex_ -> decoder_mutex_，避免与 ResetDecoder() 死锁。
                std::lock_guard<std::recursive_mutex> dec_lock(decoder_mutex_);
                SetDecodeSampleRate(packet->sample_rate, packet->frame_duration);
                if (opus_decoder_->Decode(std::move(packet->payload), task->pcm)) {
                    // Resample if the sample rate is different
                    if (opus_decoder_->sample_rate() != codec_->output_sample_rate()) {
                        int target_size = output_resampler_.GetOutputSamples(task->pcm.size());
                        std::vector<int16_t> resampled(target_size);
                        output_resampler_.Process(task->pcm.data(), task->pcm.size(), resampled.data());
                        task->pcm = std::move(resampled);
                    }
                    decoded = true;
                }
            }
            if (decoded) {
                lock.lock();
                if (task->generation != 0 &&
                    task->generation !=
                        playback_generation_.load(std::memory_order_relaxed)) {
                    continue;
                }
                audio_playback_queue_.push_back(std::move(task));
                audio_queue_cv_.notify_all();
            } else {
                ESP_LOGE(TAG, "Failed to decode audio");
                lock.lock();
            }
            debug_statistics_.decode_count++;
        }
        
        /* Encode the audio to send queue */
        if (!audio_encode_queue_.empty() && audio_send_queue_.size() < MAX_SEND_PACKETS_IN_QUEUE) {
            auto task = std::move(audio_encode_queue_.front());
            audio_encode_queue_.pop_front();
            audio_queue_cv_.notify_all();
            lock.unlock();

            auto packet = std::make_unique<AudioStreamPacket>();
            packet->generation = playback_generation_.load(std::memory_order_relaxed);
            packet->frame_duration = OPUS_FRAME_DURATION_MS;
            packet->sample_rate = 16000;
            packet->timestamp = task->timestamp;
            if (!opus_encoder_->Encode(std::move(task->pcm), packet->payload)) {
                ESP_LOGE(TAG, "Failed to encode audio");
                continue;
            }

            if (task->type == kAudioTaskTypeEncodeToSendQueue) {
                {
                    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
                    audio_send_queue_.push_back(std::move(packet));
                }
                if (callbacks_.on_send_queue_available) {
                    callbacks_.on_send_queue_available();
                }
            } else if (task->type == kAudioTaskTypeEncodeToTestingQueue) {
                std::lock_guard<std::mutex> lock(audio_queue_mutex_);
                audio_testing_queue_.push_back(std::move(packet));
            }
            debug_statistics_.encode_count++;
            lock.lock();
        }
    }

    xEventGroupClearBits(event_group_, AS_EVENT_CODEC_TASK_RUNNING);
    ESP_LOGW(TAG, "Opus codec task stopped");
}

void AudioService::SetDecodeSampleRate(int sample_rate, int frame_duration) {
    std::lock_guard<std::recursive_mutex> dec_lock(decoder_mutex_);
    if (opus_decoder_ != nullptr && opus_decoder_->sample_rate() == sample_rate &&
        opus_decoder_->duration_ms() == frame_duration) {
        return;
    }

    opus_decoder_.reset();
    opus_decoder_ = std::make_unique<OpusDecoderWrapper>(sample_rate, 1, frame_duration);

    auto codec = Board::GetInstance().GetAudioCodec();
    if (opus_decoder_->sample_rate() != codec->output_sample_rate()) {
        ESP_LOGI(TAG, "Resampling audio from %d to %d", opus_decoder_->sample_rate(), codec->output_sample_rate());
        output_resampler_.Configure(opus_decoder_->sample_rate(), codec->output_sample_rate());
    }
}

void AudioService::PushTaskToEncodeQueue(AudioTaskType type, std::vector<int16_t>&& pcm) {
    auto task = std::make_unique<AudioTask>();
    task->type = type;
    task->pcm = std::move(pcm);
    
    /* Push the task to the encode queue */
    std::unique_lock<std::mutex> lock(audio_queue_mutex_);
    // 服务端 AEC：上行帧按 FIFO 取当前下行播放时间戳，供服务端对齐回声
    if (type == kAudioTaskTypeEncodeToSendQueue && !timestamp_queue_.empty()) {
        task->timestamp = timestamp_queue_.front();
        timestamp_queue_.pop_front();
    }
    audio_queue_cv_.wait(lock, [this]() { return audio_encode_queue_.size() < MAX_ENCODE_TASKS_IN_QUEUE; });
    audio_encode_queue_.push_back(std::move(task));
    audio_queue_cv_.notify_all();
}

bool AudioService::PushPacketToDecodeQueue(std::unique_ptr<AudioStreamPacket> packet, bool wait) {
    if (packet->generation != 0 &&
        packet->generation != playback_generation_.load(std::memory_order_relaxed)) {
        return true;
    }
    std::unique_lock<std::mutex> lock(audio_queue_mutex_);
    if (audio_decode_queue_.size() >= MAX_DECODE_PACKETS_IN_QUEUE) {
        if (wait) {
            audio_queue_cv_.wait(lock, [this]() { return audio_decode_queue_.size() < MAX_DECODE_PACKETS_IN_QUEUE; });
        } else {
            return false;
        }
    }
    audio_decode_queue_.push_back(std::move(packet));
    audio_queue_cv_.notify_all();
    return true;
}

bool AudioService::PushPcmToPlaybackQueue(const int16_t* pcm, size_t samples, uint32_t generation) {
    if (pcm == nullptr || samples == 0) {
        return false;
    }
    auto task = std::make_unique<AudioTask>();
    task->type = kAudioTaskTypeDecodeToPlaybackQueue;
    task->pcm.assign(pcm, pcm + samples);
    task->generation = generation;

    std::unique_lock<std::mutex> lock(audio_queue_mutex_);
    if (audio_playback_queue_.size() >= MAX_PLAYBACK_TASKS_IN_QUEUE) {
        return false;
    }
    audio_playback_queue_.push_back(std::move(task));
    audio_queue_cv_.notify_all();
    return true;
}

std::unique_ptr<AudioStreamPacket> AudioService::PopPacketFromSendQueue() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    if (audio_send_queue_.empty()) {
        return nullptr;
    }
    auto packet = std::move(audio_send_queue_.front());
    audio_send_queue_.pop_front();
    audio_queue_cv_.notify_all();
    return packet;
}

void AudioService::EncodeWakeWord() {
    if (wake_word_) {
        wake_word_->EncodeWakeWordData();
    }
}

const std::string& AudioService::GetLastWakeWord() const {
    return wake_word_->GetLastDetectedWakeWord();
}

std::unique_ptr<AudioStreamPacket> AudioService::PopWakeWordPacket() {
    auto packet = std::make_unique<AudioStreamPacket>();
    if (wake_word_->GetWakeWordOpus(packet->payload)) {
        return packet;
    }
    return nullptr;
}

void AudioService::AbortPlaybackGeneration() {
    ResetDecoder();
}

void AudioService::ClearPlaybackQueue() {
    {
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);
        audio_decode_queue_.clear();
        audio_playback_queue_.clear();
        timestamp_queue_.clear();
        audio_queue_cv_.notify_all();
    }
    ResetDecoder();
}

bool AudioService::IsPlaybackPending() {
    if (pcm_stream_active_.load(std::memory_order_acquire)) {
        return true;
    }
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    return !audio_decode_queue_.empty() || !audio_playback_queue_.empty();
}

void AudioService::SetBargeInVad(bool enable, std::function<void()> on_detected,
                                 bool flush_preroll) {
    std::vector<std::vector<int16_t>> preroll;
    {
        std::lock_guard<std::mutex> lock(wake_word_mutex_);
        if (!wake_word_) {
            return;
        }
        if (flush_preroll) {
            preroll = wake_word_->TakeBargeInPreroll();
        }
        if (!enable) {
            wake_word_->SetBargeInVadCallback(nullptr);
        } else {
            wake_word_->SetBargeInVadCallback([callback = std::move(on_detected)]() {
                if (callback) {
                    callback();
                    return;
                }
                // 现有调用方（Application / OralScreen）都传 nullptr：
                // 默认把“本地检测到打断”转成主事件循环的 MAIN_EVENT_BARGE_IN。
                // 注意：该回调可能在唤醒词任务/音频输入任务中被调用，只能做非阻塞操作。
                g_barge_in_pending.store(true, std::memory_order_relaxed);
                Application* app = g_barge_in_app.load(std::memory_order_acquire);
                if (app != nullptr) {
                    xEventGroupSetBits(app->GetEventGroup(), MAIN_EVENT_BARGE_IN);
                }
            });
        }
    }
    // 入队可能阻塞等待编码队列，放在锁外，避免挡住唤醒词初始化/Feed。
    for (auto& frame : preroll) {
        PushTaskToEncodeQueue(kAudioTaskTypeEncodeToSendQueue, std::move(frame));
    }
}

// 调用者必须持有 wake_word_mutex_。
void AudioService::StartWakeWordInitTask() {
    if (wake_word_ == nullptr || wake_word_initialized_ || wake_word_init_pending_) {
        return;
    }
    wake_word_init_pending_ = true;
    BaseType_t created = xTaskCreate(
        [](void* arg) {
            auto* self = static_cast<AudioService*>(arg);
            bool ok = false;
            bool started = false;
            {
                std::lock_guard<std::mutex> lk(self->wake_word_mutex_);
                if (self->wake_word_) {
                    ok = self->wake_word_->Initialize(self->codec_, self->models_list_);
                }
                if (ok) {
                    self->wake_word_initialized_ = true;
                    // 预热/初始化期间可能收到过“开启检测”请求（EnableWakeWordDetection(true)），
                    // 完成后统一在这里补 Start 并置运行位，避免请求丢失。
                    if (self->wake_word_enable_requested_) {
                        self->wake_word_->Start();
                        xEventGroupSetBits(self->event_group_, AS_EVENT_WAKE_WORD_RUNNING);
                        started = true;
                    }
                }
                self->wake_word_init_pending_ = false;
            }
            ESP_LOGI(TAG, "wake word init done ok=%d started=%d", ok ? 1 : 0, started ? 1 : 0);
            vTaskDelete(nullptr);
        },
        "ww_init", 8192, this, 3, nullptr);
    if (created != pdPASS) {
        wake_word_init_pending_ = false;
        ESP_LOGE(TAG, "Failed to create wake word init task");
    }
}

void AudioService::PrewarmWakeWordEngine() {
    std::lock_guard<std::mutex> lock(wake_word_mutex_);
    if (wake_word_ == nullptr || wake_word_initialized_ || wake_word_init_pending_) {
        return;
    }
    ESP_LOGI(TAG, "Prewarming wake word engine");
    StartWakeWordInitTask();
}

void AudioService::ClearBargeInPreroll() {
    // 1) 唤醒词引擎自己的预录（AfeWakeWord/CustomWakeWord 的 wake_word_pcm_）
    {
        std::lock_guard<std::mutex> lock(wake_word_mutex_);
        if (wake_word_) {
            // TakeBargeInPreroll() 会把缓冲取空并返回；返回值直接丢弃，
            // 避免打断瞬间那段开头音频被再次送进编码队列（ASR 会转两遍）。
            (void)wake_word_->TakeBargeInPreroll();
        }
    }
    // 2) AudioService 自己的预录缓冲（门控上行时在 OnOutput 里缓存）——
    //    原实现只清唤醒词侧的缓冲，这里必须一起清，否则打断后开头音频会重复上行。
    std::lock_guard<std::mutex> lock(preroll_mutex_);
    barge_in_preroll_.clear();
    barge_in_preroll_samples_ = 0;
    preroll_flushed_.store(false, std::memory_order_release);
}

void AudioService::EnableWakeWordDetection(bool enable) {
    std::lock_guard<std::mutex> lock(wake_word_mutex_);
    if (!wake_word_) {
        return;
    }

    ESP_LOGI(TAG, "%s wake word detection (initialized=%d)",
             enable ? "Enabling" : "Disabling", wake_word_initialized_ ? 1 : 0);
    if (enable) {
        wake_word_enable_requested_ = true;
        if (!wake_word_initialized_) {
            // 初始化要加载模型（耗时且占用大），绝不能在界面线程同步做：
            // 否则界面直接冻住；失败还会让语音 UI 立刻回退（页面被卸载）。
            // 这里改成后台任务初始化，完成后由它自己按 wake_word_enable_requested_ 补 Start。
            StartWakeWordInitTask();
            return;
        }
        wake_word_->Start();
        xEventGroupSetBits(event_group_, AS_EVENT_WAKE_WORD_RUNNING);
    } else {
        wake_word_enable_requested_ = false;
        // 会话内软停：停 Feed + disable_wakenet，保留 AFE（Listening↔Idle 频繁切换）。
        // 回桌面必须再调 ReleaseWakeWordEngine() 真正 destroy。
        xEventGroupClearBits(event_group_, AS_EVENT_WAKE_WORD_RUNNING);
        wake_word_->Stop();
    }
}

void AudioService::ReleaseWakeWordEngine() {
    if (!wake_word_) {
        return;
    }

    // 先停 Feed，再持锁销毁，避免 AudioInputTask 在 ReadAudioData 后踩已释放的 AFE
    xEventGroupClearBits(event_group_, AS_EVENT_WAKE_WORD_RUNNING);

    std::lock_guard<std::mutex> lock(wake_word_mutex_);
    wake_word_->Stop();
    // 注意：这里刻意"只停不销毁"。
    // 真机教训：销毁（Deinitialize）会释放 multinet 模型，而唤醒/编码任务若还在跑
    // 就可能踩已释放资源，下一次进入页面重建时必踩空 → 蓝屏。
    // 现策略：模型/引擎常驻（约 2.87MB PSRAM，只加载一次），进出页面只做 Stop/Start，
    // 既不会每次泄漏 2.87MB，也不会踩释放时机。
}

void AudioService::EnableVoiceProcessing(bool enable, bool reset_decoder) {
    ESP_LOGD(TAG, "%s voice processing", enable ? "Enabling" : "Disabling");
    if (enable) {
        voice_detected_ = false;
        voice_active_until_us_ = 0;
        if (!audio_processor_initialized_) {
            xEventGroupClearBits(event_group_, AS_EVENT_AUDIO_PROCESSOR_RUNNING);
            if (!audio_processor_->Initialize(codec_, OPUS_FRAME_DURATION_MS, models_list_)) {
                // 初始化失败时不置 initialized，保持"未运行"，避免上层把空实例当可用。
                ESP_LOGE(TAG, "Failed to initialize audio processor, skip enabling voice processing");
                return;
            }
            audio_processor_initialized_ = true;
        }
        // 每次启动都同步回声保护偏好，避免仅首次 init 后 AEC 状态漂移
        audio_processor_->EnableDeviceAec(device_aec_enabled_);

        // 打断采集时播放仍在继续，不能清空 TTS 解码队列。
        if (reset_decoder) {
            ResetDecoder();
        }
        audio_input_need_warmup_ = true;
        audio_processor_->Start();
        if (!audio_processor_->IsRunning()) {
            // 例如上次释放尚未确认、Start 发现 AFE 不可用直接返回：不置 initialized，
            // 下一次 Enable 会重新走 Initialize 的握手/重建重试路径。
            ESP_LOGE(TAG, "Audio processor failed to start, will re-init next time");
            audio_processor_initialized_ = false;
            xEventGroupClearBits(event_group_, AS_EVENT_AUDIO_PROCESSOR_RUNNING);
            return;
        }
        xEventGroupSetBits(event_group_, AS_EVENT_AUDIO_PROCESSOR_RUNNING);
    } else {
        audio_processor_->Stop();
        xEventGroupClearBits(event_group_, AS_EVENT_AUDIO_PROCESSOR_RUNNING);
    }
}

void AudioService::ReleaseVoiceProcessor() {
    if (!audio_processor_initialized_) {
        return;
    }
    ESP_LOGI(TAG, "Releasing voice processor (free AEC buffers)");
    audio_processor_->Stop();
    // Deinitialize 返回 false 表示与 fetch 任务的释放握手超时、旧 AFE 可能仍在销毁。
    // 无论结果都不把 initialized 置为 true：失败时下一次 Enable 会走 Initialize，
    // 先等释放握手确认完成再重建（Initialize 里失败返回 false，不会把“正在销毁”
    // 的实例当可用，可继续重试）。
    const bool released = audio_processor_->Deinitialize();
    if (!released) {
        ESP_LOGW(TAG, "Voice processor release not confirmed; retry via Initialize handshake");
    }
    audio_processor_initialized_ = false;
    xEventGroupClearBits(event_group_, AS_EVENT_AUDIO_PROCESSOR_RUNNING);
}

void AudioService::SetBargeInActive(bool active) {
    barge_in_active_ = active;
    if (active) {
        voice_detected_ = false;
        voice_active_until_us_ = 0;
    }
    // 进入/退出打断模式都清掉预录：退出时避免上一轮播放期缓存的音频在下次被打断时被补发。
    std::lock_guard<std::mutex> lock(preroll_mutex_);
    barge_in_preroll_.clear();
    barge_in_preroll_samples_ = 0;
    preroll_flushed_.store(false, std::memory_order_release);
}

void AudioService::EnableAudioTesting(bool enable) {
    ESP_LOGI(TAG, "%s audio testing", enable ? "Enabling" : "Disabling");
    if (enable) {
        xEventGroupSetBits(event_group_, AS_EVENT_AUDIO_TESTING_RUNNING);
    } else {
        xEventGroupClearBits(event_group_, AS_EVENT_AUDIO_TESTING_RUNNING);
        /* Copy audio_testing_queue_ to audio_decode_queue_ */
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);
        audio_decode_queue_ = std::move(audio_testing_queue_);
        audio_queue_cv_.notify_all();
    }
}

void AudioService::EnableDeviceAec(bool enable) {
    device_aec_enabled_ = enable;
    if (!audio_processor_initialized_) {
        // 空闲态只有唤醒词 AFE；此时创建通信 AFE（含 AEC）会与 WakeNet 抢 PSRAM 导致崩溃
        ESP_LOGI(TAG, "device AEC preference %s (deferred until voice processing)",
                 enable ? "on" : "off");
        return;
    }
    ESP_LOGI(TAG, "%s device AEC", enable ? "Enabling" : "Disabling");
    audio_processor_->EnableDeviceAec(enable);
}

void AudioService::SetCallbacks(AudioServiceCallbacks& callbacks) {
    callbacks_ = callbacks;
}

void AudioService::PlaySound(const std::string_view& ogg) {
    // codec_ 在 Initialize 之前为 null（如极早期提示音），不能直接解引用。
    if (codec_ == nullptr || ogg.empty()) {
        return;
    }
    if (!codec_->output_enabled()) {
        esp_timer_stop(audio_power_timer_);
        esp_timer_start_periodic(audio_power_timer_, AUDIO_POWER_CHECK_INTERVAL_MS * 1000);
        codec_->EnableOutput(true);
    }

    const uint8_t* buf = reinterpret_cast<const uint8_t*>(ogg.data());
    size_t size = ogg.size();
    size_t offset = 0;

    auto find_page = [&](size_t start)->size_t {
        for (size_t i = start; i + 4 <= size; ++i) {
            if (buf[i] == 'O' && buf[i+1] == 'g' && buf[i+2] == 'g' && buf[i+3] == 'S') return i;
        }
        return static_cast<size_t>(-1);
    };

    bool seen_head = false;
    bool seen_tags = false;
    int sample_rate = 16000; // 默认值

    while (true) {
        size_t pos = find_page(offset);
        if (pos == static_cast<size_t>(-1)) break;
        offset = pos;
        if (offset + 27 > size) break;

        const uint8_t* page = buf + offset;
        uint8_t page_segments = page[26];
        size_t seg_table_off = offset + 27;
        if (seg_table_off + page_segments > size) break;

        size_t body_size = 0;
        for (size_t i = 0; i < page_segments; ++i) body_size += page[27 + i];

        size_t body_off = seg_table_off + page_segments;
        if (body_off + body_size > size) break;

        // Parse packets using lacing
        size_t cur = body_off;
        size_t seg_idx = 0;
        while (seg_idx < page_segments) {
            size_t pkt_len = 0;
            size_t pkt_start = cur;
            bool continued = false;
            do {
                uint8_t l = page[27 + seg_idx++];
                pkt_len += l;
                cur += l;
                continued = (l == 255);
            } while (continued && seg_idx < page_segments);

            if (pkt_len == 0) continue;
            const uint8_t* pkt_ptr = buf + pkt_start;

            if (!seen_head) {
                // 解析OpusHead包
                if (pkt_len >= 19 && std::memcmp(pkt_ptr, "OpusHead", 8) == 0) {
                    seen_head = true;
                    
                    // OpusHead结构：[0-7] "OpusHead", [8] version, [9] channel_count, [10-11] pre_skip
                    // [12-15] input_sample_rate, [16-17] output_gain, [18] mapping_family
                    if (pkt_len >= 12) {
                        uint8_t version = pkt_ptr[8];
                        uint8_t channel_count = pkt_ptr[9];
                        
                        if (pkt_len >= 16) {
                            // 读取输入采样率 (little-endian)
                            sample_rate = pkt_ptr[12] | (pkt_ptr[13] << 8) | 
                                        (pkt_ptr[14] << 16) | (pkt_ptr[15] << 24);
                            ESP_LOGI(TAG, "OpusHead: version=%d, channels=%d, sample_rate=%d", 
                                   version, channel_count, sample_rate);
                        }
                    }
                }
                continue;
            }
            if (!seen_tags) {
                // Expect OpusTags in second packet
                if (pkt_len >= 8 && std::memcmp(pkt_ptr, "OpusTags", 8) == 0) {
                    seen_tags = true;
                }
                continue;
            }

            // Audio packet (Opus)
            auto packet = std::make_unique<AudioStreamPacket>();
            packet->sample_rate = sample_rate;
            packet->frame_duration = 60;
            packet->payload.resize(pkt_len);
            std::memcpy(packet->payload.data(), pkt_ptr, pkt_len);
        // UI 线程会直接调用 PlaySound；队列满时丢弃提示音，不能阻塞 LVGL。
        PushPacketToDecodeQueue(std::move(packet), false);
        }

        offset = body_off + body_size;
    }
}

void AudioService::PlayPcm(const int16_t* data, size_t samples,
                           int sample_rate) {
    if (data == nullptr || samples == 0 || codec_ == nullptr) {
        return;
    }
    const int out_rate = codec_->output_sample_rate();
    if (out_rate <= 0) {
        return;
    }

    // 整段只建一个播放任务（一个队列槽，最长约 1.9MB PSRAM），由输出任务按 60ms
    // 分块写 codec。原来按 60ms 拆成约 1000 个小任务直接塞队列，既绕过
    // MAX_PLAYBACK_TASKS_IN_QUEUE，又把 PSRAM 和队列打满。
    auto task = std::make_unique<AudioTask>();
    task->type = kAudioTaskTypePlayPcmStream;
    task->timestamp = 0;
    task->generation = 0;

    if (sample_rate != out_rate) {
        OpusResampler resampler;
        resampler.Configure(sample_rate, out_rate);
        const int out_samples =
            resampler.GetOutputSamples(static_cast<int>(samples));
        if (out_samples <= 0) {
            return;
        }
        task->pcm.resize(static_cast<size_t>(out_samples));
        resampler.Process(data, static_cast<int>(samples), task->pcm.data());
        ESP_LOGI(TAG, "PlayPcm resample %d->%d, %u -> %d samples", sample_rate,
                 out_rate, static_cast<unsigned>(samples), out_samples);
    } else {
        task->pcm.assign(data, data + samples);
    }

    {
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);
        bool has_queued_stream = false;
        for (const auto& queued : audio_playback_queue_) {
            if (queued->type == kAudioTaskTypePlayPcmStream) {
                has_queued_stream = true;
                break;
            }
        }
        // 队列满且没有可替换的旧 PlayPcm 段：丢弃本次请求，且不动 generation
        // （避免把正在播放的旧段也一起停掉）。不阻塞 LVGL 线程。
        if (!has_queued_stream &&
            audio_playback_queue_.size() >= MAX_PLAYBACK_TASKS_IN_QUEUE) {
            ESP_LOGW(TAG, "PlayPcm dropped: playback queue full (%u)",
                     static_cast<unsigned>(audio_playback_queue_.size()));
            return;
        }
        const uint32_t gen =
            pcm_stream_generation_.fetch_add(1, std::memory_order_acq_rel) + 1;
        task->stream_generation = gen;
        // 新请求作废旧段：移除尚未播放的旧 PlayPcm 段（立即释放大块 PSRAM）；
        // 正在播放的旧段由输出任务在下一帧（≤60ms）检测 generation 变化后自行停止。
        for (auto it = audio_playback_queue_.begin();
             it != audio_playback_queue_.end();) {
            if ((*it)->type == kAudioTaskTypePlayPcmStream &&
                (*it)->stream_generation != gen) {
                it = audio_playback_queue_.erase(it);
            } else {
                ++it;
            }
        }
        audio_playback_queue_.push_back(std::move(task));
    }
    audio_queue_cv_.notify_all();
}

bool AudioService::IsIdle() {
    if (pcm_stream_active_.load(std::memory_order_acquire)) {
        return false;
    }
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    return audio_encode_queue_.empty() && audio_decode_queue_.empty() && audio_playback_queue_.empty() && audio_testing_queue_.empty();
}

void AudioService::ResetDecoder() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    {
        // 锁序固定为 audio_queue_mutex_ -> decoder_mutex_；OpusCodecTask 在解码期间
        // 只持 decoder_mutex_，并在重新拿 audio_queue_mutex_ 前释放，故不会死锁。
        std::lock_guard<std::recursive_mutex> dec_lock(decoder_mutex_);
        if (opus_decoder_ != nullptr) {
            opus_decoder_->ResetState();
        }
    }
    playback_generation_.fetch_add(1, std::memory_order_relaxed);
    // 同时作废正在播放/排队的 PlayPcm 整段流（ClearPlaybackQueue/打断时一并停止）。
    pcm_stream_generation_.fetch_add(1, std::memory_order_acq_rel);
    timestamp_queue_.clear();
    audio_decode_queue_.clear();
    audio_playback_queue_.clear();
    audio_testing_queue_.clear();
    audio_queue_cv_.notify_all();
}

void AudioService::CheckAndUpdateAudioPowerState() {
    auto now = std::chrono::steady_clock::now();
    auto input_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_input_time_).count();
    auto output_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_output_time_).count();
    if (input_elapsed > AUDIO_POWER_TIMEOUT_MS && codec_->input_enabled()) {
        codec_->EnableInput(false);
    }
    // 外部播放（播客等）自己占着喇叭：这里不知道它是否还在放，
    // 一关就是永久静音（播客没有重新使能的路径），所以整段跳过。
    if (!external_playback_) {
        if (output_elapsed > AUDIO_POWER_TIMEOUT_MS && codec_->output_enabled()) {
            codec_->EnableOutput(false);
        }
    }
    if (!codec_->input_enabled() && !codec_->output_enabled()) {
        esp_timer_stop(audio_power_timer_);
    }
}

void AudioService::SetExternalPlayback(bool active) {
    const bool was_active = external_playback_.exchange(active);
    if (active) {
        // 接管喇叭：停掉省电检查，避免 15s 后把播客静音。
        esp_timer_stop(audio_power_timer_);
        last_output_time_ = std::chrono::steady_clock::now();
        // 关掉 WiFi 省电：省电模式下设备只在 DTIM 窗口醒来收包，实测播客
        // 吞吐被砍半、抖动放大，表现为"出声慢 + 一直卡"。口语页本来就这么做，
        // 播客这条路径以前漏了。
        Board::GetInstance().SetPowerSaveMode(false);
        ESP_LOGI(TAG, "external playback begin (power timer held, wifi ps off)");
        return;
    }
    if (was_active) {
        // 交还喇叭：刷新时间戳再重新上弦，让 15s 空闲计时从头算。
        last_output_time_ = std::chrono::steady_clock::now();
        esp_timer_start_periodic(audio_power_timer_,
                                 AUDIO_POWER_CHECK_INTERVAL_MS * 1000);
        Board::GetInstance().SetPowerSaveMode(true);
        ESP_LOGI(TAG, "external playback end (power timer resumed, wifi ps on)");
    }
}

void AudioService::SetModelsList(srmodel_list_t* models_list) {
    std::lock_guard<std::mutex> lock(wake_word_mutex_);
    models_list_ = models_list;

#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32P4
    if (esp_srmodel_filter(models_list_, ESP_MN_PREFIX, NULL) != nullptr) {
        wake_word_ = std::make_unique<CustomWakeWord>();
    } else if (esp_srmodel_filter(models_list_, ESP_WN_PREFIX, NULL) != nullptr) {
        wake_word_ = std::make_unique<AfeWakeWord>();
    } else {
        wake_word_ = nullptr;
    }
#else
    if (esp_srmodel_filter(models_list_, ESP_WN_PREFIX, NULL) != nullptr) {
        wake_word_ = std::make_unique<EspWakeWord>();
    } else {
        wake_word_ = nullptr;
    }
#endif

    if (wake_word_) {
        wake_word_->OnWakeWordDetected([this](const std::string& wake_word) {
            if (callbacks_.on_wake_word_detected) {
                callbacks_.on_wake_word_detected(wake_word);
            }
        });
    }
}

bool AudioService::IsAfeWakeWord() {
#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32P4
    return wake_word_ != nullptr && dynamic_cast<AfeWakeWord*>(wake_word_.get()) != nullptr;
#else
    return false;
#endif
}
