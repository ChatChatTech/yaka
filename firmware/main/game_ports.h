#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "game_catalog.h"
#ifdef MGBA_TF_ROM_SRAM_LIBRARY
#include "game_sram_device.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t game_prepare_tf(uint8_t* scratch);
esp_err_t game_load_from_tf(uint8_t* rom, const GameSpec* game, uint32_t* best);
esp_err_t game_save_to_tf(const GameSpec* game, uint32_t best);
esp_err_t game_input_start(void);
uint32_t game_input_keys(void);
int game_input_millivolts(void);
#ifdef MGBA_TF_ROM_SRAM_LIBRARY
esp_err_t game_save_sram_receipt(const GameSramRestore *snapshot, uint32_t reset_reason);
#endif

#ifdef MGBA_DOT_HUNT_ACTION_TRACE
uint32_t game_input_keys_with_millivolts(int* millivolts);
enum { GAME_ACTION_TRACE_LIMIT = 32 };
typedef struct {
    uint16_t live;
    uint16_t applied;
    int16_t adc_mv;
    int16_t x;
    int16_t y;
    uint8_t paused;
    uint8_t reserved;
} GameActionSample;

void game_log_action_sample(const GameActionSample* sample, bool autotest);
#ifndef MGBA_GAME_AUTOTEST
esp_err_t game_save_action_trace(const GameActionSample* samples, size_t count);
#endif
#endif

#ifdef __cplusplus
}
#endif
