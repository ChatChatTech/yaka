#include "lcd_probe.h"

#include <algorithm>
#include <cstring>
#include <inttypes.h>
#include <new>

#include "config.h"
#include "esp_check.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hi_yaka_expander_lcd_io.h"

namespace {
constexpr int kWidth = 240;
constexpr int kHeight = 160;
constexpr int kX = (YAKA_LCD_VIEW_WIDTH - kWidth) / 2;
constexpr int kY = (YAKA_LCD_VIEW_HEIGHT - kHeight) / 2;

i2c_master_bus_handle_t bus = nullptr;
HiYaKaPca9557 *expander = nullptr;
esp_lcd_panel_io_handle_t io = nullptr;
esp_lcd_panel_handle_t panel = nullptr;
constexpr int kBatchRows = MGBA_LCD_BATCH_ROWS;
static_assert(kHeight % kBatchRows == 0);
uint16_t wire_rows[kBatchRows][kWidth];
bool window_open;
#ifdef HI_YAKA_LCD_DEFER_STREAM_DMA
bool defer_stream_dma;
#endif
bool backlight_on;
int64_t setup_us;
int64_t pixel_us;
int64_t finish_us;
int rows_written;
#ifdef MGBA_GAME_DIRTY_ROWS
uint32_t previous_crc[kHeight / kBatchRows];
uint32_t batch_crc;
bool force_redraw;
int refresh_batch;
#endif

esp_err_t ClearPanel()
{
    constexpr auto x0 = YAKA_LCD_VIEW_GAP_X;
    constexpr auto y0 = YAKA_LCD_VIEW_GAP_Y;
    constexpr size_t kFullBytes = YAKA_LCD_VIEW_WIDTH * YAKA_LCD_VIEW_HEIGHT * sizeof(uint16_t);
    std::memset(wire_rows, 0, sizeof(wire_rows));
    const int64_t start = esp_timer_get_time();
    ESP_RETURN_ON_ERROR(hi_yaka_lcd_begin_pixels(
                            io, x0, y0, x0 + YAKA_LCD_VIEW_WIDTH - 1, y0 + YAKA_LCD_VIEW_HEIGHT - 1),
                        "mgba_lcd", "begin full clear");
    for (size_t remaining = kFullBytes; remaining != 0;) {
        const size_t size = std::min(remaining, sizeof(wire_rows));
        ESP_RETURN_ON_ERROR(hi_yaka_lcd_write_pixels(io, wire_rows, size), "mgba_lcd", "clear pixels");
        remaining -= size;
        if (CONFIG_HI_YAKA_LCD_GPIO_DIAGNOSTIC) vTaskDelay(1);
    }
    ESP_RETURN_ON_ERROR(hi_yaka_lcd_end_pixels(io), "mgba_lcd", "end full clear");
    ESP_LOGI("mgba_lcd", "clear=PASS bytes=%zu elapsed_us=%" PRId64, kFullBytes, esp_timer_get_time() - start);
    return ESP_OK;
}

esp_err_t InitPanel()
{
    i2c_master_bus_config_t i2c_config{};
    i2c_config.i2c_port = YAKA_I2C_PORT;
    i2c_config.sda_io_num = YAKA_I2C_SDA_GPIO;
    i2c_config.scl_io_num = YAKA_I2C_SCL_GPIO;
    i2c_config.clk_source = I2C_CLK_SRC_DEFAULT;
    i2c_config.glitch_ignore_cnt = 7;
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&i2c_config, &bus), "mgba_lcd", "I2C bus");

    expander = new (std::nothrow) HiYaKaPca9557(bus);
    ESP_RETURN_ON_FALSE(expander != nullptr, ESP_ERR_NO_MEM, "mgba_lcd", "PCA9557");
    ESP_RETURN_ON_ERROR(expander->InitializeSafe(), "mgba_lcd", "PCA9557 safe state");
#ifdef HI_YAKA_LCD_SYNTH_CLOCK
    constexpr const char* kParlioMode = "parlio_synth";
#else
    constexpr const char* kParlioMode = "parlio_native_clock";
