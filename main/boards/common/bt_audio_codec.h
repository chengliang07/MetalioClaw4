#ifndef _BT_AUDIO_CODEC_H
#define _BT_AUDIO_CODEC_H

#include "audio_codec.h"

#include <driver/gpio.h>
#include <driver/i2s_pdm.h>
#include <mutex>

class BTAudioCodec : public AudioCodec {
protected:
    std::mutex data_if_mutex_;
    // 复用读写缓冲，避免 60ms 一帧反复分配/释放（写 7.7KB、读 2~8KB）。
    // 两者都只在持有 data_if_mutex_ 时访问。
    std::vector<int32_t> write_buffer_;
    std::vector<int32_t> read_buffer_;
    int write_fail_count_ = 0;

    virtual int Write(const int16_t* data, int samples) override;
    virtual int Read(int16_t* dest, int samples) override;

public:
    virtual ~BTAudioCodec();
};

class BTAudioCodecDuplex : public BTAudioCodec {
public:
    BTAudioCodecDuplex(int input_sample_rate, int output_sample_rate, gpio_num_t bclk, gpio_num_t ws, gpio_num_t dout, gpio_num_t din);
};


#endif // _BT_AUDIO_CODEC_H
