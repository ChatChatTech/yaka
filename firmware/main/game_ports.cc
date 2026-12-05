#include "game_ports.h"

#include <array>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "config.h"
#include "driver/gpio.h"
#include "driver/sdspi_host.h"
#include "driver/spi_master.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "hi_yaka_adc.h"
#ifdef MGBA_TF_ROM_LIBRARY
#include <dirent.h>
#include <strings.h>
#include "esp_heap_caps.h"
#include "esp_partition.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "game_tf_roms.h"
#endif

namespace {
constexpr char kTag[] = "mgba_ports";
constexpr char kMount[] = "/sdcard";
constexpr char kDirectory[] = "/sdcard/MGBA";
struct ScoreRecord {
    uint32_t magic;
    uint32_t score;
    uint32_t crc;
};
constexpr uint32_t kScoreMagic = 0x32534844;

constexpr std::array<int, 6> kAdcUpperMv = {41, 133, 255, 402, 599, 1100};
// YaKa v3.0 nets $6N106-$6N111: Up, Left (after R35), Down (after R36), Right, ACT_A, ACT_B.
constexpr std::array<uint32_t, 6> kAdcKeys = {1u << 6, 1u << 5, 1u << 7, 1u << 4, 1u << 3, 1u << 2};
HiYaKaAdc adc;
esp_timer_handle_t key_timer = nullptr;
std::atomic<uint32_t> stable_key_sample{0xffff0000u};
std::atomic<int> last_adc_mv{-1};
uint32_t candidate = 0;
unsigned stable_samples = 0;

void PollKeys(void*)
{
    int millivolts = -1;
    uint32_t keys = (gpio_get_level(YAKA_KEY_A_GPIO) == 0 ? 1u : 0u)
                  | (gpio_get_level(YAKA_KEY_B_GPIO) == 0 ? 2u : 0u);
    if (adc.ReadMillivolts(YAKA_DPAD_ADC_CHANNEL, &millivolts) == ESP_OK && millivolts >= 0) {
        for (size_t i = 0; i < kAdcUpperMv.size(); ++i) {
            if (millivolts <= kAdcUpperMv[i]) {
                keys |= kAdcKeys[i];
                break;
            }
        }
    }
    last_adc_mv.store(millivolts, std::memory_order_relaxed);
    if (keys != candidate) {
        candidate = keys;
        stable_samples = 1;
    } else {
        if (stable_samples < 3) ++stable_samples;
        if (stable_samples == 3) {
            // Store the debounced keys and the voltage that produced them together.
            const uint32_t voltage = static_cast<uint16_t>(millivolts);
            stable_key_sample.store((voltage << 16) | keys, std::memory_order_relaxed);
        }
    }
}

esp_err_t SeedGame(const GameSpec& game)
{
    if (mkdir(kDirectory, 0775) != 0 && errno != EEXIST) return ESP_FAIL;
    // Only provision our own game. A temporary file prevents a partial upload
    // from taking the final pathname if the card or power is removed.
    const int fd = open(game.stage_path, O_WRONLY | O_CREAT | O_EXCL, 0666);
    if (fd < 0) return ESP_FAIL;
    const bool stored = write(fd, game.embedded, GAME_ROM_SIZE) == GAME_ROM_SIZE && fsync(fd) == 0;
    const bool closed = close(fd) == 0;
    struct stat st{};
    const bool target_absent = stat(game.rom_path, &st) != 0 && errno == ENOENT;
    if (stored && closed && target_absent && rename(game.stage_path, game.rom_path) == 0) {
        ESP_LOGI(kTag, "TF provisioned original game at %s", game.rom_path);
        return ESP_OK;
    }
    unlink(game.stage_path);
    return ESP_FAIL;
}

esp_err_t ReadGame(uint8_t* rom, const GameSpec& game)
{
    struct stat st{};
    if (stat(game.rom_path, &st) != 0) {
        if (errno != ENOENT || SeedGame(game) != ESP_OK || stat(game.rom_path, &st) != 0) return ESP_FAIL;
    }
    if (!S_ISREG(st.st_mode) || st.st_size != GAME_ROM_SIZE) return ESP_ERR_INVALID_SIZE;
    const int fd = open(game.rom_path, O_RDONLY);
    if (fd < 0) return ESP_FAIL;
    const ssize_t bytes = read(fd, rom, GAME_ROM_SIZE);
    const int closed = close(fd);
    if (bytes != GAME_ROM_SIZE || closed != 0) return ESP_FAIL;
    unsigned checksum = 0x19;
    for (size_t i = 0xA0; i <= 0xBD; ++i) checksum += rom[i];
    if (rom[0xB2] != 0x96 || (checksum & 0xff) || std::memcmp(rom, game.embedded, GAME_ROM_SIZE) != 0) return ESP_ERR_INVALID_CRC;
    ESP_LOGI(kTag, "TF game verified header bytes=%u path=%s", (unsigned)bytes, game.rom_path);
    return ESP_OK;
}
uint32_t ScoreCrc(const ScoreRecord& record)
{
    return esp_rom_crc32_le(0, reinterpret_cast<const uint8_t*>(&record), offsetof(ScoreRecord, crc));
}

struct SaveSlot {
    uint32_t score = 0;
    bool writable = false;
    bool valid = false;
};

SaveSlot ReadScore(const char* path)
{
    const int fd = open(path, O_RDONLY);
    if (fd < 0) return {0, errno == ENOENT, false};
    ScoreRecord record{};
    uint8_t extra;
    const ssize_t bytes = read(fd, &record, sizeof(record));
    const ssize_t trailing = bytes == sizeof(record) ? read(fd, &extra, 1) : -1;
    const bool closed = close(fd) == 0;
    if (!closed || bytes < static_cast<ssize_t>(sizeof(record.magic)) || record.magic != kScoreMagic)
        return {};
    const bool valid = bytes == sizeof(record) && trailing == 0 && record.crc == ScoreCrc(record);
    return {valid ? record.score : 0, true, valid};
}

template<class Operation>
esp_err_t WithCard(Operation operation)
{
    spi_bus_config_t config{};
    config.mosi_io_num = YAKA_TF_MOSI_GPIO;
    config.miso_io_num = YAKA_TF_MISO_GPIO;
    config.sclk_io_num = YAKA_TF_SCLK_GPIO;
    config.quadwp_io_num = -1;
    config.quadhd_io_num = -1;
    config.max_transfer_sz = 512;
    esp_err_t result = spi_bus_initialize(SPI2_HOST, &config, SPI_DMA_CH_AUTO);
    if (result != ESP_OK) return result;
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SPI2_HOST;
    host.max_freq_khz = 10000;
    sdspi_device_config_t slot = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot.host_id = SPI2_HOST;
    slot.gpio_cs = YAKA_TF_CS_GPIO;
    esp_vfs_fat_sdmmc_mount_config_t mount{};
    mount.max_files = 1;
    sdmmc_card_t* card = nullptr;
    result = esp_vfs_fat_sdspi_mount(kMount, &host, &slot, &mount, &card);
    if (result == ESP_OK) {
        result = operation();
        const esp_err_t unmount = esp_vfs_fat_sdcard_unmount(kMount, card);
        if (result == ESP_OK) result = unmount;
    } else {
        ESP_LOGW(kTag, "TF mount: %s", esp_err_to_name(result));
    }
    const esp_err_t bus_free = spi_bus_free(SPI2_HOST);
    return result == ESP_OK ? bus_free : result;
}

#if (defined(MGBA_DOT_HUNT_ACTION_TRACE) && !defined(MGBA_GAME_AUTOTEST)) || defined(MGBA_TF_ROM_SRAM_LIBRARY)
// The caller provides its own numbered path and skips slots already in use.
esp_err_t PublishRecord(const char* path, const char* temp, const void* header, size_t header_size,
                        const void* body = nullptr, size_t body_size = 0)
{
    struct stat info{};
    if (stat(path, &info) == 0) return ESP_ERR_INVALID_STATE;
    if (errno != ENOENT) return ESP_FAIL;
    const int fd = open(temp, O_WRONLY | O_CREAT | O_EXCL, 0666);
    if (fd < 0) return errno == EEXIST ? ESP_ERR_INVALID_STATE : ESP_FAIL;
    const bool stored = write(fd, header, header_size) == static_cast<ssize_t>(header_size) &&
        (!body_size || write(fd, body, body_size) == static_cast<ssize_t>(body_size)) &&
        fsync(fd) == 0;
    const bool closed = close(fd) == 0;
    const bool absent = stat(path, &info) != 0 && errno == ENOENT;
    if (stored && closed && absent && rename(temp, path) == 0) return ESP_OK;
    unlink(temp);
    return ESP_FAIL;
}
#endif

#if defined(MGBA_DOT_HUNT_ACTION_TRACE) && !defined(MGBA_GAME_AUTOTEST)
constexpr uint32_t kActionMagic = 0x31544341;  // ACT1, little endian.
constexpr unsigned kActionSlots = 8;
static_assert(sizeof(GameActionSample) == 12);

struct ActionHeader {
    uint32_t magic;
    uint32_t count;
    uint32_t crc;
};

uint32_t ActionCrc(const ActionHeader& header, const GameActionSample* samples)
{
    const uint32_t seed = esp_rom_crc32_le(0, reinterpret_cast<const uint8_t*>(&header),
                                          offsetof(ActionHeader, crc));
    return esp_rom_crc32_le(seed, reinterpret_cast<const uint8_t*>(samples),
                            header.count * sizeof(*samples));
}

void ActionPath(char (&path)[sizeof(kDirectory) + 14], unsigned slot, const char* extension)
{
    snprintf(path, sizeof(path), "%s/DHACT1%02u.%s", kDirectory, slot, extension);
}

unsigned ReadActionCapture(const char* path, GameActionSample* samples)
{
    const int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    ActionHeader header{};
    const bool valid_header = read(fd, &header, sizeof(header)) == sizeof(header) &&
                              header.magic == kActionMagic && header.count > 0 &&
                              header.count <= GAME_ACTION_TRACE_LIMIT;
    const size_t size = valid_header ? header.count * sizeof(*samples) : 0;
    uint8_t extra;
    const bool complete = valid_header && read(fd, samples, size) == static_cast<ssize_t>(size) &&
                          read(fd, &extra, 1) == 0;
    const bool closed = close(fd) == 0;
    return complete && closed && header.crc == ActionCrc(header, samples) ? header.count : 0;
}

void ReplayActionCaptures()
{
    for (unsigned slot = 0; slot < kActionSlots; ++slot) {
        char path[sizeof(kDirectory) + 14];
        ActionPath(path, slot, "DAT");
        GameActionSample samples[GAME_ACTION_TRACE_LIMIT];
        const unsigned count = ReadActionCapture(path, samples);
        if (count == 0) continue;
        ESP_LOGI(kTag, "action_capture_replay slot=%u samples=%u", slot, count);
        for (unsigned i = 0; i < count; ++i) game_log_action_sample(&samples[i], false);
    }
}

esp_err_t WriteActionCapture(const GameActionSample* samples, size_t count)
{
    ActionHeader header{kActionMagic, static_cast<uint32_t>(count), 0};
    header.crc = ActionCrc(header, samples);
    const size_t size = count * sizeof(*samples);

    for (unsigned slot = 0; slot < kActionSlots; ++slot) {
        char path[sizeof(kDirectory) + 14];
        char temp[sizeof(kDirectory) + 14];
        ActionPath(path, slot, "DAT");
        ActionPath(temp, slot, "TMP");
        const esp_err_t status = PublishRecord(path, temp, &header, sizeof(header), samples, size);
        if (status == ESP_ERR_INVALID_STATE) continue;
        if (status == ESP_OK) ESP_LOGI(kTag, "action_capture_written slot=%u samples=%u", slot, header.count);
        return status;
    }
    return ESP_ERR_NO_MEM;
}
#endif

#ifdef MGBA_TF_ROM_SRAM_LIBRARY
constexpr uint32_t kSramReceiptMagic = 0x31435253;  // SRC1, little endian.
constexpr unsigned kSramReceiptSlots = 8;
using SramReceipt = std::array<uint32_t, 8>;
static_assert(sizeof(SramReceipt) == 32);

uint32_t ReceiptCrc(const SramReceipt& record)
{
    return esp_rom_crc32_le(0, reinterpret_cast<const uint8_t*>(record.data()),
                            (record.size() - 1) * sizeof(record[0]));
}

void ReceiptPath(char (&path)[sizeof(kDirectory) + 14], bool test, unsigned slot, const char* ext)
{
    snprintf(path, sizeof(path), "%s/%s%02u.%s", kDirectory, test ? "SRTST" : "SRREC", slot, ext);
}

void LogReceipt(const char* event, const SramReceipt& r, unsigned index)
{
    ESP_LOGI(kTag, "sram_receipt_%s source=%s file=%02u cart=%08x data_crc=%08x slot=%u seq=%u reset=%u",
             event, r[6] ? "test" : "interactive", index, static_cast<unsigned>(r[1]),
             static_cast<unsigned>(r[2]), static_cast<unsigned>(r[4]), static_cast<unsigned>(r[3]),
             static_cast<unsigned>(r[5]));
}

void ReplaySramReceipts(bool test)
{
    for (unsigned i = 0; i < kSramReceiptSlots; ++i) {
        char path[sizeof(kDirectory) + 14];
        ReceiptPath(path, test, i, "DAT");
        const int fd = open(path, O_RDONLY);
        if (fd < 0) continue;
        SramReceipt receipt{};
        char extra;
        const bool complete = read(fd, receipt.data(), sizeof(receipt)) == sizeof(receipt) &&
                              read(fd, &extra, 1) == 0;
        const bool closed = close(fd) == 0;
        if (complete && closed && receipt[0] == kSramReceiptMagic && receipt[4] <= 1 &&
            receipt[6] == static_cast<unsigned>(test) && receipt.back() == ReceiptCrc(receipt)) {
            LogReceipt("replayed", receipt, i);
        }
    }
}

#ifdef MGBA_TF_ROM_SRAM_MENU_TEST
constexpr bool kTestReceipt = true;
#else
constexpr bool kTestReceipt = false;
#endif
#endif

}  // namespace

