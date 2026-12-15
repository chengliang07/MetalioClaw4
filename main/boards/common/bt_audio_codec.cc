#include "bt_audio_codec.h"

#include <esp_log.h>
#include <cmath>
#include <cstring>

#define TAG "BTAudioCodec"

BTAudioCodec::~BTAudioCodec()
{
    if (rx_handle_ != nullptr)
    {
        ESP_ERROR_CHECK(i2s_channel_disable(rx_handle_));
    }
    if (tx_handle_ != nullptr)
    {
        ESP_ERROR_CHECK(i2s_channel_disable(tx_handle_));
    }
}


BTAudioCodecDuplex::BTAudioCodecDuplex(int input_sample_rate, int output_sample_rate, gpio_num_t bclk, gpio_num_t ws, gpio_num_t dout, gpio_num_t din)
{
    duplex_ = true;
    input_sample_rate_ = input_sample_rate;
    output_sample_rate_ = output_sample_rate;

    input_reference_ = true;                    // 是否使用参考输入，实现回声消除
    input_channels_ = input_reference_ ? 2 : 1; // 输入通道数

    i2s_chan_config_t chan_cfg = {
        .id = I2S_NUM_0,
        .role = I2S_ROLE_SLAVE,
        .dma_desc_num = AUDIO_CODEC_DMA_DESC_NUM,
        .dma_frame_num = AUDIO_CODEC_DMA_FRAME_NUM,
        .auto_clear_after_cb = true,
        .auto_clear_before_cb = false,
        .intr_priority = 0,
    };
    ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, &tx_handle_, &rx_handle_));

    i2s_std_config_t std_cfg = {
        .clk_cfg = {
            .sample_rate_hz = (uint32_t)output_sample_rate_,
            .clk_src = I2S_CLK_SRC_DEFAULT,
            .mclk_multiple = I2S_MCLK_MULTIPLE_256,
#ifdef I2S_HW_VERSION_2
            .ext_clk_freq_hz = 0,
#endif

        },
        .slot_cfg = {.data_bit_width = I2S_DATA_BIT_WIDTH_32BIT, .slot_bit_width = I2S_SLOT_BIT_WIDTH_AUTO, .slot_mode = I2S_SLOT_MODE_STEREO, .slot_mask = I2S_STD_SLOT_BOTH, .ws_width = I2S_DATA_BIT_WIDTH_32BIT, .ws_pol = false, .bit_shift = true,
#ifdef I2S_HW_VERSION_2
                     .left_align = true,
                     .big_endian = false,
                     .bit_order_lsb = false
#endif

        },
        .gpio_cfg = {.mclk = I2S_GPIO_UNUSED, .bclk = bclk, .ws = ws, .dout = dout, .din = din, .invert_flags = {.mclk_inv = false, .bclk_inv = false, .ws_inv = false}}};
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(tx_handle_, &std_cfg));
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(rx_handle_, &std_cfg));
    ESP_LOGI(TAG, "Duplex channels created");
}

int BTAudioCodec::Write(const int16_t *data, int samples)
{
    if (data == nullptr || samples <= 0 || tx_handle_ == nullptr)
    {
        return 0;
    }
    std::lock_guard<std::mutex> lock(data_if_mutex_);
    // 双声道：每个采样点需要输出左右两个声道的数据。
    // 复用成员缓冲：这里原来每 60ms 都会分配一块约 7.7KB 的临时 vector
    // （960 样本 * 2 声道 * 4B），长期播放会在 PSRAM/堆上反复抖动。
    const size_t slots = static_cast<size_t>(samples) * 2;
    write_buffer_.resize(slots);

    // output_volume_: 0-100
    // volume_factor_: 0-65536
    int32_t volume_factor = pow(double(output_volume_) / 100.0, 2) * 65536;

    for (int i = 0; i < samples; i++)
    {
        int64_t temp = int64_t(data[i]) * volume_factor; // 使用 int64_t 进行乘法运算
        int32_t processed_sample;

        if (temp > INT32_MAX)
        {
            processed_sample = INT32_MAX;
        }
        else if (temp < INT32_MIN)
        {
            processed_sample = INT32_MIN;
        }
        else
        {
            processed_sample = static_cast<int32_t>(temp);
        }

        // 将处理后的采样点复制到左右两个声道（交错排列）
        write_buffer_[i * 2] = processed_sample;     // 左声道
        write_buffer_[i * 2 + 1] = processed_sample; // 右声道（复制相同的数据）
    }

    size_t bytes_written = 0;
    // 不能用 portMAX_DELAY：BT 音频模块一旦停时钟（换页/重连/省电），输出任务会
    // 永久阻塞并一直占着 data_if_mutex_，把输入/播放一起卡死。200ms 超时后按
    // 实际写入的样本数返回（可能为 0 或部分写入），上层丢帧，下一帧自然重试。
    esp_err_t err = i2s_channel_write(tx_handle_, write_buffer_.data(),
                                      slots * sizeof(int32_t), &bytes_written,
                                      pdMS_TO_TICKS(200));
    // 返回实际写入的采样点数量（以单声道计算），不触发 abort。
    const int written_samples = static_cast<int>(bytes_written / (2 * sizeof(int32_t)));
    if (err != ESP_OK)
    {
        // 限频告警：TTS 60ms 一帧，如果每帧都打日志会把串口和 CPU 打满。
        if (write_fail_count_++ % 25 == 0)
        {
            ESP_LOGW(TAG, "i2s write %s, wrote %d/%d samples",
                     esp_err_to_name(err), written_samples, samples);
        }
        return written_samples;
    }
    write_fail_count_ = 0;
    return written_samples;
}

int BTAudioCodec::Read(int16_t *dest, int samples)
{
    if (dest == nullptr || samples <= 0 || rx_handle_ == nullptr)
    {
        return 0;
    }
    // 与 Write 使用同一把 data_if_mutex_ 串行化 codec 数据接口：Write 的超时已收窄
    // 到 200ms，不会出现 BT 停时钟时一方永久占锁把另一方也卡死。
    std::lock_guard<std::mutex> lock(data_if_mutex_);
    size_t bytes_read = 0;

    read_buffer_.resize(static_cast<size_t>(samples));
    // 不能用 portMAX_DELAY：BT 音频模块一旦短暂停时钟（换页/重连/省电），
    // 调用者会永久阻塞。口语页的读麦循环卡在这里就再也回不来（tick 停止、
    // 电源键失效），只能重启设备。超时返回 0，让调用方下一轮重试。
    esp_err_t err = i2s_channel_read(rx_handle_, read_buffer_.data(),
                                     samples * sizeof(int32_t), &bytes_read,
                                     pdMS_TO_TICKS(200));
    if (err != ESP_OK)
    {
        return 0;
    }

    samples = bytes_read / sizeof(int32_t);
    for (int i = 0; i < samples; i++)
    {
        int32_t value = read_buffer_[i] >> 12;
        dest[i] = (value > INT16_MAX) ? INT16_MAX : (value < -INT16_MAX) ? -INT16_MAX
                                                                         : (int16_t)value;
    }
    return samples;
}
