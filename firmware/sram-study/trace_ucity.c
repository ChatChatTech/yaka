#include <assert.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <mgba/core/core.h>
#include <mgba/core/log.h>
#include <mgba/gba/core.h>
#include <mgba/internal/gba/gba.h>
#include <mgba-util/vfs.h>

#ifdef HIYAKA_HOST_PAGED_SRAM
#include "sram_store.h"

static uint8_t nor[SRAM_STORE_BYTES];
static SramStore paged;

static bool nor_read(void *context, size_t address, void *out, size_t len)
{
    (void)context;
    assert(address + len <= sizeof(nor));
    memcpy(out, nor + address, len);
    return true;
}

static bool nor_erase(void *context, size_t address)
{
    (void)context;
    assert(address % SRAM_PAGE_BYTES == 0 && address + SRAM_PAGE_BYTES <= sizeof(nor));
    memset(nor + address, 0xff, SRAM_PAGE_BYTES);
    return true;
}

static bool nor_program(void *context, size_t address, const void *in, size_t len)
{
    (void)context;
    assert(address % 4 == 0 && len % 4 == 0 && address + len <= sizeof(nor));
    for (size_t i = 0; i < len; ++i) {
        uint8_t byte = ((const uint8_t *)in)[i];
        assert((byte & ~nor[address + i]) == 0);
        nor[address + i] &= byte;
    }
    return true;
}

static uint32_t nor_crc(uint32_t crc, const void *data, size_t len)
{
    crc = ~crc;
    for (size_t i = 0; i < len; ++i) {
        crc ^= ((const uint8_t *)data)[i];
        for (unsigned bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320 : 0);
        }
    }
    return ~crc;
}

bool benchmark_paged_sram_active(void)
{
    return true;
}

uint8_t benchmark_paged_sram_read(size_t address)
{
    uint8_t value;
    assert(sram_store_read(&paged, address, &value));
    return value;
}

void benchmark_paged_sram_write(size_t address, uint8_t value)
{
    assert(sram_store_write(&paged, address, value));
}

static const SramBackend backend = {
    .read = nor_read, .erase_page = nor_erase, .program = nor_program, .crc = nor_crc
};
static const uint32_t rom_crc = 0x340e5818;
#endif

static color_t screen[240 * 160];
static FILE *trace;
static uint32_t (*original_read)(struct ARMCore*, uint32_t, int*);
static void (*original_write)(struct ARMCore*, uint32_t, int8_t, int*);
static uint64_t reads, writes;
static unsigned read_sizes[3], write_sizes[3];
static uint32_t (*original_read16)(struct ARMCore*, uint32_t, int*);
static uint32_t (*original_read32)(struct ARMCore*, uint32_t, int*);
static void (*original_write16)(struct ARMCore*, uint32_t, int16_t, int*);
static void (*original_write32)(struct ARMCore*, uint32_t, int32_t, int*);

static int is_sram(uint32_t addr)
{
    return (addr >> 24) == 0x0e || (addr >> 24) == 0x0f;
}

static void event(unsigned char op, unsigned position, unsigned char value)
{
    const unsigned char bytes[] = {op, position & 255, (position >> 8) & 255, value};
    assert(fwrite(bytes, sizeof(bytes), 1, trace) == 1);
}

static uint32_t observe_read(struct ARMCore* cpu, uint32_t addr, int* cycles)
{
    const uint32_t result = original_read(cpu, addr, cycles);
    if (is_sram(addr)) {
        ++reads;
        ++read_sizes[0];
        event('R', addr & 0x7fff, result);
    }
    return result;
}

static void observe_write(struct ARMCore* cpu, uint32_t addr, int8_t value, int* cycles)
{
    original_write(cpu, addr, value, cycles);
    if (is_sram(addr)) {
        ++writes;
        ++write_sizes[0];
        event('W', addr & 0x7fff, (uint8_t)value);
    }
}

static uint32_t observe_read16(struct ARMCore* cpu, uint32_t addr, int* cycles)
{
    if (is_sram(addr)) ++read_sizes[1];
    return original_read16(cpu, addr, cycles);
}

static uint32_t observe_read32(struct ARMCore* cpu, uint32_t addr, int* cycles)
{
    if (is_sram(addr)) ++read_sizes[2];
    return original_read32(cpu, addr, cycles);
}

static void observe_write16(struct ARMCore* cpu, uint32_t addr, int16_t value, int* cycles)
{
    if (is_sram(addr)) ++write_sizes[1];
    original_write16(cpu, addr, value, cycles);
}

static void observe_write32(struct ARMCore* cpu, uint32_t addr, int32_t value, int* cycles)
{
    if (is_sram(addr)) ++write_sizes[2];
    original_write32(cpu, addr, value, cycles);
}

static unsigned scripted_keys(unsigned frame)
{
    switch(frame) {
    case 360: case 1000: return 0x008;  // Leave intro or open pause.
    case 450: case 470: case 1030: case 1050: case 1070: case 1090: case 1110: case 1130: case 1150: case 1170: return 0x080;
    case 520: case 600: case 1200: case 1240: return 0x001;
    default: return frame >= 820 && frame < 850 ? 0x010 : 0;
    }
}

static void discard_log(struct mLogger *logger, int category, enum mLogLevel level,
                        const char *format, va_list args)
{
    (void)logger; (void)category; (void)level; (void)format; (void)args;
}

