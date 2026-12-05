#include "game_sram_device.h"

#include <inttypes.h>
#include <stdint.h>
#include <string.h>
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#ifdef MGBA_B474_SRAM_TORN_HEADER
#include "esp_system.h"
#endif
#include "sram_store.h"

static const char *const tag = "hiyaka_sram";
typedef struct {
    const char *label;
    esp_partition_subtype_t subtype;
    size_t length;
    uint32_t crc;
} SramCartridge;

static const SramCartridge ucity = {"gba_sram", 0x41, 0x200000, 0x340e5818};
static const SramCartridge cascade7 = {"gba_casram", 0x42, 0x40000, 0xc4fe9145};
static const esp_partition_t *partition;
static RTC_NOINIT_ATTR SramStore store;
static bool enabled;
static esp_err_t storage_fault;
static unsigned flash_erases;
static unsigned flash_programs;
static unsigned bus_reads;
static unsigned bus_writes;
static int64_t flash_mutation_us;

static bool check(esp_err_t result)
{
    if (result == ESP_OK) return true;
    if (storage_fault == ESP_OK) storage_fault = result;
    return false;
}

static bool read_flash(void *context, size_t offset, void *dest, size_t len)
{
    (void)context;
    uint32_t staging[128];
    uint8_t *out = dest;
    while (len) {
        const size_t bytes = len < sizeof(staging) ? len : sizeof(staging);
        if (!check(esp_partition_read(partition, offset, staging, bytes))) return false;
        memcpy(out, staging, bytes);
        out += bytes;
        offset += bytes;
        len -= bytes;
    }
    return true;
}

static bool erase_page(void *context, size_t offset)
{
    (void)context;
    const int64_t started = esp_timer_get_time();
    const esp_err_t result = esp_partition_erase_range(partition, offset, SRAM_PAGE_BYTES);
    flash_mutation_us += esp_timer_get_time() - started;
    if (!check(result)) return false;
    ++flash_erases;
    return true;
}

static bool program(void *context, size_t offset, const void *source, size_t len)
{
    (void)context;
    uint32_t staging[128];
    const uint8_t *in = source;
    while (len) {
        const size_t bytes = len < sizeof(staging) ? len : sizeof(staging);
        memcpy(staging, in, bytes);
        const int64_t started = esp_timer_get_time();
        const esp_err_t result = esp_partition_write(partition, offset, staging, bytes);
        flash_mutation_us += esp_timer_get_time() - started;
        if (!check(result)) return false;
        ++flash_programs;
        in += bytes;
        offset += bytes;
        len -= bytes;
    }
    return true;
}

static uint32_t calculate_crc(uint32_t crc, const void *data, size_t len)
{
    return esp_rom_crc32_le(crc, data, len);
}

static const SramBackend backend = {
    .read = read_flash, .erase_page = erase_page, .program = program, .crc = calculate_crc,
};

static esp_err_t open_flash_store(const SramCartridge *cartridge, bool *recovered)
{
    partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, cartridge->subtype, cartridge->label);
    if (!partition || partition->size != SRAM_STORE_BYTES) return ESP_ERR_NOT_FOUND;
    if (partition->encrypted) return ESP_ERR_NOT_SUPPORTED;
    if (!sram_store_open(&store, &backend, cartridge->crc)) {
        return storage_fault != ESP_OK ? storage_fault : ESP_ERR_INVALID_CRC;
    }
    enabled = true;
    *recovered = store.active_slot >= 0;
    ESP_LOGI(tag, "sram_open restored=%d slot=%d seq=%" PRIu32 " cache_addr=%p state_bytes=%u",
             *recovered, store.active_slot, store.sequence, (void *)&store, (unsigned)sizeof(store));
    return ESP_OK;
}

esp_err_t game_sram_open(const void *rom, size_t length, bool *recognized, bool *recovered)
{
    *recovered = false;
    const SramCartridge *cartridge = NULL;
    if (length == ucity.length) cartridge = &ucity;
    if (length == cascade7.length) cartridge = &cascade7;
    *recognized = cartridge && calculate_crc(0, rom, length) == cartridge->crc;
    return *recognized ? open_flash_store(cartridge, recovered) : ESP_OK;
}

esp_err_t game_sram_error(void)
{
    return storage_fault;
}

#ifdef MGBA_TF_ROM_SRAM_LIBRARY
bool game_sram_restored_snapshot(GameSramRestore *snapshot)
{
    if (!enabled || store.active_slot < 0 || store.modified) return false;
    *snapshot = (GameSramRestore){
        .cartridge = store.cartridge,
        .data_crc = store.committed_crc,
        .sequence = store.sequence,
        .slot = (uint32_t)store.active_slot,
    };
    return true;
}