#ifdef MGBA_TF_ROM_SRAM_LIBRARY
extern "C" esp_err_t game_save_sram_receipt(const GameSramRestore* snapshot, uint32_t reset_reason)
{
    SramReceipt record{kSramReceiptMagic, snapshot->cartridge, snapshot->data_crc, snapshot->sequence,
                       snapshot->slot, reset_reason, static_cast<uint32_t>(kTestReceipt), 0};
    record.back() = ReceiptCrc(record);
    return WithCard([&] {
        for (unsigned i = 0; i < kSramReceiptSlots; ++i) {
            char path[sizeof(kDirectory) + 14], temp[sizeof(kDirectory) + 14];
            ReceiptPath(path, kTestReceipt, i, "DAT");
            ReceiptPath(temp, kTestReceipt, i, "TMP");
            const esp_err_t status = PublishRecord(path, temp, record.data(), sizeof(record));
            if (status == ESP_ERR_INVALID_STATE) continue;
            if (status == ESP_OK) LogReceipt("written", record, i);
            return status;
        }
        return ESP_ERR_NO_MEM;
    });
}
#endif

#ifdef MGBA_DOT_HUNT_ACTION_TRACE
extern "C" void game_log_action_sample(const GameActionSample* sample, bool autotest)
{
    ESP_LOGI(kTag, "dot_hunt_action source=%s live=0x%03x applied=0x%03x adc_mv=%d paused=%d x=%d y=%d",
             autotest ? "autotest" : "physical", static_cast<unsigned>(sample->live),
             static_cast<unsigned>(sample->applied), sample->adc_mv, sample->paused, sample->x, sample->y);
}