static void snapshot(unsigned frame)
{
    char name[32];
    snprintf(name, sizeof(name), "frame-%04u.ppm", frame);
    FILE* ppm = fopen(name, "wb");
    assert(ppm);
    fprintf(ppm, "P6\n240 160\n255\n");
    for (size_t i = 0; i < sizeof(screen) / sizeof(screen[0]); ++i) {
        const uint16_t color = screen[i];
        const uint8_t pixel[] = {
            (uint8_t)((color & 31) * 255 / 31),
            (uint8_t)(((color >> 5) & 63) * 255 / 63),
            (uint8_t)(((color >> 11) & 31) * 255 / 31)
        };
        assert(fwrite(pixel, sizeof(pixel), 1, ppm) == 1);
    }
    assert(fclose(ppm) == 0);
}

static struct mCore *start_core(const char *rom, const char *save)
{
    struct VFile *file = VFileOpen(rom, O_RDONLY);
    assert(file);
    struct mCore *core = GBACoreCreate();
    assert(core && core->init(core));
    mCoreInitConfig(core, NULL);
    core->opts.skipBios = true;
    assert(core->loadROM(core, file));
    if (save) {
        struct VFile *savedata = VFileOpen(save, O_RDWR);
        assert(savedata && core->loadSave(core, savedata));
    }
    core->setVideoBuffer(core, screen, 240);
    core->reset(core);
    return core;
}

int main(int argc, char **argv)
{
    assert(argc == 2);
#ifdef HIYAKA_HOST_PAGED_SRAM
    memset(nor, 0xff, sizeof(nor));
    assert(sram_store_open(&paged, &backend, rom_crc));
#endif
    trace = fopen("ucity-sram.trace", "wb");
    assert(trace);
    struct mLogger logger = {.log=discard_log};
    mLogSetDefaultLogger(&logger);

    struct mCore *core = start_core(argv[1], NULL);
    struct GBA *gba = core->board;
    original_read = gba->cpu->memory.load8;
    original_read16 = gba->cpu->memory.load16;
    original_read32 = gba->cpu->memory.load32;
    original_write = gba->cpu->memory.store8;
    original_write16 = gba->cpu->memory.store16;
    original_write32 = gba->cpu->memory.store32;
    gba->cpu->memory.load8 = observe_read;
    gba->cpu->memory.load16 = observe_read16;
    gba->cpu->memory.load32 = observe_read32;
    gba->cpu->memory.store8 = observe_write;
    gba->cpu->memory.store16 = observe_write16;
    gba->cpu->memory.store32 = observe_write32;
    for (unsigned frame = 0; frame < 1320; ++frame) {
        event('F', frame, 0);
        core->setKeys(core, scripted_keys(frame));
        core->runFrame(core);
        if ((frame + 1) % 120 == 0) {
            printf("frames=%u sram_reads=%" PRIu64 " sram_writes=%" PRIu64 " mode=%04x\n",
                   frame + 1, reads, writes, core->busRead16(core, 0x04000000));
            reads = 0;
            writes = 0;
        }
        if (frame == 430 || frame == 555 || frame == 800 || frame == 1210 || frame == 1290)
            snapshot(frame);
    }
    assert(gba->memory.savedata.type == SAVEDATA_SRAM);
    assert(GBASavedataSize(&gba->memory.savedata) == 0x8000);
    FILE* save = fopen("ucity-final.sav", "wb");
#ifdef HIYAKA_HOST_PAGED_SRAM
    assert(save && gba->memory.savedata.data == NULL);
    assert(sram_store_commit(&paged));
    FILE *flash_dump = fopen("committed-nor.bin", "wb");
    assert(flash_dump && fwrite(nor, sizeof(nor), 1, flash_dump) == 1 && fclose(flash_dump) == 0);
    memset(&paged, 0, sizeof(paged));
    assert(sram_store_open(&paged, &backend, rom_crc));
    for (size_t i = 0; i < SRAM_BYTES; ++i) {
        assert(fputc(benchmark_paged_sram_read(i), save) != EOF);
    }
    assert(fclose(save) == 0);
#else
    assert(save && fwrite(gba->memory.savedata.data, 0x8000, 1, save) == 1 && fclose(save) == 0);
#endif
    assert(fclose(trace) == 0);
    printf("access_widths read=%u,%u,%u write=%u,%u,%u\n",
           read_sizes[0], read_sizes[1], read_sizes[2], write_sizes[0], write_sizes[1], write_sizes[2]);
    mCoreConfigDeinit(&core->config);
    core->deinit(core);

#ifdef HIYAKA_HOST_PAGED_SRAM
    core = start_core(argv[1], NULL);
#else
    core = start_core(argv[1], "ucity-final.sav");
#endif
    for (unsigned i = 0; i < 700; ++i) {
        unsigned keys = 0;
        if (i == 360) keys = 0x008;
        if (i == 440 || i == 520) keys = 0x001;
        core->setKeys(core, keys);
        core->runFrame(core);
    }
    const unsigned mode = core->busRead16(core, 0x04000000);
    assert(mode == 0x1740);
    snapshot(2000);
    printf("reload frame checkpoint mode=%04x after selecting the first save slot\n", mode);
    mCoreConfigDeinit(&core->config);
    core->deinit(core);
}