esp_err_t game_sram_flush(const char *reason)
{
    if (storage_fault != ESP_OK) return storage_fault;
    if (!enabled || !store.modified) return ESP_OK;
    const int64_t started = esp_timer_get_time();
    if (!sram_store_commit(&store)) return storage_fault != ESP_OK ? storage_fault : ESP_ERR_INVALID_CRC;
    ESP_LOGI(tag, "sram_saved reason=%s slot=%d seq=%" PRIu32 " elapsed_us=%" PRId64,
             reason, store.active_slot, store.sequence, esp_timer_get_time() - started);
    return ESP_OK;
}

esp_err_t game_sram_autosave(int64_t now)
{
    static int64_t dirty_since;
    static int64_t last_write;
    static int64_t next_commit;
    static unsigned observed_writes;
    if (storage_fault != ESP_OK || !enabled || !store.modified) return storage_fault;
    if (dirty_since == 0) dirty_since = now;
    if (observed_writes != bus_writes) {
        observed_writes = bus_writes;
        last_write = now;
    }
    if (now < next_commit ||
        (now - last_write < 500000 && now - dirty_since < 5000000)) return ESP_OK;
    const esp_err_t saved = game_sram_flush("auto");
    if (saved == ESP_OK) {
        dirty_since = 0;
        next_commit = esp_timer_get_time() + 2000000;
    }
    return saved;
}
#endif

/* Private callbacks used by the pinned mGBA SRAM replay patch. */
bool benchmark_paged_sram_active(void)
{
    return enabled;
}

uint8_t benchmark_paged_sram_read(size_t address)
{
    uint8_t value = 0xff;
    ++bus_reads;
    if (!sram_store_read(&store, address, &value) && storage_fault == ESP_OK) storage_fault = ESP_FAIL;
    return value;
}

void benchmark_paged_sram_write(size_t address, uint8_t value)
{
    ++bus_writes;
    if (!sram_store_write(&store, address, value) && storage_fault == ESP_OK) storage_fault = ESP_FAIL;
}

static esp_err_t working_crc(uint32_t *crc)
{
    *crc = 0;
    uint8_t bytes[128];
    for (size_t pos = 0; pos < SRAM_BYTES; pos += sizeof(bytes)) {
        for (unsigned i = 0; i < sizeof(bytes); ++i) {
            if (!sram_store_read(&store, pos + i, &bytes[i])) {
                return storage_fault != ESP_OK ? storage_fault : ESP_FAIL;
            }
        }
        *crc = calculate_crc(*crc, bytes, sizeof(bytes));
    }
    return ESP_OK;
}

esp_err_t game_sram_checkpoint(bool save)
{
    static const char slot_city[] = "Rock River";
    for (unsigned i = 0; i < sizeof(slot_city) - 1; ++i) {
        uint8_t actual;
        if (!sram_store_read(&store, 18 + i, &actual)) return storage_fault != ESP_OK ? storage_fault : ESP_FAIL;
        if (actual != (uint8_t)slot_city[i]) return ESP_ERR_INVALID_RESPONSE;
    }
    const int64_t started = esp_timer_get_time();
    if (save && !sram_store_commit(&store)) return storage_fault != ESP_OK ? storage_fault : ESP_ERR_INVALID_CRC;
    uint32_t crc;
    const esp_err_t checked = working_crc(&crc);
    if (checked != ESP_OK) return checked;
    ESP_LOGI(tag, "sram_checkpoint action=%s slot=%d seq=%" PRIu32 " crc=%08" PRIx32
             " erases=%u programs=%u flash_us=%" PRId64 " elapsed_us=%" PRId64
             " bus_r=%u bus_w=%u city=%s",
             save ? "commit" : "reload", store.active_slot, store.sequence, crc,
             flash_erases, flash_programs, flash_mutation_us, esp_timer_get_time() - started,
             bus_reads, bus_writes, slot_city);
    return ESP_OK;
}

#ifdef MGBA_TF_ROM_CASCADE7_PAGED_SRAM
esp_err_t game_sram_cascade7_checkpoint(bool commit, uint32_t expected)
{
    uint32_t crc;
    const esp_err_t checked = working_crc(&crc);
    if (checked != ESP_OK) return checked;
    if (crc != expected) {
        ESP_LOGE(tag, "cascade7_sram_mismatch expected=%08" PRIx32 " actual=%08" PRIx32, expected, crc);
        return ESP_ERR_INVALID_CRC;
    }
    if (commit && !sram_store_commit(&store)) return storage_fault != ESP_OK ? storage_fault : ESP_ERR_INVALID_CRC;
    ESP_LOGI(tag, "cascade7_sram_checkpoint action=%s slot=%d seq=%" PRIu32
             " working_crc=%08" PRIx32 " bus_r=%u bus_w=%u",
             commit ? "commit" : "reload", store.active_slot, store.sequence, crc, bus_reads, bus_writes);
    return ESP_OK;
}
#endif

