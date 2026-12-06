#ifndef HI_YAKA_EXPANDER_LCD_IO_H_
#define HI_YAKA_EXPANDER_LCD_IO_H_

#include "hi_yaka_pca9557.h"

#include <esp_lcd_panel_io.h>

esp_err_t hi_yaka_new_expander_lcd_io(HiYaKaPca9557* expander, int clock_hz,
                                      esp_lcd_panel_io_handle_t* out_io,
                                      bool clock_on_data_line = false);

#if CONFIG_HI_YAKA_FIRST_ARTICLE && !CONFIG_HI_YAKA_LCD_GPIO_DIAGNOSTIC
struct HiYaKaLcdTransferProfile {
    int64_t control_us = 0;
    int64_t max_control_us = 0;
    int64_t encode_us = 0;
    int64_t command_dma_us = 0;
    int64_t pixel_dma_us = 0;
    unsigned control_calls = 0;
    unsigned command_dma_calls = 0;
    unsigned pixel_dma_calls = 0;
};

void hi_yaka_start_lcd_transfer_profile(esp_lcd_panel_io_handle_t io);
HiYaKaLcdTransferProfile hi_yaka_end_lcd_transfer_profile(esp_lcd_panel_io_handle_t io);
#endif

#endif  // HI_YAKA_EXPANDER_LCD_IO_H_