#ifndef MGBA_GAME_AUTOTEST
extern "C" esp_err_t game_save_action_trace(const GameActionSample* samples, size_t count)
{
    if (count == 0 || count > GAME_ACTION_TRACE_LIMIT) return ESP_ERR_INVALID_SIZE;
    return WithCard([&] { return WriteActionCapture(samples, count); });
}
#endif
#endif

extern "C" esp_err_t game_prepare_tf(uint8_t* scratch)
{
    return WithCard([&] {
        esp_err_t summary = ESP_OK;
        for (unsigned i = 0; i < GAME_COUNT; ++i) {
            const GameSpec& game = *game_catalog(i);
            const esp_err_t result = ReadGame(scratch, game);
            if (result != ESP_OK) {
                ESP_LOGW(kTag, "TF catalog entry failed title=%s: %s", game.title, esp_err_to_name(result));
                summary = result;
            }
        }
#if defined(MGBA_DOT_HUNT_ACTION_TRACE) && !defined(MGBA_GAME_AUTOTEST)
        ReplayActionCaptures();
#endif
#ifdef MGBA_TF_ROM_SRAM_LIBRARY
        ReplaySramReceipts(kTestReceipt);
#endif
        return summary;
    });
}

extern "C" esp_err_t game_load_from_tf(uint8_t* rom, const GameSpec* game, uint32_t* best)
{
    return WithCard([&] {
        const esp_err_t result = ReadGame(rom, *game);
        if (result != ESP_OK) return result;
        const SaveSlot first = ReadScore(game->save_paths[0]);
        const SaveSlot second = ReadScore(game->save_paths[1]);
        *best = first.score >= second.score ? first.score : second.score;
        ESP_LOGI(kTag, "save_loaded best=%lu valid_slots=%d", (unsigned long)*best, first.valid + second.valid);
        return ESP_OK;
    });
}

