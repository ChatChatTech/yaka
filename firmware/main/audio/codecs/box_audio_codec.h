#ifndef _BOX_AUDIO_CODEC_H
#define _BOX_AUDIO_CODEC_H

#include "audio_codec.h"

#include <driver/i2c_types.h>
#include <driver/i2s_common.h>
#include <esp_codec_dev.h>
#include <esp_codec_dev_defaults.h>
#include <mutex>

class BoxAudioCodec : public AudioCodec {
private:
    const audio_codec_data_if_t* data_if_ = nullptr;
    const audio_codec_ctrl_if_t* out_ctrl_if_ = nullptr;
    const audio_codec_if_t* out_codec_if_ = nullptr;
    const audio_codec_ctrl_if_t* in_ctrl_if_ = nullptr;
    const audio_codec_if_t* in_codec_if_ = nullptr;
    const audio_codec_gpio_if_t* gpio_if_ = nullptr;

    esp_codec_dev_handle_t output_dev_ = nullptr;
    esp_codec_dev_handle_t input_dev_ = nullptr;
    std::mutex data_if_mutex_;
    int reference_gain_channel_ = -1;
    float reference_gain_ = 0.0f;
    bool speaker_pa_enabled_ = true;
    bool std_stereo_input_ = false;
    bool digital_output_observed_ = false;
    bool graceful_init_failure_ = false;
    bool ready_ = false;
    bool tx_enabled_ = false;
    bool rx_enabled_ = false;
    bool i2s_event_callbacks_ready_ = false;

    bool CreateDuplexChannels(gpio_num_t mclk, gpio_num_t bclk, gpio_num_t ws, gpio_num_t dout,
                              gpio_num_t din, const i2s_event_callbacks_t* event_callbacks,
                              void* event_context);

    virtual int Read(int16_t* dest, int samples) override;
    virtual int Write(const int16_t* data, int samples) override;

public:
    BoxAudioCodec(void* i2c_master_handle, int input_sample_rate, int output_sample_rate,
                  gpio_num_t mclk, gpio_num_t bclk, gpio_num_t ws, gpio_num_t dout, gpio_num_t din,
                  gpio_num_t pa_pin, uint8_t es8311_addr, uint8_t es7210_addr, bool input_reference,
                  float input_gain = 30.0f, int reference_gain_channel = -1,
                  float reference_gain = 0.0f, i2c_port_t i2c_port = static_cast<i2c_port_t>(1),
                  uint32_t es7210_mic_mask = ES7210_SEL_MIC1 | ES7210_SEL_MIC2 | ES7210_SEL_MIC3 |
                                             ES7210_SEL_MIC4,
                  bool speaker_pa_enabled = true, bool std_stereo_input = false,
                  bool graceful_init_failure = false,
                  const i2s_event_callbacks_t* event_callbacks = nullptr,
                  void* event_context = nullptr);
    virtual ~BoxAudioCodec();

    bool ready() const { return ready_; }
    bool i2s_event_callbacks_ready() const { return i2s_event_callbacks_ready_; }

    virtual void SetOutputVolume(int volume) override;
    virtual void EnableInput(bool enable) override;
    virtual void EnableOutput(bool enable) override;

    // Bounded raw checks for first-board audio bring-up. These do not change
    // codec configuration or enable the speaker amplifier.
    void LogInputDiagnostics();
};

#endif // _BOX_AUDIO_CODEC_H
