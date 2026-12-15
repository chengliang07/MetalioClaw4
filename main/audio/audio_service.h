#ifndef AUDIO_SERVICE_H
#define AUDIO_SERVICE_H

#include <memory>
#include <deque>
#include <condition_variable>
#include <chrono>
#include <mutex>
#include <atomic>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/event_groups.h>
#include <esp_timer.h>
#include <model_path.h>

#include <opus_encoder.h>
#include <opus_decoder.h>
#include <opus_resampler.h>

#include "audio_codec.h"
#include "audio_processor.h"
#include "processors/audio_debugger.h"
#include "wake_word.h"
#include "protocol.h"


/*
 * There are two types of audio data flow:
 * 1. (MIC) -> [Processors] -> {Encode Queue} -> [Opus Encoder] -> {Send Queue} -> (Server)
 * 2. (Server) -> {Decode Queue} -> [Opus Decoder] -> {Playback Queue} -> (Speaker)
 *
 * We use one task for MIC / Speaker / Processors, and one task for Opus Encoder / Opus Decoder.
 * 
 * Decode Queue and Send Queue are the main queues, because Opus packets are quite smaller than PCM packets.
 * 
 */

#define OPUS_FRAME_DURATION_MS 60
#define MAX_ENCODE_TASKS_IN_QUEUE 2
// 2 个槽只够约 200ms（口语 100ms 切片）缓冲，WiFi 稍有抖动就会欠载断音。
// 提到 8 个槽，按口语切片约 800ms、Opus 60ms 帧约 480ms。
#define MAX_PLAYBACK_TASKS_IN_QUEUE 8
#define MAX_DECODE_PACKETS_IN_QUEUE (2400 / OPUS_FRAME_DURATION_MS)
#define MAX_SEND_PACKETS_IN_QUEUE (2400 / OPUS_FRAME_DURATION_MS)
#define AUDIO_TESTING_MAX_DURATION_MS 10000

#define AUDIO_POWER_TIMEOUT_MS 15000
#define AUDIO_POWER_CHECK_INTERVAL_MS 1000


#define AS_EVENT_AUDIO_TESTING_RUNNING      (1 << 0)
#define AS_EVENT_WAKE_WORD_RUNNING          (1 << 1)
#define AS_EVENT_AUDIO_PROCESSOR_RUNNING    (1 << 2)
#define AS_EVENT_PLAYBACK_NOT_EMPTY         (1 << 3)
#define AS_EVENT_INPUT_TASK_RUNNING         (1 << 4)
#define AS_EVENT_OUTPUT_TASK_RUNNING        (1 << 5)
#define AS_EVENT_CODEC_TASK_RUNNING         (1 << 6)

#define AS_EVENT_ALL_TASKS_RUNNING (AS_EVENT_INPUT_TASK_RUNNING | \
    AS_EVENT_OUTPUT_TASK_RUNNING | AS_EVENT_CODEC_TASK_RUNNING)

struct AudioServiceCallbacks {
    std::function<void(void)> on_send_queue_available;
    std::function<void(const std::string&)> on_wake_word_detected;
    std::function<void(bool)> on_vad_change;
    std::function<void(void)> on_audio_testing_queue_full;
};


enum AudioTaskType {
    kAudioTaskTypeEncodeToSendQueue,
    kAudioTaskTypeEncodeToTestingQueue,
    kAudioTaskTypeDecodeToPlaybackQueue,
    // PlayPcm 整段排队：一个任务持有一整段 PCM，由输出任务按 60ms 分块写 codec，
    // 避免 60s 音频被拆成约 1000 个任务把队列和 PSRAM 打满。
    kAudioTaskTypePlayPcmStream,
};

struct AudioTask {
    AudioTaskType type;
    std::vector<int16_t> pcm;
    uint32_t timestamp;
    uint32_t generation = 0;
    // 仅 kAudioTaskTypePlayPcmStream 使用：PlayPcm 新请求/清队列会递增它，
    // 正在播放的旧段据此在 60ms 内自行中止。
    uint32_t stream_generation = 0;
};

struct DebugStatistics {
    uint32_t input_count = 0;
    uint32_t decode_count = 0;
    uint32_t encode_count = 0;
    uint32_t playback_count = 0;
};

class AudioService {
public:
    AudioService();
    ~AudioService();