extern "C" esp_err_t game_save_to_tf(const GameSpec* game, uint32_t best)
{
    return WithCard([&] {
        const SaveSlot first = ReadScore(game->save_paths[0]);
        const SaveSlot second = ReadScore(game->save_paths[1]);
        if (best <= first.score || best <= second.score) return ESP_OK;
        // Leave the newest valid record untouched while replacing the other slot.
        const int slot = first.valid && (!second.valid || first.score >= second.score) ? 1 : 0;
        const SaveSlot target = slot == 0 ? first : second;
        if (!target.writable) return ESP_ERR_INVALID_STATE;
        const int fd = open(game->save_paths[slot], O_WRONLY | O_CREAT, 0666);
        if (fd < 0) return ESP_FAIL;
        ScoreRecord record{kScoreMagic, best, 0};
        record.crc = ScoreCrc(record);
        const bool committed = write(fd, &record, sizeof(record)) == sizeof(record) &&
                               ftruncate(fd, sizeof(record)) == 0 && fsync(fd) == 0;
        const bool closed = close(fd) == 0;
        const SaveSlot verified = ReadScore(game->save_paths[slot]);
        if (!committed || !closed || !verified.valid || verified.score != best) return ESP_FAIL;
        ESP_LOGI(kTag, "save_committed best=%lu slot=%d", (unsigned long)best, slot);
        return ESP_OK;
    });
}

