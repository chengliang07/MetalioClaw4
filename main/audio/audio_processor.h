#ifndef AUDIO_PROCESSOR_H
#define AUDIO_PROCESSOR_H

#include <string>
#include <vector>
#include <functional>

#include <model_path.h>
#include "audio_codec.h"

class AudioProcessor {
public:
    virtual ~AudioProcessor() = default;
    
    // 初始化底层资源；失败返回 false，上层保持“未初始化”状态，避免把空实例当可用。
    virtual bool Initialize(AudioCodec* codec, int frame_duration_ms, srmodel_list_t* models_list) = 0;
    virtual void Feed(std::vector<int16_t>&& data) = 0;
    virtual void Start() = 0;
    virtual void Stop() = 0;
    virtual bool IsRunning() = 0;
    virtual void OnOutput(std::function<void(std::vector<int16_t>&& data)> callback) = 0;
    virtual void OnVadStateChange(std::function<void(bool speaking)> callback) = 0;
    virtual size_t GetFeedSize() = 0;
    virtual void EnableDeviceAec(bool enable) = 0;
    // 释放底层音频处理器占用的内存。返回 true 表示已确认释放完成；
    // 返回 false 表示释放未确认，上层不能把它当作已释放/可重建。
    virtual bool Deinitialize() { return true; }
    // 双讲门限：播放 TTS 时只把明显高于回声基线的人声判定为打断
    virtual void SetEchoGate(bool enable) { (void)enable; }
};

#endif
