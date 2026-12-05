#include "game_catalog.h"

extern const uint8_t dot_hunt[] asm("_binary_dothunt2_gba_start");
extern const uint8_t lane_dash[] asm("_binary_lanedash_gba_start");
extern const uint8_t signal_match[] asm("_binary_signalm_gba_start");

static const GameSpec games[GAME_COUNT] = {
    {
        "DOT HUNT", "CHASE THE GOLD",
        "/sdcard/MGBA/DOTHUNT2.GBA", "/sdcard/MGBA/DOTHUNT2.TMP",
#ifdef MGBA_GAME_AUTOTEST
        {"/sdcard/MGBA/DH2UI0.DAT", "/sdcard/MGBA/DH2UI1.DAT"},
#else
        {"/sdcard/MGBA/DH2SAVE0.DAT", "/sdcard/MGBA/DH2SAVE1.DAT"},
#endif
        dot_hunt, 0,
    },
    {
        "LANE DASH", "DODGE FALLING BLOCKS",
        "/sdcard/MGBA/LANEDASH.GBA", "/sdcard/MGBA/LANEDASH.TMP",
#ifdef MGBA_GAME_AUTOTEST
        {"/sdcard/MGBA/LDUI0.DAT", "/sdcard/MGBA/LDUI1.DAT"},
#else
        {"/sdcard/MGBA/LDSAVE0.DAT", "/sdcard/MGBA/LDSAVE1.DAT"},
#endif
        lane_dash, 1,
    },
    {
        "SIGNAL MATCH", "MATCH THE LIT CUE",
        "/sdcard/MGBA/SIGNALM.GBA", "/sdcard/MGBA/SIGNALM.TMP",
#ifdef MGBA_GAME_AUTOTEST
        {"/sdcard/MGBA/SMUI0.DAT", "/sdcard/MGBA/SMUI1.DAT"},
#else
        {"/sdcard/MGBA/SMSAVE0.DAT", "/sdcard/MGBA/SMSAVE1.DAT"},
#endif
        signal_match, 0,
    },
};

const GameSpec *game_catalog(unsigned index)
{
    return index < GAME_COUNT ? &games[index] : 0;
}