extern "C" esp_err_t game_input_start(void)
{
    esp_err_t result = adc.Initialize();
    if (result != ESP_OK) return result;
    gpio_config_t config{};
    config.pin_bit_mask = (1ULL << YAKA_KEY_A_GPIO) | (1ULL << YAKA_KEY_B_GPIO);
    config.mode = GPIO_MODE_INPUT;
    config.pull_up_en = GPIO_PULLUP_ENABLE;
    result = gpio_config(&config);
    if (result != ESP_OK) return result;
    esp_timer_create_args_t timer{};
    timer.callback = PollKeys;
    timer.dispatch_method = ESP_TIMER_TASK;
    timer.name = "gba_keys";
    timer.skip_unhandled_events = true;
    result = esp_timer_create(&timer, &key_timer);
    return result == ESP_OK ? esp_timer_start_periodic(key_timer, 5000) : result;
}

extern "C" uint32_t game_input_keys(void)
{
    return stable_key_sample.load(std::memory_order_relaxed) & 0xffffu;
}

#ifdef MGBA_DOT_HUNT_ACTION_TRACE
extern "C" uint32_t game_input_keys_with_millivolts(int* millivolts)
{
    const uint32_t sample = stable_key_sample.load(std::memory_order_relaxed);
    *millivolts = static_cast<int16_t>(sample >> 16);
    return sample & 0xffffu;
}
#endif

