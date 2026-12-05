#pragma once

#include <stdint.h>

#include "esp_err.h"

struct mCore;

esp_err_t game_audio_start(void *i2c, struct mCore *core);
void game_audio_submit(void);
void game_audio_report(void);
