#ifndef AFE_AUDIO_PROCESSOR_H
#define AFE_AUDIO_PROCESSOR_H

#include <esp_afe_sr_models.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/event_groups.h>

#include <string>
#include <vector>
#include <functional>
#include <atomic>
#include <mutex>

#include "audio_processor.h"
#include "audio_codec.h"

class AfeAudioProcessor : public AudioProcessor {
public:
    AfeAudioProcessor();
    ~AfeAudioProcessor();

    bool Initialize(AudioCodec* codec, int frame_duration_ms, srmodel_list_t* models_list) override;
    bool Deinitialize() override;
    void Feed(std::vector<int16_t>&& data) override;
    void Start() override;
    void Stop() override;
    bool IsRunning() override;
    void OnOutput(std::function<void(std::vector<int16_t>&& data)> callback) override;
    void OnVadStateChange(std::function<void(bool speaking)> callback) override;
    size_t GetFeedSize() override;
    void EnableDeviceAec(bool enable) override;
    void SetEchoGate(bool enable) override;
    void SetDiagEnabled(bool enable) { diag_enabled_ = enable; }

private:
    EventGroupHandle_t event_group_ = nullptr;
    const esp_afe_sr_iface_t* afe_iface_ = nullptr;
    esp_afe_sr_data_t* afe_data_ = nullptr;
    std::mutex afe_mutex_;
    std::atomic<bool> release_requested_{false};
    // 释放握手：Deinitialize 清 release_acked_ 并发起 release_requested_，
    // fetch 任务销毁 AFE 后置 release_acked_ 确认；Initialize 必须等确认完成。
    std::atomic<bool> release_acked_{true};
    TaskHandle_t task_handle_ = nullptr;
    std::function<void(std::vector<int16_t>&& data)> output_callback_;
    std::function<void(bool speaking)> vad_state_change_callback_;
    AudioCodec* codec_ = nullptr;
    int frame_samples_ = 0;
    bool is_speaking_ = false;
    int speech_frames_ = 0;
    std::vector<int16_t> output_buffer_;
    // 回声诊断：统计输入麦克风/参考通道与 AEC 输出能量
    uint32_t diag_frames_ = 0;
    uint64_t diag_mic_sq_ = 0;
    uint64_t diag_ref_sq_ = 0;
    uint32_t diag_in_samples_ = 0;
    uint64_t diag_out_sq_ = 0;
    uint32_t diag_out_samples_ = 0;
    bool echo_gate_ = false;
    int echo_gate_frames_ = 0;
    int last_gate_speech_ = 0;
    float echo_peak_ratio_ = 0.0f;
    bool diag_enabled_ = true;
    float echo_baseline_ = 0.0f;

    void AudioProcessorTask();
    void DestroyAfe();
};

#endif