#endif
    ESP_LOGI("mgba_lcd", "transport=%s requested_sclk=%d",
             CONFIG_HI_YAKA_LCD_GPIO_DIAGNOSTIC ? "gpio" : kParlioMode,
             CONFIG_HI_YAKA_LCD_GPIO_DIAGNOSTIC ? 0 : MGBA_LCD_SCLK_HZ);
    ESP_RETURN_ON_ERROR(hi_yaka_new_expander_lcd_io(expander, MGBA_LCD_SCLK_HZ, &io),
                        "mgba_lcd", "LCD transport");
    vTaskDelay(pdMS_TO_TICKS(20));
    ESP_RETURN_ON_ERROR(expander->SetOutputBit(YAKA_PCA9557_LCD_RST_BIT, true),
                        "mgba_lcd", "release LCD reset");
    vTaskDelay(pdMS_TO_TICKS(120));

    esp_lcd_panel_dev_config_t config{};
    config.reset_gpio_num = GPIO_NUM_NC;
    config.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
    config.bits_per_pixel = 16;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_st7789(io, &config, &panel), "mgba_lcd", "ST7789");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(panel), "mgba_lcd", "panel reset");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(panel), "mgba_lcd", "panel init");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_swap_xy(panel, true), "mgba_lcd", "landscape orientation");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_mirror(panel, false, true), "mgba_lcd", "mirror");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_set_gap(panel, YAKA_LCD_VIEW_GAP_X, YAKA_LCD_VIEW_GAP_Y),
                        "mgba_lcd", "set view offset");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_invert_color(panel, true), "mgba_lcd", "invert color");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_disp_on_off(panel, true), "mgba_lcd", "display on");
    return ClearPanel();
}
}  // namespace

extern "C" void *lcd_probe_i2c_bus(void)
{
    return bus;
}

extern "C" esp_err_t lcd_probe_init(void)
{
    return InitPanel();
}

#ifdef HI_YAKA_LCD_DEFER_STREAM_DMA
extern "C" void lcd_probe_set_deferred_dma(void)
{
    defer_stream_dma = true;
}
#endif

extern "C" esp_err_t lcd_probe_write_row(int y, const uint16_t *pixels)
{
    if (panel == nullptr || pixels == nullptr || y < 0 || y >= kHeight) {
        return ESP_ERR_INVALID_ARG;
    }

    if (y == 0) {
        setup_us = pixel_us = finish_us = 0;
        rows_written = 0;
        const int x0 = kX + YAKA_LCD_VIEW_GAP_X;
        const int y0 = kY + YAKA_LCD_VIEW_GAP_Y;
        const int64_t start = esp_timer_get_time();
        const esp_err_t result =
            hi_yaka_lcd_begin_pixels(io, x0, y0, x0 + kWidth - 1, y0 + kHeight - 1);
        setup_us = esp_timer_get_time() - start;
        ESP_RETURN_ON_ERROR(result, "mgba_lcd", "begin game window");
        window_open = true;
    }
    const int row_in_batch = y % kBatchRows;
    for (int x = 0; x < kWidth; ++x) {
        wire_rows[row_in_batch][x] = __builtin_bswap16(pixels[x]);
    }
    if (row_in_batch + 1 != kBatchRows) return ESP_OK;
    const int64_t start = esp_timer_get_time();
    const esp_err_t write = hi_yaka_lcd_write_pixels(io, wire_rows, sizeof(wire_rows));
    pixel_us += esp_timer_get_time() - start;
    if (write != ESP_OK) {
        window_open = false;
        return write;
    }
    rows_written += kBatchRows;
    if ((y & 7) == 7 && CONFIG_HI_YAKA_LCD_GPIO_DIAGNOSTIC) {
        vTaskDelay(1);
    }
    if (y + 1 == kHeight) {
        const int64_t finish_start = esp_timer_get_time();
        const esp_err_t close = hi_yaka_lcd_end_pixels(io);
        window_open = false;
        ESP_RETURN_ON_ERROR(close, "mgba_lcd", "end game window");
        if (!backlight_on) {
            ESP_RETURN_ON_ERROR(expander->SetOutputBit(YAKA_PCA9557_LCD_BL_BIT, true),
                                "mgba_lcd", "enable backlight");
            backlight_on = true;
        }
        finish_us = esp_timer_get_time() - finish_start;
    }
    return ESP_OK;
}