    void Initialize(AudioCodec* codec);
    void Start();
    void Stop();
    void EncodeWakeWord();
    std::unique_ptr<AudioStreamPacket> PopWakeWordPacket();
    const std::string& GetLastWakeWord() const;
    bool IsVoiceDetected() const { return voice_detected_.load(std::memory_order_relaxed); }
    bool IsIdle();
    bool IsWakeWordRunning() const { return xEventGroupGetBits(event_group_) & AS_EVENT_WAKE_WORD_RUNNING; }
    bool IsStarted() const {
        return !service_stopped_ &&
            (xEventGroupGetBits(event_group_) & AS_EVENT_ALL_TASKS_RUNNING) == AS_EVENT_ALL_TASKS_RUNNING;
    }
    bool IsAudioProcessorRunning() const { return xEventGroupGetBits(event_group_) & AS_EVENT_AUDIO_PROCESSOR_RUNNING; }
    bool IsAfeWakeWord();

    void EnableWakeWordDetection(bool enable);

    // 开机时提前把唤醒词引擎初始化好（此时内存干净）。
    // 若等到进页面/播客退出后再初始化，内部 RAM 已碎片化，会把最大连续块压到
    // 30KB 左右，LVGL 分不出内存直接卡死。
    void PrewarmWakeWordEngine();
    // 销毁唤醒词 AFE/引擎（回桌面用）。Enable(false) 只是软停，内部任务仍可能占 CPU。
    void ReleaseWakeWordEngine();
    bool IsWakeWordEngineReady() const {
        return wake_word_initialized_.load(std::memory_order_acquire);
    }
    void EnableVoiceProcessing(bool enable, bool reset_decoder = true);
    void ReleaseVoiceProcessor();
    AudioProcessor* GetAudioProcessor() { return audio_processor_.get(); }
    // 播放 TTS 期间只上传本地 VAD 判定为外部语音的音频，避免回声上行。
    void SetBargeInActive(bool active);
    // 外部模块（播客/发音等）直接驱动 codec 输出时，用它接管喇叭：
    // 期间停掉 15s 省电检查，否则播客会被中途静音且无法恢复。
    void SetExternalPlayback(bool active);
    // 诊断用：静音上行，只保留本地 AFE 处理
    void SetVoiceUploadMuted(bool muted) { voice_upload_muted_ = muted; }
    // 自供 AEC 参考：用实际播放的 PCM 替代模组参考通道
    void SetSelfAecReference(bool enable) { self_aec_ref_ = enable; }
    void SetSelfAecDelayMs(int ms) { aec_ref_delay_ms_.store(ms); }
    void EnableAudioTesting(bool enable);
    void EnableDeviceAec(bool enable);

    void SetCallbacks(AudioServiceCallbacks& callbacks);

    bool PushPacketToDecodeQueue(std::unique_ptr<AudioStreamPacket> packet, bool wait = false);
    bool PushPcmToPlaybackQueue(const int16_t* pcm, size_t samples, uint32_t generation = 0);
    // 直接播放一段 PCM（用于本地提示音/算法输出等，绕过解码队列）
    void PlayPcm(const int16_t* data, size_t samples, int sample_rate);
    std::unique_ptr<AudioStreamPacket> PopPacketFromSendQueue();
    void AbortPlaybackGeneration();
    // 丢弃 barge-in 预录缓冲（打断时清掉，避免开头音频被重复发送）
    void ClearBargeInPreroll();
    void ClearPlaybackQueue();
    bool IsPlaybackPending();
    uint32_t GetPlaybackGeneration() const {
        return playback_generation_.load(std::memory_order_relaxed);
    }
    void SetBargeInVad(bool enable,
                       std::function<void()> on_detected = nullptr,
                       bool flush_preroll = false);
    void PlaySound(const std::string_view& sound);
    bool ReadAudioData(std::vector<int16_t>& data, int sample_rate, int samples);

    // 麦克风租用（直接调用 ReadAudioData 的录音任务用）：
    // 等 AudioInputTask 停止读麦并让出 I2S 后再返回 true；持有期间 AudioInputTask
    // 不再读麦，避免两个任务把同一路 I2S 数据分走。必须与 ReleaseMicrophone() 配对。
    // 兼容旧调用方：非 AudioInputTask 直接调用 ReadAudioData 时会自动登记 300ms
    // 短租约，因此不调用本接口的既有录音页面也不会再和唤醒词/AFE 抢麦。
    bool AcquireMicrophone(const char* owner, int timeout_ms = 500);
    void ReleaseMicrophone(bool force = false);

    void ResetDecoder();
    void SetModelsList(srmodel_list_t* models_list);

private:
    AudioCodec* codec_ = nullptr;
    AudioServiceCallbacks callbacks_;
    std::unique_ptr<AudioProcessor> audio_processor_;
    std::unique_ptr<WakeWord> wake_word_;
    std::unique_ptr<AudioDebugger> audio_debugger_;
    std::unique_ptr<OpusEncoderWrapper> opus_encoder_;
    std::unique_ptr<OpusDecoderWrapper> opus_decoder_;
    OpusResampler input_resampler_;
    OpusResampler reference_resampler_;
    OpusResampler output_resampler_;
    DebugStatistics debug_statistics_;
    srmodel_list_t* models_list_ = nullptr;

