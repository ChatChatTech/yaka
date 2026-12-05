#include "sram_store.h"

#include <string.h>

typedef struct {
    uint32_t magic;
    uint32_t sequence;
    uint32_t cartridge;
    uint32_t data_crc;
    uint32_t header_crc;
} SlotHeader;

_Static_assert(sizeof(SlotHeader) == 20, "SRAM header has the wrong size");

enum SlotStatus {
    SLOT_INVALID,
    SLOT_VALID,
    SLOT_IO_ERROR,
};

static const uint32_t sram_magic = 0x314d5253; /* SRM1 on little-endian hosts. */

static size_t header_offset(unsigned slot)
{
    return (SRAM_PAGES + slot * (SRAM_PAGES + 1)) * SRAM_PAGE_BYTES;
}

static size_t data_offset(unsigned slot, unsigned page)
{
    return header_offset(slot) + (1 + page) * SRAM_PAGE_BYTES;
}

static bool read_backing(const SramStore *store, size_t offset, void *out, size_t length)
{
    return store->backend->read(store->backend->context, offset, out, length);
}

static bool write_page(const SramStore *store, size_t offset)
{
    const SramBackend *backend = store->backend;
    return backend->erase_page(backend->context, offset) &&
        backend->program(backend->context, offset, store->page, SRAM_PAGE_BYTES);
}

static bool slot_crc(SramStore *store, unsigned slot, uint32_t *crc)
{
    *crc = 0;
    for (unsigned page = 0; page < SRAM_PAGES; ++page) {
        if (!read_backing(store, data_offset(slot, page), store->page, SRAM_PAGE_BYTES))
            return false;
        *crc = store->backend->crc(*crc, store->page, SRAM_PAGE_BYTES);
    }
    return true;
}

static enum SlotStatus check_slot(SramStore *store, unsigned slot, SlotHeader *header)
{
    if (!read_backing(store, header_offset(slot), header, sizeof(*header)))
        return SLOT_IO_ERROR;
    if (header->magic != sram_magic || header->cartridge != store->cartridge ||
        store->backend->crc(0, header, offsetof(SlotHeader, header_crc)) != header->header_crc)
        return SLOT_INVALID;
    uint32_t crc;
    if (!slot_crc(store, slot, &crc)) return SLOT_IO_ERROR;
    return crc == header->data_crc ? SLOT_VALID : SLOT_INVALID;
}

bool sram_store_open(SramStore *store, const SramBackend *backend, uint32_t cartridge)
{
    store->backend = backend;
    store->cartridge = cartridge;
    store->sequence = 0;
    store->committed_crc = 0;
    store->active_slot = -1;
    store->cached_page = -1;
    store->working_pages = 0;
    store->page_dirty = false;
    store->modified = false;

    SlotHeader first, second;
    const enum SlotStatus a = check_slot(store, 0, &first);
    const enum SlotStatus b = check_slot(store, 1, &second);
    if (a == SLOT_IO_ERROR || b == SLOT_IO_ERROR) return false;
    if (b == SLOT_VALID && (a != SLOT_VALID ||
        (second.sequence != first.sequence && (second.sequence - first.sequence) < 0x80000000u))) {
        store->active_slot = 1;
        store->sequence = second.sequence;
        store->committed_crc = second.data_crc;
    } else if (a == SLOT_VALID) {
        store->active_slot = 0;
        store->sequence = first.sequence;
        store->committed_crc = first.data_crc;
    }
    return true;
}

static bool spill_page(SramStore *store)
{
    if (!store->page_dirty) return true;
    if (!write_page(store, (unsigned)store->cached_page * SRAM_PAGE_BYTES)) return false;
    store->working_pages |= (uint8_t)(1u << store->cached_page);
    store->page_dirty = false;
    return true;
}

static bool load_live_page(SramStore *store, unsigned page)
{
    if (store->working_pages & (1u << page))
        return read_backing(store, page * SRAM_PAGE_BYTES, store->page, SRAM_PAGE_BYTES);
    if (store->active_slot >= 0)
        return read_backing(store, data_offset((unsigned)store->active_slot, page),
                            store->page, SRAM_PAGE_BYTES);
    memset(store->page, 0xff, SRAM_PAGE_BYTES);
    return true;
}

static bool select_page(SramStore *store, unsigned page)
{
    if (store->cached_page == (int)page) return true;
    if (!spill_page(store)) return false;
    store->cached_page = -1;
    if (!load_live_page(store, page)) return false;
    store->cached_page = (int8_t)page;
    return true;
}

bool sram_store_read(SramStore *store, size_t address, uint8_t *value)
{
    if (address >= SRAM_BYTES || !select_page(store, address / SRAM_PAGE_BYTES)) return false;
    *value = store->page[address % SRAM_PAGE_BYTES];
    return true;
}

bool sram_store_write(SramStore *store, size_t address, uint8_t value)
{
    if (address >= SRAM_BYTES || !select_page(store, address / SRAM_PAGE_BYTES)) return false;
    uint8_t *byte = &store->page[address % SRAM_PAGE_BYTES];
    if (*byte != value) {
        *byte = value;
        store->page_dirty = true;
        store->modified = true;
    }
    return true;
}

bool sram_store_commit(SramStore *store)
{
    if (!store->modified) return true;
    if (!spill_page(store)) return false;
    store->cached_page = -1;

    const unsigned slot = store->active_slot == 0 ? 1 : 0;
    const size_t header = header_offset(slot);
    const SramBackend *backend = store->backend;
    if (!backend->erase_page(backend->context, header)) return false;

    SlotHeader next = { .magic = sram_magic, .sequence = store->sequence + 1,
                       .cartridge = store->cartridge, .data_crc = 0, .header_crc = 0 };
    for (unsigned page = 0; page < SRAM_PAGES; ++page) {
        if (!load_live_page(store, page) || !write_page(store, data_offset(slot, page))) return false;
        next.data_crc = backend->crc(next.data_crc, store->page, SRAM_PAGE_BYTES);
    }
    uint32_t crc;
    if (!slot_crc(store, slot, &crc) || crc != next.data_crc) return false;
    next.header_crc = backend->crc(0, &next, offsetof(SlotHeader, header_crc));
    if (!backend->program(backend->context, header, &next, sizeof(next))) return false;
    SlotHeader confirm;
    if (!read_backing(store, header, &confirm, sizeof(confirm)) ||
        memcmp(&confirm, &next, sizeof(next)) != 0) return false;
    store->active_slot = (int8_t)slot;
    store->sequence = next.sequence;
    store->committed_crc = next.data_crc;
    store->working_pages = 0;
    store->modified = false;
    return true;
}
