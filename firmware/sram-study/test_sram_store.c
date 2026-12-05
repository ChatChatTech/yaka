#include "sram_store.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    uint8_t bytes[SRAM_STORE_BYTES];
    unsigned erases;
    unsigned programs;
    unsigned mutations;
    unsigned power_cut_at;
    bool power_cut;
    bool fail_reads;
} Flash;

static const uint32_t cart_crc = 0x340e5818;

static uint32_t crc32(uint32_t crc, const void *data, size_t size)
{
    const uint8_t *byte = data;
    crc = ~crc;
    for (size_t index = 0; index < size; ++index) {
        crc ^= byte[index];
        for (unsigned bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320 : 0);
        }
    }
    return ~crc;
}

static size_t mutate(Flash *flash, size_t size)
{
    ++flash->mutations;
    if (flash->power_cut_at && flash->power_cut_at == flash->mutations) {
        flash->power_cut = true;
        return size / 2;
    }
    return size;
}

static bool read_flash(void *context, size_t offset, void *out, size_t length)
{
    const Flash *flash = context;
    assert(offset <= SRAM_STORE_BYTES && length <= SRAM_STORE_BYTES - offset);
    if (flash->power_cut || flash->fail_reads) return false;
    memcpy(out, flash->bytes + offset, length);
    return true;
}

static bool erase_page(void *context, size_t offset)
{
    Flash *flash = context;
    assert(offset % SRAM_PAGE_BYTES == 0 && offset <= SRAM_STORE_BYTES - SRAM_PAGE_BYTES);
    if (flash->power_cut) return false;
    ++flash->erases;
    memset(flash->bytes + offset, 0xff, mutate(flash, SRAM_PAGE_BYTES));
    return !flash->power_cut;
}

static bool program(void *context, size_t offset, const void *data, size_t length)
{
    Flash *flash = context;
    const uint8_t *in = data;
    assert(offset % 4 == 0 && length % 4 == 0);
    assert(offset <= SRAM_STORE_BYTES && length <= SRAM_STORE_BYTES - offset);
    if (flash->power_cut) return false;
    ++flash->programs;
    const size_t written = mutate(flash, length);
    for (size_t i = 0; i < written; ++i) {
        assert(!(in[i] & ~flash->bytes[offset + i]));
        flash->bytes[offset + i] &= in[i];
    }
    return !flash->power_cut;
}

static SramBackend storage(Flash *flash)
{
    return (SramBackend){
        .context = flash, .read = read_flash, .erase_page = erase_page,
        .program = program, .crc = crc32,
    };
}

static void verify_bytes(SramStore *store, const uint8_t *expected)
{
    for (unsigned i = 0; i < SRAM_BYTES; ++i) {
        uint8_t read;
        assert(sram_store_read(store, i, &read) && read == expected[i]);
    }
}

static void write_every_page(SramStore *store, const uint8_t *data)
{
    for (unsigned i = 0; i < SRAM_BYTES; ++i) {
        assert(sram_store_write(store, i, data[i]));
    }
}

static void verify_interrupted_commit(const Flash *before, unsigned steps, uint32_t cartridge,
                                      const uint8_t *next, const uint8_t *previous, uint32_t sequence)
{
    static Flash runtime;
    SramBackend backend = storage(&runtime);
    SramStore store;
    for (unsigned cut = 1; cut <= steps; ++cut) {
        runtime = *before;
        runtime.power_cut_at = runtime.mutations + cut;
        assert(sram_store_open(&store, &backend, cartridge));
        bool ok = true;
        for (unsigned i = 0; i < SRAM_BYTES && ok; ++i) {
            ok = sram_store_write(&store, i, next[i]);
        }
        if (ok) ok = sram_store_commit(&store);
        assert(!ok && runtime.power_cut);
        runtime.power_cut = false;
        runtime.power_cut_at = 0;
        assert(sram_store_open(&store, &backend, cartridge));
        assert(store.sequence == sequence);
        verify_bytes(&store, previous);
    }
}

static void test_power_cut(void)
{
    static Flash before, runtime;
    uint8_t old[SRAM_BYTES], next[SRAM_BYTES];
    for (unsigned i = 0; i < SRAM_BYTES; ++i) {
        old[i] = (i ^ (i / SRAM_PAGE_BYTES) ^ 0x43) & 0xff;
        next[i] = (i ^ (i / SRAM_PAGE_BYTES) ^ 0x79) & 0xff;
    }
    memset(before.bytes, 0xff, sizeof(before.bytes));
    const SramBackend original = storage(&before);
    SramStore store;
    assert(sram_store_open(&store, &original, cart_crc));
    write_every_page(&store, old);
    assert(sram_store_commit(&store));

    runtime = before;
    SramBackend backend = storage(&runtime);
    assert(sram_store_open(&store, &backend, cart_crc));
    const unsigned first_operation = runtime.mutations;
    write_every_page(&store, next);
    assert(sram_store_commit(&store));
    const unsigned steps = runtime.mutations - first_operation;
    assert(steps == 34);

    assert(sram_store_open(&store, &backend, cart_crc));
    verify_bytes(&store, next);
    uint8_t byte;
    assert(!sram_store_read(&store, SRAM_BYTES, &byte));
    assert(!sram_store_write(&store, SRAM_BYTES, 0x12));
    assert(sram_store_open(&store, &backend, cart_crc + 1));
    assert(sram_store_read(&store, 0, &byte) && byte == 0xff);
    runtime.fail_reads = true;
    assert(!sram_store_open(&store, &backend, cart_crc));

    verify_interrupted_commit(&before, steps, cart_crc, next, old, 1);

    runtime = before;
    assert(sram_store_open(&store, &backend, cart_crc));
    write_every_page(&store, next);
    assert(sram_store_commit(&store));
    const unsigned active = (unsigned)store.active_slot;
    const unsigned payload = (SRAM_PAGES + 1 + active * (SRAM_PAGES + 1)) * SRAM_PAGE_BYTES;
    runtime.bytes[payload + 113] ^= 1;
    assert(sram_store_open(&store, &backend, cart_crc));
    verify_bytes(&store, old);
    printf("PASS power cuts during all %u flash mutations, payload corruption recovery, mismatched ROM and read failures\n", steps);
}