    EventGroupHandle_t event_group_;

    // Audio encode / decode
    TaskHandle_t audio_input_task_handle_ = nullptr;
    TaskHandle_t audio_output_task_handle_ = nullptr;
    TaskHandle_t opus_codec_task_handle_ = nullptr;
    std::mutex audio_queue_mutex_;
    std::condition_variable audio_queue_cv_;
    std::deque<std::unique_ptr<AudioStreamPacket>> audio_decode_queue_;
    std::deque<std::unique_ptr<AudioStreamPacket>> audio_send_queue_;
    std::deque<std::unique_ptr<AudioStreamPacket>> audio_testing_queue_;
    std::deque<std::unique_ptr<AudioTask>> audio_encode_queue_;
    std::deque<std::unique_ptr<AudioTask>> audio_playback_queue_;
    // 服务端 AEC：下行播放时间戳 FIFO，逐个分配给上行帧（v2 帧头）
    std::deque<uint32_t> timestamp_queue_;
    std::atomic<uint32_t> playback_generation_{0};

    std::atomic<bool> wake_word_initialized_{false};
    bool wake_word_init_pending_ = false;
    // 初始化期间收到过“开启检测”请求：初始化完成后要自动补 Start
    bool wake_word_enable_requested_ = false;
    bool audio_processor_initialized_ = false;
    bool device_aec_enabled_ = false;  // 偏好；等语音处理器创建后再落到 AFE
    std::atomic<bool> voice_detected_{false};
    std::atomic<bool> barge_in_active_{false};
    std::atomic<bool> external_playback_{false};
    std::atomic<bool> voice_upload_muted_{false};
    std::atomic<bool> self_aec_ref_{false};
    std::atomic<int> aec_ref_delay_ms_{40};
    std::atomic<uint32_t> aec_ref_write_{0};
    std::vector<int16_t> aec_ref_ring_;
    std::atomic<int64_t> voice_active_until_us_{0};
    // 打断预录：缓存播放期间被丢弃的最近 300ms 音频，确认人声后补发
    std::mutex preroll_mutex_;
    std::deque<std::vector<int16_t>> barge_in_preroll_;
    size_t barge_in_preroll_samples_ = 0;
    std::atomic<bool> preroll_flushed_{false};
    bool service_stopped_ = true;
    bool audio_input_need_warmup_ = false;
    std::mutex wake_word_mutex_;

    // 麦克风输入仲裁：AudioInputTask 与直接 ReadAudioData 调用方（数学/计划/口语等）。
    // mic_mutex_ 保护租约持有者；codec_read_mutex_ 串行化所有 ReadAudioData 的 I2S
    // 读取；last_direct_read_us_ 是旧调用方的自动短租约时间戳
    // （300ms 内有直接读麦就让出输入任务）。
    std::mutex mic_mutex_;
    std::condition_variable mic_cv_;
    TaskHandle_t mic_owner_ = nullptr;
    std::string mic_owner_name_;
    std::atomic<bool> input_paused_{false};
    std::atomic<int64_t> last_direct_read_us_{0};
    std::atomic<TaskHandle_t> input_task_handle_active_{nullptr};
    std::mutex codec_read_mutex_;

    // PlayPcm 整段流：generation 递增作废旧段，active 表示输出任务正在分段播放。
    std::atomic<uint32_t> pcm_stream_generation_{0};
    std::atomic<bool> pcm_stream_active_{false};

    // 保护 opus_decoder_ 的重建（SetDecodeSampleRate）、ResetState（ResetDecoder）
    // 与 Decode（OpusCodecTask）互斥；仅在已持 audio_queue_mutex_ 时再取它（锁序固定）。
    std::recursive_mutex decoder_mutex_;

    esp_timer_handle_t audio_power_timer_ = nullptr;
    std::chrono::steady_clock::time_point last_input_time_;
    std::chrono::steady_clock::time_point last_output_time_;

    void AudioInputTask();
    void AudioOutputTask();
    void OpusCodecTask();
    void PushTaskToEncodeQueue(AudioTaskType type, std::vector<int16_t>&& pcm);
    // 调用者必须持有 wake_word_mutex_：启动后台唤醒词初始化任务，完成后按
    // wake_word_enable_requested_ 自动补 Start（Prewarm 与 Enable 共用）。
    void StartWakeWordInitTask();
    void SetDecodeSampleRate(int sample_rate, int frame_duration);
    void CheckAndUpdateAudioPowerState();
    // 当前是否应让 AudioInputTask 让出麦克风（显式租约或 300ms 内的直接读麦）。
    bool DirectMicActive() const;
};

#endif
