#include "game_audio.h"

#include <inttypes.h>
#include <string.h>

#include "config.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "esp_codec_dev_defaults.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mgba/core/core.h"
#include "mgba/gba/interface.h"
#include "mgba/core/blip_buf.h"

enum {
    sample_rate = 16000,
    block_frames = 240,
    dma_depth = 3,
    pending_capacity = 512,
};
static const char *const tag = "mgba_audio";
static i2s_chan_handle_t tx;
static const audio_codec_ctrl_if_t *control;
static const audio_codec_if_t *codec;
static struct blip_t *left;
static struct blip_t *right;
static int16_t pcm[2 * pending_capacity];
static int pending;
static uint32_t submitted;
static uint32_t underflow_frames;
static uint32_t written_total;
static unsigned peak;
static int64_t playback_started;

static bool SetUpCodec(void *bus)
{
    audio_codec_i2c_cfg_t i2c = {
        .port = YAKA_I2C_PORT, .addr = YAKA_ES8311_CODEC_ADDRESS, .bus_handle = bus,
        .clock_speed_hz = 100000,
    };
    control = audio_codec_new_i2c_ctrl(&i2c);
    if (!control) return false;
    uint8_t reset = 0x1f;
    if (control->write_reg(control, 0, 1, &reset, 1) != ESP_CODEC_DEV_OK) return false;
    vTaskDelay(pdMS_TO_TICKS(10));
    es8311_codec_cfg_t config = {
        .ctrl_if = control, .codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC,
        .pa_pin = GPIO_NUM_NC, .use_mclk = true, .mclk_div = 256,
    };
    codec = es8311_codec_new(&config);
    if (!codec) return false;
    esp_codec_dev_sample_info_t format = {
        .bits_per_sample = 16, .channel = 2, .sample_rate = sample_rate, .mclk_multiple = 256,
    };
    return codec->set_fs(codec, &format) == ESP_CODEC_DEV_OK &&
           codec->enable(codec, true) == ESP_CODEC_DEV_OK &&
           codec->set_vol(codec, -18.0f) == ESP_CODEC_DEV_OK;
}

esp_err_t game_audio_start(void *bus, struct mCore *core)
{
    i2s_chan_config_t channel = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    channel.dma_desc_num = dma_depth;
    channel.dma_frame_num = block_frames;
    channel.auto_clear = true;
    esp_err_t result = i2s_new_channel(&channel, &tx, NULL);
    if (result != ESP_OK) return result;

    const i2s_std_config_t config = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(sample_rate),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = YAKA_AUDIO_MCLK_GPIO, .bclk = YAKA_AUDIO_BCLK_GPIO, .ws = YAKA_AUDIO_WS_GPIO,
            .dout = YAKA_AUDIO_DOUT_GPIO, .din = I2S_GPIO_UNUSED,
        },
    };
    result = i2s_channel_init_std_mode(tx, &config);
    if (result != ESP_OK) goto fail;
    if (!SetUpCodec(bus)) {
        result = ESP_FAIL;
        goto fail;
    }

    left = core->getAudioChannel(core, 0);
    right = core->getAudioChannel(core, 1);
    if (!left || !right) {
        result = ESP_ERR_INVALID_STATE;
        goto fail;
    }
    blip_clear(left);
    blip_clear(right);
    blip_set_rates(left, core->frequency(core), sample_rate);
    blip_set_rates(right, core->frequency(core), sample_rate);
    core->setAudioBufferSize(core, 1024);

    for (unsigned i = 0; i < dma_depth; ++i) {
        size_t bytes = 0;
        result = i2s_channel_preload_data(tx, pcm, block_frames * 2 * sizeof(int16_t), &bytes);
        if (result != ESP_OK) goto fail;
        written_total += bytes / (2 * sizeof(int16_t));
    }
    result = i2s_channel_enable(tx);
    if (result != ESP_OK) goto fail;
    playback_started = esp_timer_get_time();
    gpio_set_level(YAKA_AUDIO_PA_ENABLE_GPIO, 1);
    ESP_LOGI(tag, "I2S and ES8311 ready sample_rate=%d dma_frames=%u", sample_rate, written_total);
    return ESP_OK;

fail:
    if (codec) audio_codec_delete_codec_if(codec);
    if (control) audio_codec_delete_ctrl_if(control);
    i2s_del_channel(tx);
    tx = NULL;
    return result;
}

void game_audio_submit(void)
{
    if (!tx) return;
    const uint32_t expected = (esp_timer_get_time() - playback_started) * sample_rate / 1000000;
    const int32_t backlog = expected - written_total;
    if (backlog > 0) {
        underflow_frames += backlog;
        written_total += backlog;
    }

    int available = blip_samples_avail(left);
    const int right_ready = blip_samples_avail(right);
    if (right_ready < available) available = right_ready;
    const int room = pending_capacity - pending;
    const int frames = available < room ? available : room;
    if (frames > 0) {
        int16_t *tail = pcm + 2 * pending;
        blip_read_samples(left, tail, frames, 1);
        blip_read_samples(right, tail + 1, frames, 1);
        for (int i = 0; i < 2 * frames; ++i) {
            const unsigned amplitude = tail[i] < 0 ? -(int)tail[i] : tail[i];
            if (amplitude > peak) peak = amplitude;
        }
        pending += frames;
    }
    if (pending == 0) return;

    size_t bytes = 0;
    i2s_channel_write(tx, pcm, pending * 2 * sizeof(int16_t), &bytes, 1);
    const int sent = bytes / (2 * sizeof(int16_t));
    pending -= sent;
    written_total += sent;
    submitted += sent;
    if (sent && pending) memmove(pcm, pcm + 2 * sent, pending * 2 * sizeof(int16_t));
}

void game_audio_report(void)
{
    if (!tx) return;
    ESP_LOGI(tag, "pcm_submitted=%" PRIu32
                  " pcm_underrun_est=%" PRIu32 " pcm_peak=%u pcm_pending=%d", submitted, underflow_frames, peak, pending);
    submitted = underflow_frames = peak = 0;
}