static void test_rom_trace(const char *input, const char *raw_sav)
{
    static Flash flash;
    memset(flash.bytes, 0xff, sizeof(flash.bytes));
    const SramBackend backend = storage(&flash);
    SramStore store;
    assert(sram_store_open(&store, &backend, cart_crc));
    FILE *trace = fopen(input, "rb");
    assert(trace);
    unsigned reads = 0, writes = 0;
    unsigned cold_spills = 0;
    unsigned after_menu = 0;
    uint8_t expected;
    uint8_t line[4];
    while (fread(line, sizeof(line), 1, trace) == 1) {
        unsigned address = line[1] | (line[2] << 8);
        if (line[0] == 'F') {
            if (address == 120) cold_spills = flash.erases;
            if (address == 1200) after_menu = flash.erases;
            continue;
        }
        if (line[0] == 'R') {
            ++reads;
            assert(sram_store_read(&store, address, &expected) && expected == line[3]);
        } else {
            assert(line[0] == 'W');
            ++writes;
            assert(sram_store_write(&store, address, line[3]));
        }
    }
    assert(reads && writes && feof(trace) && !ferror(trace) && fclose(trace) == 0);
    const unsigned save_spills = flash.erases - after_menu;
    const unsigned before = flash.erases;
    assert(sram_store_commit(&store));
    const unsigned commit_erases = flash.erases - before;
    assert(sram_store_open(&store, &backend, cart_crc));

    FILE *ref = fopen(raw_sav, "rb");
    assert(ref);
    uint8_t expected_save[SRAM_BYTES];
    assert(fread(expected_save, sizeof(expected_save), 1, ref) == 1);
    assert(fgetc(ref) == EOF && fclose(ref) == 0);
    verify_bytes(&store, expected_save);
    printf("PASS reads=%u writes=%u cold_spills=%u between_cold_and_save=%u save_spills=%u commit_erases=%u raw_save_crc=%08x\n",
           reads, writes, cold_spills, after_menu - cold_spills, save_spills, commit_erases,
           crc32(0, expected_save, sizeof(expected_save)));
}

static void read_save(SramStore *store, uint8_t *dest)
{
    for (unsigned i = 0; i < SRAM_BYTES; ++i) assert(sram_store_read(store, i, &dest[i]));
}

static void test_cascade7_archive(const char *path)
{
    const uint32_t cascade7_crc = 0xc4fe9145u;
    static Flash before, runtime;
    static uint8_t old[SRAM_BYTES], next[SRAM_BYTES];
    FILE *archive = fopen(path, "rb");
    assert(archive && fread(before.bytes, sizeof(before.bytes), 1, archive) == 1);
    assert(fgetc(archive) == EOF && fclose(archive) == 0);

    SramBackend backend = storage(&before);
    SramStore store;
    assert(sram_store_open(&store, &backend, cascade7_crc));
    assert(store.active_slot == 0 && store.sequence == 9 && store.committed_crc == 0x71a77d3du);
    read_save(&store, next);
    assert(crc32(0, next, sizeof(next)) == 0x71a77d3du);

    // Hide the newest record in this RAM copy to reproduce the previous
    // committed state before publishing the ninth snapshot again.
    memset(before.bytes + SRAM_PAGES * SRAM_PAGE_BYTES, 0xff, SRAM_PAGE_BYTES);
    assert(sram_store_open(&store, &backend, cascade7_crc));
    assert(store.active_slot == 1 && store.sequence == 8 && store.committed_crc == 0x363bc31au);
    read_save(&store, old);
    assert(crc32(0, old, sizeof(old)) == 0x363bc31au);

    runtime = before;
    backend = storage(&runtime);
    assert(sram_store_open(&store, &backend, cascade7_crc));
    write_every_page(&store, next);
    assert(sram_store_commit(&store));
    const unsigned steps = runtime.mutations;
    assert(steps > 0);
    assert(sram_store_open(&store, &backend, cascade7_crc));
    assert(store.active_slot == 0 && store.sequence == 9 && store.committed_crc == 0x71a77d3du);
    verify_bytes(&store, next);

    verify_interrupted_commit(&before, steps, cascade7_crc, next, old, 8);
    printf("PASS on-board CASCADE7 SRAM replay: all %u interrupted flash mutations "
           "restore sequence 8 (CRC 363bc31a); the complete commit restores sequence 9 (CRC 71a77d3d)\n",
           steps);
}

int main(int argc, char **argv)
{
    assert(argc == 3);
    if (strcmp(argv[1], "--cascade7-archive") == 0) {
        test_cascade7_archive(argv[2]);
        return 0;
    }
    printf("single cached page=%d B backing store=%d B host state including page=%zu B\n",
           SRAM_PAGE_BYTES, SRAM_STORE_BYTES, sizeof(SramStore));
    test_power_cut();
    test_rom_trace(argv[1], argv[2]);
}
