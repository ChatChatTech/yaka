#pragma once

#include <stdint.h>

enum { GAME_ROM_SIZE = 1024, GAME_COUNT = 3 };

typedef struct {
    const char *title;
    const char *description;
    const char *rom_path;
    const char *stage_path;
    const char *save_paths[2];
    const uint8_t *embedded;
    unsigned display_frameskip;
} GameSpec;

#ifdef __cplusplus
extern "C" {
#endif

const GameSpec *game_catalog(unsigned index);

#ifdef __cplusplus
}
#endif
