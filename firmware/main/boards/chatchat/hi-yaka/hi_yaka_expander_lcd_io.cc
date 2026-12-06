#include "hi_yaka_expander_lcd_io.h"

#include "config.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>

#include <driver/parlio_tx.h>
#if CONFIG_HI_YAKA_LCD_GPIO_DIAGNOSTIC
#include <driver/gpio.h>
#include <esp_rom_sys.h>
#endif
#include <esp_heap_caps.h>
#include <esp_lcd_panel_commands.h>
#include <esp_lcd_panel_io_interface.h>
#include <esp_timer.h>

namespace {

constexpr size_t kSerialChunkBytes =
    YAKA_LCD_WIDTH * 20 * sizeof(uint16_t);
constexpr size_t kEncodedBytesPerSerialByte = 4;
constexpr size_t kEncodedChunkBytes =
    kSerialChunkBytes * kEncodedBytesPerSerialByte;

static_assert(kEncodedChunkBytes % sizeof(uint32_t) == 0);

struct ExpanderLcdIo {
    esp_lcd_panel_io_t base{};
    parlio_tx_unit_handle_t tx_unit = nullptr;
    HiYaKaPca9557* expander = nullptr;
    uint8_t* encoded_buffer = nullptr;
    bool clock_on_data_line = false;
    esp_lcd_panel_io_callbacks_t callbacks{};
    void* callback_context = nullptr;
    bool flush_pending = false;
#if CONFIG_HI_YAKA_FIRST_ARTICLE && !CONFIG_HI_YAKA_LCD_GPIO_DIAGNOSTIC
    bool profile_active = false;
    HiYaKaLcdTransferProfile profile{};
#endif
    std::mutex mutex;
};

ExpanderLcdIo* ToContext(esp_lcd_panel_io_t* io) {
    return reinterpret_cast<ExpanderLcdIo*>(io);
}

#if !CONFIG_HI_YAKA_LCD_GPIO_DIAGNOSTIC
void EncodeSerialBytes(const uint8_t* source, size_t size, uint8_t* destination) {
    // ESP32-C6 PARLIO cannot reliably terminate sub-32-bit DMA transfers. Use
    // a four-bit parallel bus with only data line 0 connected. Each source
    // bit becomes bit 0 of one four-bit bus cycle, so one serial byte becomes
    // exactly 32 DMA bits while still producing exactly eight LCD clocks.
    for (size_t index = 0; index < size; ++index) {
        const uint8_t value = source[index];
        destination[index * 4] =
            ((value & 0x80U) != 0 ? 0x10U : 0x00U) |
            ((value & 0x40U) != 0 ? 0x01U : 0x00U);
        destination[index * 4 + 1] =
            ((value & 0x20U) != 0 ? 0x10U : 0x00U) |
            ((value & 0x10U) != 0 ? 0x01U : 0x00U);
        destination[index * 4 + 2] =
            ((value & 0x08U) != 0 ? 0x10U : 0x00U) |
            ((value & 0x04U) != 0 ? 0x01U : 0x00U);
        destination[index * 4 + 3] =
            ((value & 0x02U) != 0 ? 0x10U : 0x00U) |
            ((value & 0x01U) != 0 ? 0x01U : 0x00U);
    }
}

// LSB packing sends four two-bit symbols from each output byte. Line 1
// emits low/high for each serial bit while line 0 holds that bit across both.
constexpr auto kDataAndClockWords = [] {
    std::array<uint32_t, 256> words{};
    for (unsigned value = 0; value < words.size(); ++value) {
        for (unsigned pair = 0; pair < 4; ++pair) {
            const unsigned shift = 7 - 2 * pair;
            const uint32_t packed = 0x88U | ((value >> shift) & 1U ? 0x05U : 0U) |
                                    ((value >> (shift - 1)) & 1U ? 0x50U : 0U);
            words[value] |= packed << (pair * 8);
        }
    }
    return words;
}();

static_assert(std::endian::native == std::endian::little);
static_assert(kDataAndClockWords[0x80] == 0x8888888dU);
static_assert(kDataAndClockWords[0x01] == 0xd8888888U);

void EncodeDataAndClock(const uint8_t* source, size_t size, uint8_t* destination) {
    // The DMA buffer is allocated on a uint32_t boundary.
    auto* output = std::assume_aligned<alignof(uint32_t)>(destination);
    for (size_t index = 0; index < size; ++index) {
        const uint32_t encoded = kDataAndClockWords[source[index]];
        std::memcpy(output + index * sizeof(encoded), &encoded, sizeof(encoded));
    }
}
#endif

esp_err_t Transmit(ExpanderLcdIo* context, const void* data, size_t size,
                   [[maybe_unused]] bool pixels = false) {
    if (size == 0) {
        return ESP_OK;
    }
    if (context == nullptr || data == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }

    const auto* source = static_cast<const uint8_t*>(data);
#if CONFIG_HI_YAKA_LCD_GPIO_DIAGNOSTIC
    // Mode 0: the module latches SDA on SCL's rising edge. The 1 us holds
    // make this an independent, deliberately slow reference transport.
    for (size_t index = 0; index < size; ++index) {
        for (int bit = 7; bit >= 0; --bit) {
            gpio_set_level(YAKA_LCD_MOSI_GPIO, (source[index] >> bit) & 1U);
            esp_rom_delay_us(1);
            gpio_set_level(YAKA_LCD_SCLK_GPIO, 1);
            esp_rom_delay_us(1);
            gpio_set_level(YAKA_LCD_SCLK_GPIO, 0);
        }
    }
    gpio_set_level(YAKA_LCD_MOSI_GPIO, 0);
    return ESP_OK;
#else
    if (context->tx_unit == nullptr || context->encoded_buffer == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    parlio_transmit_config_t transmit_config = {};
    transmit_config.idle_value = 0;

    while (size > 0) {
        const size_t chunk_size = std::min(size, kSerialChunkBytes);
#if CONFIG_HI_YAKA_FIRST_ARTICLE
        const int64_t encode_start = context->profile_active ? esp_timer_get_time() : 0;
#endif
        if (context->clock_on_data_line) {
            EncodeDataAndClock(source, chunk_size, context->encoded_buffer);
        } else {
            EncodeSerialBytes(source, chunk_size, context->encoded_buffer);
        }
#if CONFIG_HI_YAKA_FIRST_ARTICLE
        const int64_t dma_start = context->profile_active ? esp_timer_get_time() : 0;
#endif
        esp_err_t result = parlio_tx_unit_transmit(
            context->tx_unit, context->encoded_buffer, chunk_size * 32,
            &transmit_config);
        if (result == ESP_OK) {
            result = parlio_tx_unit_wait_all_done(context->tx_unit, 250);
        }
#if CONFIG_HI_YAKA_FIRST_ARTICLE
        if (context->profile_active) {
            const int64_t dma_us = esp_timer_get_time() - dma_start;
            context->profile.encode_us += dma_start - encode_start;
            if (pixels) {
                context->profile.pixel_dma_us += dma_us;
                ++context->profile.pixel_dma_calls;
            } else {
                context->profile.command_dma_us += dma_us;
                ++context->profile.command_dma_calls;
            }
        }
#endif
        if (result != ESP_OK) {
            return result;
        }
        source += chunk_size;
        size -= chunk_size;
    }
    return ESP_OK;
#endif
}

esp_err_t SetControl(ExpanderLcdIo* context, bool selected, bool data_mode) {
#if CONFIG_HI_YAKA_FIRST_ARTICLE && !CONFIG_HI_YAKA_LCD_GPIO_DIAGNOSTIC
    if (context->profile_active) {
        const int64_t start = esp_timer_get_time();
        const esp_err_t result = context->expander->SetLcdControl(selected, data_mode);
        const int64_t elapsed = esp_timer_get_time() - start;
        context->profile.control_us += elapsed;
        context->profile.max_control_us = std::max(context->profile.max_control_us, elapsed);
        ++context->profile.control_calls;
        return result;
    }
#endif
    return context->expander->SetLcdControl(selected, data_mode);
}

esp_err_t FinishTransaction(ExpanderLcdIo* context, esp_err_t result) {
    const esp_err_t deselect = SetControl(context, false, true);
    return result == ESP_OK ? deselect : result;
}

void NotifyColorDone(ExpanderLcdIo* context) {
    if (context->callbacks.on_color_trans_done != nullptr) {
        esp_lcd_panel_io_event_data_t event = {};
        context->callbacks.on_color_trans_done(
            &context->base, &event, context->callback_context);
    }
}

esp_err_t TxParam(esp_lcd_panel_io_t* io, int lcd_cmd, const void* param,
                  size_t param_size) {
    if (io == nullptr || (param_size > 0 && param == nullptr)) {
        return ESP_ERR_INVALID_ARG;
    }
    auto* context = ToContext(io);
    esp_err_t result = ESP_OK;
    bool release_failed_flush = false;
    {
        std::lock_guard<std::mutex> lock(context->mutex);
        if (lcd_cmd == LCD_CMD_CASET) {
            // ST7789 draw_bitmap starts every LVGL flush with CASET, followed
            // by RASET and a RAMWR color transaction. Remember that sequence
            // so a failed parameter transfer can release LVGL even though the
            // driver aborts before reaching TxColor.
            context->flush_pending = true;
        }

        result = SetControl(context, true, false);
        if (result == ESP_OK && lcd_cmd >= 0) {
            const uint8_t command = static_cast<uint8_t>(lcd_cmd);
            result = Transmit(context, &command, sizeof(command));
        }
        if (result == ESP_OK && param_size > 0) {
            result = SetControl(context, true, true);
            if (result == ESP_OK) {
                result = Transmit(context, param, param_size);
            }
        }
        result = FinishTransaction(context, result);
        if (result != ESP_OK && context->flush_pending) {
            context->flush_pending = false;
            release_failed_flush = true;
        }
    }
    if (release_failed_flush) {
        NotifyColorDone(context);
    }
    return result;
}

esp_err_t TxColor(esp_lcd_panel_io_t* io, int lcd_cmd, const void* color,
                  size_t color_size) {
    if (io == nullptr || (color_size > 0 && color == nullptr)) {
        return ESP_ERR_INVALID_ARG;
    }
    auto* context = ToContext(io);
    esp_err_t result = ESP_OK;
    {
        std::lock_guard<std::mutex> lock(context->mutex);
        result = SetControl(context, true, false);
        if (result == ESP_OK && lcd_cmd >= 0) {
            const uint8_t command = static_cast<uint8_t>(lcd_cmd);
            result = Transmit(context, &command, sizeof(command));
        }
        if (result == ESP_OK && color_size > 0) {
            result = SetControl(context, true, true);
            if (result == ESP_OK) {
                result = Transmit(context, color, color_size, true);
            }
        }
        result = FinishTransaction(context, result);
        context->flush_pending = false;
    }

    // This implementation is deliberately synchronous because CS and DC are
    // I2C-expander outputs. PARLIO provides the serial data clock without
    // consuming ESP32-C6's only user SPI controller, leaving SPI2 for TF.
    // LVGL must receive the flush-complete callback even when the underlying
    // transfer fails. Otherwise lv_refr waits forever and taskLVGL starves the
    // idle task. The return value still preserves the transport failure.
    NotifyColorDone(context);
    return result;
}

esp_err_t RxParam(esp_lcd_panel_io_t*, int, void*, size_t) {
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t RegisterCallbacks(esp_lcd_panel_io_t* io,
                            const esp_lcd_panel_io_callbacks_t* callbacks,
                            void* user_context) {
    if (io == nullptr || callbacks == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    auto* context = ToContext(io);
    std::lock_guard<std::mutex> lock(context->mutex);
    context->callbacks = *callbacks;
    context->callback_context = user_context;
    return ESP_OK;
}

esp_err_t DeleteIo(esp_lcd_panel_io_t* io) {
    if (io == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    auto* context = ToContext(io);
    esp_err_t result = ESP_OK;
    if (context->tx_unit != nullptr) {
        result = parlio_tx_unit_disable(context->tx_unit);
        if (result == ESP_OK) {
            result = parlio_del_tx_unit(context->tx_unit);
        }
    }
    free(context->encoded_buffer);
    delete context;
    return result;
}

}  // namespace

#if CONFIG_HI_YAKA_FIRST_ARTICLE && !CONFIG_HI_YAKA_LCD_GPIO_DIAGNOSTIC
void hi_yaka_start_lcd_transfer_profile(esp_lcd_panel_io_handle_t io) {
    auto* context = ToContext(io);
    std::lock_guard<std::mutex> lock(context->mutex);
    context->profile = {};
    context->profile_active = true;
}

HiYaKaLcdTransferProfile hi_yaka_end_lcd_transfer_profile(esp_lcd_panel_io_handle_t io) {
    auto* context = ToContext(io);
    std::lock_guard<std::mutex> lock(context->mutex);
    context->profile_active = false;
    return context->profile;
}
#endif

esp_err_t hi_yaka_new_expander_lcd_io(HiYaKaPca9557* expander, int clock_hz,
                                      esp_lcd_panel_io_handle_t* out_io, bool clock_on_data_line) {
    if (expander == nullptr || !expander->ready() || clock_hz <= 0 || out_io == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }

    auto* context = new (std::nothrow) ExpanderLcdIo();
    if (context == nullptr) {
        return ESP_ERR_NO_MEM;
    }
    context->expander = expander;
    context->clock_on_data_line = clock_on_data_line;
#if CONFIG_HI_YAKA_LCD_GPIO_DIAGNOSTIC
    gpio_config_t gpio_setup = {};
    gpio_setup.pin_bit_mask = (1ULL << YAKA_LCD_MOSI_GPIO) | (1ULL << YAKA_LCD_SCLK_GPIO);
    gpio_setup.mode = GPIO_MODE_OUTPUT;
    gpio_setup.pull_up_en = GPIO_PULLUP_DISABLE;
    gpio_setup.pull_down_en = GPIO_PULLDOWN_DISABLE;
    gpio_setup.intr_type = GPIO_INTR_DISABLE;
    esp_err_t result = gpio_config(&gpio_setup);
    if (result == ESP_OK) {
        result = gpio_set_level(YAKA_LCD_SCLK_GPIO, 0);
    }
    if (result == ESP_OK) {
        result = gpio_set_level(YAKA_LCD_MOSI_GPIO, 0);
    }
    if (result != ESP_OK) {
        delete context;
        return result;
    }
#else
    context->encoded_buffer = static_cast<uint8_t*>(heap_caps_aligned_alloc(
        sizeof(uint32_t), kEncodedChunkBytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
    if (context->encoded_buffer == nullptr) {
        delete context;
        return ESP_ERR_NO_MEM;
    }
#endif
    context->base.rx_param = RxParam;
    context->base.tx_param = TxParam;
    context->base.tx_color = TxColor;
    context->base.del = DeleteIo;
    context->base.register_event_callbacks = RegisterCallbacks;

#if !CONFIG_HI_YAKA_LCD_GPIO_DIAGNOSTIC
    parlio_tx_unit_config_t tx_config = {};
    tx_config.clk_src = PARLIO_CLK_SRC_DEFAULT;
    tx_config.clk_in_gpio_num = GPIO_NUM_NC;
    tx_config.output_clk_freq_hz = clock_on_data_line ? clock_hz * 2 : clock_hz;
    tx_config.data_width = clock_on_data_line ? 2 : 4;
    for (auto& gpio : tx_config.data_gpio_nums) {
        gpio = GPIO_NUM_NC;
    }
    tx_config.data_gpio_nums[0] = YAKA_LCD_MOSI_GPIO;
    if (clock_on_data_line) {
        tx_config.data_gpio_nums[1] = YAKA_LCD_SCLK_GPIO;
    }
    tx_config.clk_out_gpio_num = clock_on_data_line ? GPIO_NUM_NC : YAKA_LCD_SCLK_GPIO;
    tx_config.valid_gpio_num = GPIO_NUM_NC;
    tx_config.trans_queue_depth = 1;
    tx_config.max_transfer_size = kEncodedChunkBytes;
    tx_config.dma_burst_size = 64;
    tx_config.shift_edge = PARLIO_SHIFT_EDGE_NEG;
    tx_config.bit_pack_order =
        clock_on_data_line ? PARLIO_BIT_PACK_ORDER_LSB : PARLIO_BIT_PACK_ORDER_MSB;

    esp_err_t result = parlio_new_tx_unit(&tx_config, &context->tx_unit);
    if (result == ESP_OK) {
        result = parlio_tx_unit_enable(context->tx_unit);
    }
    if (result != ESP_OK) {
        if (context->tx_unit != nullptr) {
            parlio_del_tx_unit(context->tx_unit);
        }
        free(context->encoded_buffer);
        delete context;
        return result;
    }
#endif

    *out_io = &context->base;
    return ESP_OK;
}