extern "C" int game_input_millivolts(void)
{
    return last_adc_mv.load(std::memory_order_relaxed);
}

#ifdef MGBA_TF_ROM_LIBRARY
namespace {
constexpr char kRomDirectory[] = "/sdcard/MGBA/ROMS";
constexpr uint32_t kSectorSize = 4096;
constexpr unsigned kHeaderSize = 0xc0;
constexpr unsigned kUnsupportedMirrorSize = 1024 * 1024;

bool IsRomName(const char* name)
{
    const size_t length = strlen(name);
    if (length <= 4 || length >= TF_ROM_NAME_MAX || strcasecmp(name + length - 4, ".gba") != 0)
        return false;
    if (name[0] == '.') return false;
    for (size_t i = 0; i < length; ++i) {
        const unsigned char ch = name[i];
        if (ch < 0x20 || ch == '/' || ch == '\\' || ch == ':' || ch == 0x7f) return false;
    }
    return true;
}

void RomPath(char (&path)[sizeof(kRomDirectory) + TF_ROM_NAME_MAX], const char* name)
{
    snprintf(path, sizeof(path), "%s/%.*s", kRomDirectory, TF_ROM_NAME_MAX - 1, name);
}

bool IsStageable(off_t length)
{
    return length >= kSectorSize && length <= TF_ROM_BYTES_MAX &&
        length != kUnsupportedMirrorSize && (length & (length - 1)) == 0;
}

bool HasGbaHeader(const uint8_t* header)
{
    unsigned check = 0x19;
    for (unsigned i = 0xa0; i < kHeaderSize - 2; ++i) check += header[i];
    return header[0xb2] == 0x96 && (check & 0xff) == 0;
}
}  // namespace

#ifdef MGBA_TF_ROM_BOARD_PROBE
extern const uint8_t probe_payload[] asm("_binary_tf_map_probe_bin_start");
extern const uint8_t probe_payload_end[] asm("_binary_tf_map_probe_bin_end");
#endif

#ifdef TF_ROM_PROBE_NAME

extern "C" int game_prepare_tf_rom_probe(void)
{
#if defined(MGBA_TF_ROM_UCITY_PIPELINE_PROFILE) || defined(MGBA_TF_ROM_UCITY_PAGED_SRAM)
    return ESP_OK; // The ordinary loader opens the previously seeded TF file.
#else
    constexpr char target[] = "/sdcard/MGBA/ROMS/" TF_ROM_PROBE_NAME;
    constexpr char temp[] = "/sdcard/MGBA/ROMS/" TF_ROM_PROBE_NAME ".TMP";
#ifdef MGBA_TF_ROM_CASCADE7_BENCHMARK
    constexpr size_t probe_size = TF_ROM_PROBE_SIZE;
    constexpr size_t source_offset = TF_ROM_BYTES_MAX - probe_size;
    constexpr uint32_t expected_crc = TF_ROM_PROBE_CRC;
#else
    constexpr size_t probe_size = 0x200000;
#ifdef MGBA_TF_ROM_UCITY_BENCHMARK
    constexpr size_t source_offset = 6 * 1024 * 1024;
    constexpr uint32_t expected_crc = 0x340e5818;
#endif
#endif
#ifndef MGBA_TF_ROM_BOARD_PROBE
    const esp_partition_t* fixture = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "gba_stage");
    if (!fixture || fixture->size != TF_ROM_BYTES_MAX) return ESP_ERR_NOT_FOUND;
    const void* mapped = nullptr;
    esp_partition_mmap_handle_t handle;
    const esp_err_t status = esp_partition_mmap(
        fixture, source_offset, probe_size, ESP_PARTITION_MMAP_DATA, &mapped, &handle);
    if (status != ESP_OK) return status;
    const uint32_t fixture_crc = esp_rom_crc32_le(0, static_cast<const uint8_t*>(mapped), probe_size);
    esp_partition_munmap(handle);
    if (fixture_crc != expected_crc) return ESP_ERR_INVALID_CRC;