unsigned game_sram_keys(bool recovered, unsigned frame)
{
    if (recovered) {
        if (frame == 360) return 0x008;
        if (frame == 440 || frame == 520) return 0x001;
        return 0;
    }
    switch (frame) {
    case 360: case 1000:
        return 0x008;
    case 450: case 470: case 1030: case 1050: case 1070: case 1090:
    case 1110: case 1130: case 1150: case 1170:
        return 0x080;
    case 520: case 600: case 1200: case 1240:
        return 0x001;
    default:
        return frame >= 820 && frame < 850 ? 0x010 : 0;
    }
}

#ifdef MGBA_B474_SRAM_TORN_HEADER
enum {
    inactive_header = (SRAM_PAGES * 2 + 1) * SRAM_PAGE_BYTES,
    header_words = 5,
    written_words = 3,
};
static const uint32_t original_crc = 0x4825dbe1;
static const uint32_t replacement_crc = 0xee998c86;

static bool program_torn(void *context, size_t offset, const void *source, size_t len)
{
    if (offset != inactive_header || len != header_words * sizeof(uint32_t)) {
        return program(context, offset, source, len);
    }
    uint32_t expected[header_words];
    memcpy(expected, source, sizeof(expected));
    if (expected[0] != 0x314d5253 || expected[1] != 2 || expected[2] != ucity.crc ||
        expected[3] != replacement_crc) return false;
    if (!program(context, offset, source, written_words * sizeof(uint32_t))) return false;

    uint32_t observed[header_words];
    if (!read_flash(context, offset, observed, sizeof(observed)) ||
        memcmp(expected, observed, written_words * sizeof(uint32_t)) != 0 ||
        observed[3] != UINT32_MAX || observed[4] != UINT32_MAX) return false;
    ESP_LOGI(tag, "sram_fault_injected header_bytes=%u intended_crc=%08" PRIx32
             " observed_data_crc=%08" PRIx32 " observed_header_crc=%08" PRIx32,
             (unsigned)(written_words * sizeof(uint32_t)), expected[3], observed[3], observed[4]);
    esp_restart();
}

static bool fault_snapshot(uint32_t *digest, uint8_t *tail)
{
    uint8_t block[128];
    *digest = 0;
    for (size_t offset = 0; offset < SRAM_BYTES; offset += sizeof(block)) {
        for (size_t i = 0; i < sizeof(block); ++i)
            if (!sram_store_read(&store, offset + i, &block[i])) return false;
        *digest = calculate_crc(*digest, block, sizeof(block));
    }
    *tail = block[sizeof(block) - 1];
    return true;
}

esp_err_t game_sram_fault_probe(void)
{
    bool recovered = false;
    const esp_err_t opened = open_flash_store(&ucity, &recovered);
    if (opened != ESP_OK) return opened;
    if (!recovered) return ESP_ERR_NOT_FOUND;
    uint32_t crc;
    uint8_t tail;
    if (!fault_snapshot(&crc, &tail)) return ESP_FAIL;

    const esp_reset_reason_t reset = esp_reset_reason();
    if (store.active_slot == 1 && store.sequence == 2) {
        if (crc != replacement_crc || tail != 0x5a || reset != ESP_RST_SW) return ESP_ERR_INVALID_CRC;
        ESP_LOGI(tag, "sram_fault_done slot=1 sequence=2 crc=%08" PRIx32 " tail=%02x reset=%d",
                 crc, (unsigned)tail, reset);
        return ESP_OK;
    }
    if (store.active_slot != 0 || store.sequence != 1 || crc != original_crc || tail != 0xff) {
        return ESP_ERR_INVALID_CRC;
    }

    uint32_t words[header_words];
    if (!read_flash(NULL, inactive_header, words, sizeof(words))) return ESP_FAIL;
    bool blank = true;
    for (unsigned i = 0; i < header_words; ++i) blank &= words[i] == UINT32_MAX;
    if (!blank) {
        if (words[0] != 0x314d5253 || words[1] != 2 || words[2] != ucity.crc ||
            words[3] != UINT32_MAX || words[4] != UINT32_MAX || reset != ESP_RST_SW) {
            return ESP_ERR_INVALID_RESPONSE;
        }
        ESP_LOGI(tag, "sram_fault_recovered slot=0 sequence=1 crc=%08" PRIx32
                 " tail=%02x reset=%d", crc, (unsigned)tail, reset);
    } else {
        ESP_LOGI(tag, "sram_fault_seed slot=0 sequence=1 crc=%08" PRIx32 " tail=%02x",
                 crc, (unsigned)tail);
    }

    if (!sram_store_write(&store, SRAM_BYTES - 1, 0x5a)) return ESP_FAIL;
    if (blank) {
        SramBackend interrupted = backend;
        interrupted.program = program_torn;
        store.backend = &interrupted;
        sram_store_commit(&store);
        store.backend = &backend;
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (!sram_store_commit(&store)) return ESP_FAIL;
    ESP_LOGI(tag, "sram_fault_replacement_committed slot=%d sequence=%" PRIu32,
             store.active_slot, store.sequence);
    esp_restart();
}
#endif
