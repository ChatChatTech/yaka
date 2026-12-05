#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

esp_err_t game_sram_open(const void *rom, size_t length, bool *recognized, bool *recovered);
esp_err_t game_sram_error(void);

#ifdef MGBA_TF_ROM_SRAM_LIBRARY
typedef struct {
    uint32_t cartridge;
    uint32_t data_crc;
    uint32_t sequence;
    uint32_t slot;
} GameSramRestore;

bool game_sram_restored_snapshot(GameSramRestore *snapshot);
esp_err_t game_sram_autosave(int64_t now);
esp_err_t game_sram_flush(const char *reason);
#endif
esp_err_t game_sram_checkpoint(bool save);
unsigned game_sram_keys(bool recovered, unsigned frame);
#ifdef MGBA_TF_ROM_CASCADE7_PAGED_SRAM
esp_err_t game_sram_cascade7_checkpoint(bool commit, uint32_t expected);
#endif

#ifdef MGBA_B474_SRAM_TORN_HEADER
esp_err_t game_sram_fault_probe(void);
#endif