#else
    constexpr size_t far_offset = 0x180000;
    constexpr size_t payload_piece_size = 256;
    if (probe_payload_end - probe_payload != 2 * payload_piece_size) return ESP_ERR_INVALID_SIZE;
#endif
    return WithCard([&] {
        if (mkdir(kRomDirectory, 0775) != 0 && errno != EEXIST) return ESP_FAIL;
        struct stat info{};
        if (stat(target, &info) == 0)
            return S_ISREG(info.st_mode) && info.st_size == probe_size ? ESP_OK : ESP_ERR_INVALID_SIZE;
        if (errno != ENOENT) return ESP_FAIL;
        uint8_t* block = static_cast<uint8_t*>(heap_caps_malloc(kSectorSize, MALLOC_CAP_DMA));
        if (!block) return ESP_ERR_NO_MEM;
        const int file = open(temp, O_WRONLY | O_CREAT | O_EXCL, 0666);
        if (file < 0) {
            free(block);
            return ESP_FAIL;
        }
        bool stored = true;
        for (size_t offset = 0; offset < probe_size && stored; offset += kSectorSize) {
#ifndef MGBA_TF_ROM_BOARD_PROBE
            if (esp_partition_read(fixture, source_offset + offset, block, kSectorSize) != ESP_OK) {
                stored = false;
                break;
            }
#else
            memset(block, 0, kSectorSize);
            if (offset == 0) memcpy(block, probe_payload, payload_piece_size);
            if (offset == far_offset) memcpy(block, probe_payload + payload_piece_size, payload_piece_size);
#endif
            stored = write(file, block, kSectorSize) == kSectorSize;
            if ((offset & 0xffff) == 0) vTaskDelay(1);
        }
        free(block);
        const bool synced = stored && fsync(file) == 0;
        const bool closed = close(file) == 0;
        const bool target_absent = stat(target, &info) != 0 && errno == ENOENT;
        if (synced && closed && target_absent && rename(temp, target) == 0) {
            ESP_LOGI(kTag, "tf_probe_seeded name=%s bytes=%u", TF_ROM_PROBE_NAME, static_cast<unsigned>(probe_size));
            return ESP_OK;
        }
        unlink(temp);
        return ESP_FAIL;
    });
#endif
}
#endif

extern "C" int game_scan_tf_roms(TfRomLibrary* library)
{
    library->count = 0;
    return WithCard([&] {
        DIR* directory = opendir(kRomDirectory);
        if (!directory) return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
        while (const struct dirent* entry = readdir(directory)) {
            if (!IsRomName(entry->d_name)) continue;
            char path[sizeof(kRomDirectory) + TF_ROM_NAME_MAX];
            RomPath(path, entry->d_name);
            struct stat info{};
            if (stat(path, &info) != 0 || !S_ISREG(info.st_mode)) continue;
            unsigned position = library->count;
            if (position == TF_ROM_ENTRY_MAX) {
                if (strcasecmp(entry->d_name, library->name[position - 1]) >= 0) continue;
                --position;
            } else {
                ++library->count;
            }
            while (position > 0 && strcasecmp(entry->d_name, library->name[position - 1]) < 0) {
                memcpy(library->name[position], library->name[position - 1], TF_ROM_NAME_MAX);
                --position;
            }
            snprintf(library->name[position], TF_ROM_NAME_MAX, "%.*s", TF_ROM_NAME_MAX - 1, entry->d_name);
        }
        return closedir(directory) == 0 ? ESP_OK : ESP_FAIL;
    });
}

