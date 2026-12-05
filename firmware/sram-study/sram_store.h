#ifndef HIYAKA_SRAM_STORE_H
#define HIYAKA_SRAM_STORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    SRAM_PAGE_BYTES = 4096,
    SRAM_BYTES = 32768,
    SRAM_PAGES = SRAM_BYTES / SRAM_PAGE_BYTES,
    SRAM_STORE_BYTES = (SRAM_PAGES * 3 + 2) * SRAM_PAGE_BYTES,
};

/* The backing area belongs to one ROM. Erase addresses and mutations are
 * relative to that area. Backend failures must be returned synchronously. */
typedef struct {
    void *context;
    bool (*read)(void *context, size_t offset, void *out, size_t length);
    bool (*erase_page)(void *context, size_t offset);
    bool (*program)(void *context, size_t offset, const void *data, size_t length);
    uint32_t (*crc)(uint32_t accumulator, const void *data, size_t length);
} SramBackend;

typedef struct {
    const SramBackend *backend;
    uint32_t cartridge;
    uint32_t sequence;
    uint32_t committed_crc;
    int8_t active_slot;
    int8_t cached_page;
    uint8_t working_pages;
    bool page_dirty;
    bool modified;
    _Alignas(4) uint8_t page[SRAM_PAGE_BYTES];
} SramStore;

bool sram_store_open(SramStore *store, const SramBackend *backend, uint32_t cartridge);
bool sram_store_read(SramStore *store, size_t address, uint8_t *value);
bool sram_store_write(SramStore *store, size_t address, uint8_t value);
bool sram_store_commit(SramStore *store);

#endif