extern "C" void lcd_probe_finish(bool report)
{
    if (window_open) {
        const esp_err_t result = hi_yaka_lcd_end_pixels(io);
        if (result != ESP_OK) ESP_LOGE("mgba_lcd", "release partial window: %s", esp_err_to_name(result));
        window_open = false;
    }
    if (report) {
        ESP_LOGI("mgba_lcd", "rows=%d batch_rows=%d window_us=%" PRId64
                             " pixel_tx_us=%" PRId64 " finish_us=%" PRId64,
                 rows_written, kBatchRows, setup_us, pixel_us, finish_us);
    }
}

#ifdef MGBA_GAME_DIRTY_ROWS
extern "C" void lcd_probe_begin_delta_frame(bool force, int selected_batch)
{
    force_redraw = force;
    refresh_batch = selected_batch;
    rows_written = 0;
    batch_crc = 0;
}

extern "C" esp_err_t lcd_probe_write_delta_row(int y, const uint16_t *pixels)
{
    if (panel == nullptr || pixels == nullptr || y < 0 || y >= kHeight) {
        return ESP_ERR_INVALID_ARG;
    }
    const int row = y % kBatchRows;
    const int batch = y / kBatchRows;
    batch_crc = esp_rom_crc32_le(batch_crc, reinterpret_cast<const uint8_t *>(pixels), sizeof(wire_rows[0]));
    for (int x = 0; x < kWidth; ++x) wire_rows[row][x] = __builtin_bswap16(pixels[x]);
    if (row + 1 != kBatchRows) return ESP_OK;

    if (!force_redraw && refresh_batch != batch && previous_crc[batch] == batch_crc) {
        batch_crc = 0;
        if (!window_open) return ESP_OK;
        window_open = false;
        return hi_yaka_lcd_end_pixels(io);
    }
    if (!window_open) {
        const int x0 = kX + YAKA_LCD_VIEW_GAP_X;
        const int y0 = kY + YAKA_LCD_VIEW_GAP_Y;
        const int first = y0 + y + 1 - kBatchRows;
        ESP_RETURN_ON_ERROR(hi_yaka_lcd_begin_pixels(io, x0, first, x0 + kWidth - 1, y0 + kHeight - 1),
                            "mgba_lcd", "begin delta window");
        window_open = true;
    }
#ifdef HI_YAKA_LCD_DEFER_STREAM_DMA
    const esp_err_t result = defer_stream_dma
        ? hi_yaka_lcd_queue_pixels(io, wire_rows, sizeof(wire_rows))
        : hi_yaka_lcd_write_pixels(io, wire_rows, sizeof(wire_rows));
#else
    const esp_err_t result = hi_yaka_lcd_write_pixels(io, wire_rows, sizeof(wire_rows));
#endif
    if (result != ESP_OK) {
#ifdef HI_YAKA_LCD_DEFER_STREAM_DMA
        // The deferred API keeps the stream open so finish can drain and close it.
        if (defer_stream_dma) return result;
#endif
        window_open = false;
        return result;
    }
    previous_crc[batch] = batch_crc;
    batch_crc = 0;
    rows_written += kBatchRows;

    if (y + 1 == kHeight) {
        window_open = false;
        ESP_RETURN_ON_ERROR(hi_yaka_lcd_end_pixels(io), "mgba_lcd", "finish delta window");
    }
    if (!backlight_on && !window_open) {
        ESP_RETURN_ON_ERROR(expander->SetOutputBit(YAKA_PCA9557_LCD_BL_BIT, true),
                            "mgba_lcd", "enable backlight");
        backlight_on = true;
    }
    return ESP_OK;
}

extern "C" esp_err_t lcd_probe_skip_delta_row(int y)
{
    if (y % kBatchRows == 0 && window_open) {
        window_open = false;
        return hi_yaka_lcd_end_pixels(io);
    }
    return ESP_OK;
}

extern "C" unsigned lcd_probe_delta_rows_sent(void)
{
    return rows_written;
}
#endif
