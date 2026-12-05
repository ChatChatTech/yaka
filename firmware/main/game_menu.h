#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef MGBA_TF_ROM_LIBRARY
#include "game_tf_roms.h"
int game_menu_select(uint16_t *scanline, bool tf_ready, const TfRomLibrary *library);
#else
int game_menu_select(uint16_t *scanline, bool tf_ready);
#endif