extern "C" int game_stage_tf_rom(const char* name, const void** image, size_t* length)
{
    *image = nullptr;
    *length = 0;
    if (!IsRomName(name)) return ESP_ERR_INVALID_ARG;
    const esp_partition_t* slot = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "gba_stage");
    if (!slot || slot->size != TF_ROM_BYTES_MAX) return ESP_ERR_NOT_FOUND;
    const int64_t started = esp_timer_get_time();
    size_t size = 0;
    uint32_t input_crc = 0;
    unsigned reused = 0;
    unsigned written = 0;
    const esp_err_t staged = WithCard([&] {
        char path[sizeof(kRomDirectory) + TF_ROM_NAME_MAX];
        RomPath(path, name);
        const int file = open(path, O_RDONLY);
        if (file < 0) return ESP_ERR_NOT_FOUND;
        struct stat info{};
        uint8_t header[kHeaderSize];
        esp_err_t result = ESP_OK;
        if (fstat(file, &info) != 0) {
            result = ESP_FAIL;
        } else if (!S_ISREG(info.st_mode) || !IsStageable(info.st_size)) {
            result = ESP_ERR_INVALID_SIZE;
        } else if (read(file, header, sizeof(header)) != sizeof(header) ||
                   !HasGbaHeader(header) || lseek(file, 0, SEEK_SET) != 0) {
            result = ESP_ERR_INVALID_CRC;
        }
        if (result != ESP_OK) {
            close(file);
            return result;
        }
        size = static_cast<size_t>(info.st_size);
        uint8_t* block = static_cast<uint8_t*>(heap_caps_malloc(2 * kSectorSize, MALLOC_CAP_DMA));
        if (!block) {
            close(file);
            return ESP_ERR_NO_MEM;
        }
        uint8_t* existing = block + kSectorSize;
        for (size_t offset = 0; offset < size && result == ESP_OK; offset += kSectorSize) {
            // Complete the SD transaction before changing flash cache availability.
            if (read(file, block, kSectorSize) != kSectorSize) {
                result = ESP_FAIL;
                break;
            }
            input_crc = esp_rom_crc32_le(input_crc, block, kSectorSize);
            result = esp_partition_read(slot, offset, existing, kSectorSize);
            if (result != ESP_OK) break;
            if (memcmp(existing, block, kSectorSize) == 0) {
                ++reused;
            } else {
                result = esp_partition_erase_range(slot, offset, kSectorSize);
                if (result == ESP_OK) result = esp_partition_write(slot, offset, block, kSectorSize);
                if (result == ESP_OK) ++written;
            }
            if ((offset & 0xffff) == 0) vTaskDelay(1);
        }
        free(block);
        if (close(file) != 0 && result == ESP_OK) result = ESP_FAIL;
        return result;
    });
    if (staged != ESP_OK) return staged;
    esp_partition_mmap_handle_t mapping;
    const void* mapped = nullptr;
    const esp_err_t result = esp_partition_mmap(slot, 0, size, ESP_PARTITION_MMAP_DATA, &mapped, &mapping);
    if (result != ESP_OK) return result;
    uint32_t output_crc = 0;
    for (size_t offset = 0; offset < size; offset += kSectorSize) {
        output_crc = esp_rom_crc32_le(output_crc, static_cast<const uint8_t*>(mapped) + offset, kSectorSize);
        if ((offset & 0x3ffff) == 0) vTaskDelay(1);
    }
    if (output_crc != input_crc) {
        esp_partition_munmap(mapping);
        return ESP_ERR_INVALID_CRC;
    }
    // Keep this read-only mapping for the cartridge lifetime, until restart.
    ESP_LOGI(kTag, "external_rom_loaded name=%s bytes=%u flash_crc=%08lx reused=%u written=%u elapsed_us=%lld",
             name, static_cast<unsigned>(size), static_cast<unsigned long>(output_crc),
             reused, written, static_cast<long long>(esp_timer_get_time() - started));
    *image = mapped;
    *length = size;
    return ESP_OK;
}
#endif
