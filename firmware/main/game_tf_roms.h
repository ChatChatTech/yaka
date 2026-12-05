#pragma once
#include <stddef.h>

enum { TF_ROM_ENTRY_MAX = 24, TF_ROM_NAME_MAX = 64, TF_ROM_BYTES_MAX = 8 * 1024 * 1024 };

typedef struct {
    unsigned count;
    char name[TF_ROM_ENTRY_MAX][TF_ROM_NAME_MAX];
} TfRomLibrary;

#ifdef __cplusplus
extern "C" {
#endif

#ifdef MGBA_TF_ROM_BOARD_PROBE
#define TF_ROM_PROBE_NAME "HYAKAMAP.GBA"
#elif defined(MGBA_TF_ROM_UCITY_BENCHMARK)
#define TF_ROM_PROBE_NAME "UCITYP.GBA"
#elif defined(MGBA_TF_ROM_CASCADE7_BENCHMARK)
#define TF_ROM_PROBE_NAME "CASCADE7.GBA"
#define TF_ROM_PROBE_SIZE 0x40000u
#define TF_ROM_PROBE_CRC 0xc4fe9145u
#endif
#ifdef TF_ROM_PROBE_NAME
int game_prepare_tf_rom_probe(void);
#endif
int game_scan_tf_roms(TfRomLibrary* library);
int game_stage_tf_rom(const char* name, const void** image, size_t* length);
int game_show_tf_error(unsigned short* row, const char* message);

#ifdef __cplusplus
}
#endif
