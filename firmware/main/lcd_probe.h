#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t lcd_probe_init(void);
#ifdef HI_YAKA_LCD_DEFER_STREAM_DMA
void lcd_probe_set_deferred_dma(void);
#endif
void *lcd_probe_i2c_bus(void);
void lcd_probe_finish(bool report);
void lcd_probe_begin_delta_frame(bool force, int refresh_batch);
esp_err_t lcd_probe_write_delta_row(int y, const uint16_t *pixels);
unsigned lcd_probe_delta_rows_sent(void);
esp_err_t lcd_probe_skip_delta_row(int y);
esp_err_t lcd_probe_write_row(int y, const uint16_t *pixels);

#ifdef __cplusplus
}
#endif
