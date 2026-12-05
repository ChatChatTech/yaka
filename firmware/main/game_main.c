#include <inttypes.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#ifdef MGBA_CASCADE7_CORE_PROFILE
#include "esp_cpu.h"
#endif
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mgba/core/core.h"
#include "mgba/core/log.h"
#include "mgba/gba/core.h"
#include "mgba/internal/gba/gba.h"
#include "mgba/internal/gba/renderers/video-software.h"
#include "mgba-util/vfs.h"
#include "game_menu.h"
#include "game_ports.h"
#ifdef MGBA_TF_ROM_LIBRARY
#include <stdio.h>
#include "esp_partition.h"
#include "game_tf_roms.h"
#if defined(MGBA_TF_ROM_CASCADE7_BENCHMARK) || defined(MGBA_TF_ROM_SRAM_MENU_TEST)
#include "esp_rom_crc.h"
#endif
#endif
#ifdef MGBA_GAME_AUDIO
#include "game_audio.h"
#endif
#include "lcd_probe.h"
#ifdef HI_YAKA_PAGED_SRAM
#include "game_sram_device.h"
#endif

static const char *const tag = "hiyaka_game";
static uint32_t cartridge[GAME_ROM_SIZE / sizeof(uint32_t)];
static color_t scanline[240];
static void (*draw_scanline)(struct GBAVideoRenderer *, int);
static int rows;
#ifdef MGBA_TF_ROM_LIBRARY
static bool trusted_bitmap = true;
#endif
#if defined(MGBA_DOT_HUNT_FAST_MODE3) && defined(MGBA_GAME_DIRTY_ROWS)
static void (*write_vram)(struct GBAVideoRenderer *, uint32_t);
static bool dirty_batch[160 / MGBA_LCD_BATCH_ROWS];
static bool full_redraw;
static int refresh_batch;

static void mark_vram_write(struct GBAVideoRenderer *renderer, uint32_t address)
{
    write_vram(renderer, address);
    const unsigned batch = address / (240 * sizeof(uint16_t) * MGBA_LCD_BATCH_ROWS);
    if (batch < sizeof(dirty_batch) / sizeof(dirty_batch[0])) dirty_batch[batch] = true;
}
#endif
static esp_err_t display_result;
static esp_timer_handle_t pace_timer;
static int64_t next_frame_ns;

#ifdef MGBA_CASCADE7_CORE_PROFILE
static void (*process_events)(struct ARMCore *);
static struct {
    uint64_t core;
    uint64_t events;
    uint64_t rows;
    uint64_t lcd_finish;
    uint64_t audio;
    unsigned event_calls;
} core_profile;

static void profile_events(struct ARMCore *cpu)
{
    const uint32_t start = esp_cpu_get_cycle_count();
    process_events(cpu);
    core_profile.events += esp_cpu_get_cycle_count() - start;
    ++core_profile.event_calls;
}
#endif

#ifdef MGBA_TF_ROM_UCITY_PIPELINE_PROFILE
enum PipelineStage {
    PIPELINE_FULL,
    PIPELINE_RENDER_ONLY,
    PIPELINE_HEADLESS,
    PIPELINE_HEADLESS_SHORT_YIELD,
    PIPELINE_FULL_SHORT_YIELD,
#ifdef HI_YAKA_LCD_DEFER_STREAM_DMA
    PIPELINE_FULL_DEFERRED_DMA,
#endif
};
static enum PipelineStage pipeline_stage;
static int64_t raster_us;
static int64_t lcd_rows_us;
static int64_t lcd_finish_us;
static int64_t pace_timer_wait_us;
static int64_t pace_tick_wait_us;
static unsigned pace_overdue_frames;

static bool pipeline_uses_lcd(void)
{
    return pipeline_stage == PIPELINE_FULL || pipeline_stage >= PIPELINE_FULL_SHORT_YIELD;
}

static void set_pipeline_stage(struct GBA *gba, unsigned frames)
{
    switch (frames) {
    case 241:
        pipeline_stage = PIPELINE_RENDER_ONLY;
        break;
    case 481:
        pipeline_stage = PIPELINE_HEADLESS;
        gba->video.frameskipCounter = INT_MAX;
        break;
    case 721:
        pipeline_stage = PIPELINE_HEADLESS_SHORT_YIELD;
        break;
    case 961:
        pipeline_stage = PIPELINE_FULL_SHORT_YIELD;
        gba->video.frameskipCounter = 0;
        break;
#ifdef HI_YAKA_LCD_DEFER_STREAM_DMA
    case 1201:
        pipeline_stage = PIPELINE_FULL_DEFERRED_DMA;
        lcd_probe_set_deferred_dma();
        break;
#endif
    default:
        return;
    }
    ESP_LOGI(tag, "pipeline_stage=%u frame=%u", (unsigned)pipeline_stage, frames);
}
#endif

static void frame_wakeup(void *task)
{
    xTaskNotifyGive((TaskHandle_t)task);
}

static void pace_frame(void)
{
    const int64_t frame_ns = INT64_C(16742706);
    const int64_t now_ns = esp_timer_get_time() * 1000;
    next_frame_ns += frame_ns;
    if (now_ns - next_frame_ns > frame_ns) next_frame_ns = now_ns;
    const int64_t delay = (next_frame_ns - now_ns) / 1000;
#ifdef MGBA_TF_ROM_UCITY_PIPELINE_PROFILE
    if (delay <= 0) ++pace_overdue_frames;
    const int64_t wait_start = esp_timer_get_time();
    const int64_t timer_delay = delay <= 0 && pipeline_stage >= PIPELINE_HEADLESS_SHORT_YIELD ? 100 : delay;
#elif defined(MGBA_TF_ROM_UCITY_PAGED_SRAM)
    const int64_t timer_delay = delay <= 0 ? 100 : delay;
#else
    const int64_t timer_delay = delay;
#endif
    if (timer_delay >= 100 && esp_timer_start_once(pace_timer, timer_delay) == ESP_OK) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
#ifdef MGBA_TF_ROM_UCITY_PIPELINE_PROFILE
        pace_timer_wait_us += esp_timer_get_time() - wait_start;
#endif
    } else if (delay <= 0) {
        vTaskDelay(1);
#ifdef MGBA_TF_ROM_UCITY_PIPELINE_PROFILE
        pace_tick_wait_us += esp_timer_get_time() - wait_start;
#endif
    }
}

static void game_core_log(struct mLogger *logger, int category, enum mLogLevel level,
                          const char *format, va_list args)
{
    (void)logger;
    if (level <= mLOG_WARN) {
        const esp_log_level_t severity = level == mLOG_WARN ? ESP_LOG_WARN : ESP_LOG_ERROR;
        const char *name = mLogCategoryName(category);
        esp_log_writev(severity, name ? name : tag, format, args);
    }
}
static struct mLogger core_logger = {.log = game_core_log};

static void render_row(struct GBAVideoRenderer *renderer, int y)
{
#ifdef MGBA_TF_ROM_UCITY_PIPELINE_PROFILE
    if (!trusted_bitmap) {
        const int64_t start = esp_timer_get_time();
        draw_scanline(renderer, y);
        const int64_t raster_done = esp_timer_get_time();
        raster_us += raster_done - start;
        if (display_result == ESP_OK && rows == y) {
            if (pipeline_uses_lcd()) {
                display_result = lcd_probe_write_delta_row(y, scanline);
                lcd_rows_us += esp_timer_get_time() - raster_done;
            }
            if (display_result == ESP_OK) ++rows;
        }
        return;
    }
#endif
#ifdef MGBA_DOT_HUNT_FAST_MODE3
    const struct GBAVideoSoftwareRenderer *software = (const struct GBAVideoSoftwareRenderer *)renderer;
    if (software->dispcnt == 0x0403
#ifdef MGBA_TF_ROM_LIBRARY
        && trusted_bitmap
#endif
    ) {
#ifdef MGBA_GAME_DIRTY_ROWS
        const unsigned batch = y / MGBA_LCD_BATCH_ROWS;
        if (!full_redraw && refresh_batch != (int)batch && !dirty_batch[batch]) {
            if (display_result == ESP_OK && rows == y) {
                display_result = lcd_probe_skip_delta_row(y);
                if (display_result == ESP_OK) ++rows;
            }
            return;
        }
        if (y % MGBA_LCD_BATCH_ROWS == MGBA_LCD_BATCH_ROWS - 1) dirty_batch[batch] = false;
#endif
        // The byte-verified bundled ROM uses untransformed Mode 3 with only BG2.
        const uint16_t *source = renderer->vram + y * 240;
        for (int x = 0; x < 240; ++x) scanline[x] = mColorFrom555(source[x] & 0x7fff);
    } else {
        draw_scanline(renderer, y);
    }
#else
    draw_scanline(renderer, y);
#endif
    if (display_result == ESP_OK && rows == y) {
#ifdef MGBA_GAME_DIRTY_ROWS
        display_result = lcd_probe_write_delta_row(y, scanline);
#else
        display_result = lcd_probe_write_row(y, scanline);
#endif
        if (display_result == ESP_OK) ++rows;
    }
}

#ifdef MGBA_CASCADE7_CORE_PROFILE
static void profile_render_row(struct GBAVideoRenderer *renderer, int row)
{
    const uint32_t start = esp_cpu_get_cycle_count();
    render_row(renderer, row);
    core_profile.rows += esp_cpu_get_cycle_count() - start;
}
#endif

#ifdef MGBA_DOT_HUNT_ACTION_TRACE
static void trace_dot_hunt_controls(const struct GBA *gba, uint32_t live, uint32_t applied, int adc_mv)
{
    static uint32_t previous_applied = UINT32_MAX;
    static bool previous_paused;
    static bool was_displaced;
    const bool paused = ((uint32_t)gba->cpu->gprs[8] & (1u << 30)) != 0;
    const int32_t x = gba->cpu->gprs[4];
    const int32_t y = gba->cpu->gprs[5];
    const bool displaced = x != 32 || y != 72;
    if (applied != previous_applied || paused != previous_paused || (was_displaced && !displaced)) {
        const GameActionSample sample = {
            .live = live, .applied = applied, .adc_mv = adc_mv,
            .x = x, .y = y, .paused = paused,
        };
#ifdef MGBA_GAME_AUTOTEST
        game_log_action_sample(&sample, true);
#else
        static GameActionSample samples[GAME_ACTION_TRACE_LIMIT];
        static size_t count;
        static bool saw_pause;
        static bool saw_resume;
        game_log_action_sample(&sample, false);
        if (count == GAME_ACTION_TRACE_LIMIT) {
            memmove(samples, samples + 1, sizeof(samples) - sizeof(samples[0]));
            --count;
        }
        samples[count++] = sample;
        if (live == 0x008 && sample.adc_mv >= 403 && sample.adc_mv <= 599 && paused != previous_paused) {
            if (paused) saw_pause = true;
            if (!paused && saw_pause) saw_resume = true;
        }
        if (saw_resume && live == 0x004 && sample.adc_mv >= 600 && sample.adc_mv <= 1100 &&
            !paused && !displaced) {
            const esp_err_t status = game_save_action_trace(samples, count);
            ESP_LOGI(tag, "action_capture status=%s samples=%zu", esp_err_to_name(status), count);
            saw_pause = false;
            saw_resume = false;
        }
#endif
    }
    previous_applied = applied;
    previous_paused = paused;
    was_displaced = displaced;
}
#endif

static void allocation_failed(size_t bytes, uint32_t caps, const char *method)
{
    esp_rom_printf("game allocation failed: size=%u caps=0x%x method=%s\n",
                   (unsigned)bytes, (unsigned)caps, method);
}

static void log_heap(const char *stage)
{
    const uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    ESP_LOGI(tag, "%s heap=%zu largest=%zu dma=%zu", stage, heap_caps_get_free_size(caps),
             heap_caps_get_largest_free_block(caps), heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
}

#ifdef MGBA_TF_ROM_SRAM_LIBRARY
static void report_sram_error(const char *operation, esp_err_t status)
{
    ESP_LOGE(tag, "sram_error operation=%s result=%s", operation, esp_err_to_name(status));
    if (game_show_tf_error(scanline, "SRAM STORAGE ERROR") != ESP_OK) return;
    while (game_input_keys() != 0) vTaskDelay(1);
    while (!(game_input_keys() & 1u)) vTaskDelay(1);
    esp_restart();
}
#endif

#if defined(MGBA_TF_ROM_CASCADE7_BENCHMARK) || defined(MGBA_TF_ROM_SRAM_MENU_TEST)
static uint32_t cascade7_replay_keys(unsigned frame)
{
    switch (frame) {
    case 150: case 240: case 438: case 560: return 0x001;
    case 418: case 540: return 0x010;
    default: return 0;
    }
}
#endif

void app_main(void)
{
#ifdef MGBA_B474_SRAM_TORN_HEADER
    const esp_err_t fault_probe = game_sram_fault_probe();
    if (fault_probe != ESP_OK) ESP_LOGE(tag, "sram_fault_probe_failed=%s", esp_err_to_name(fault_probe));
    return;
#endif
    if (gpio_set_level(GPIO_NUM_23, 0) != ESP_OK ||
        gpio_set_direction(GPIO_NUM_23, GPIO_MODE_OUTPUT) != ESP_OK) return;
    ESP_ERROR_CHECK(heap_caps_register_failed_alloc_callback(allocation_failed));
    log_heap("before_tf");
    const esp_err_t library = game_prepare_tf((uint8_t *)cartridge);
    ESP_LOGI(tag, "tf_library=%s", esp_err_to_name(library));
#ifdef TF_ROM_PROBE_NAME
    const esp_err_t probe = game_prepare_tf_rom_probe();
    ESP_LOGI(tag, "tf_probe_prepare=%s", esp_err_to_name(probe));
    if (probe != ESP_OK) return;
#endif
    log_heap("after_tf_catalog");
    const esp_err_t display = lcd_probe_init();
    ESP_LOGI(tag, "display=%s", esp_err_to_name(display));
    if (display != ESP_OK) return;
    const esp_err_t input = game_input_start();
    ESP_LOGI(tag, "input=%s", esp_err_to_name(input));
    if (input != ESP_OK) return;
#ifdef MGBA_TF_ROM_LIBRARY
    TfRomLibrary* external = NULL;
    if (esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "gba_stage")) {
        external = calloc(1, sizeof(*external));
        if (external) game_scan_tf_roms(external);
    }
#ifdef TF_ROM_PROBE_NAME
    int choice = -1;
    for (unsigned i = 0; external && i < external->count; ++i) {
        if (strcmp(external->name[i], TF_ROM_PROBE_NAME) == 0) {
            choice = GAME_COUNT + i;
            ESP_LOGI(tag, "tf_probe_cataloged total=%u index=%u name=%s", external->count, i, external->name[i]);
            break;
        }
    }
#else
    const int choice = game_menu_select(scanline, library == ESP_OK, external);
#endif
    if (choice < 0) {
        free(external);
        return;
    }
    const bool imported = choice >= GAME_COUNT;
    char imported_name[TF_ROM_NAME_MAX] = "";
    if (imported) snprintf(imported_name, sizeof(imported_name), "%s", external->name[choice - GAME_COUNT]);
    free(external);
    GameSpec imported_game = {.title = imported_name, .display_frameskip = 2};
    const GameSpec *game = imported ? &imported_game : game_catalog(choice);
    trusted_bitmap = !imported;
#else
    const int choice = game_menu_select(scanline, library == ESP_OK);
    if (choice < 0) return;
    const GameSpec *game = game_catalog(choice);
    const bool imported = false;
#endif
    uint32_t saved_best = 0;
    size_t rom_length = GAME_ROM_SIZE;
    const void* rom = cartridge;
    esp_err_t tf = ESP_OK;
#ifdef MGBA_TF_ROM_LIBRARY
    if (imported) {
        const esp_err_t status = game_stage_tf_rom(imported_name, &rom, &rom_length);
        if (status != ESP_OK) {
            ESP_LOGW(tag, "external_rom_rejected title=%s why=%s", imported_name, esp_err_to_name(status));
            game_show_tf_error(scanline, status == ESP_ERR_INVALID_SIZE ? "ROM SIZE NOT SUPPORTED" :
                            status == ESP_ERR_INVALID_CRC ? "ROM VALIDATION FAILED" : "ROM LOAD FAILED");
            while (!(game_input_keys() & 1)) vTaskDelay(1);
            esp_restart();
        }
    } else
#endif
    {
        tf = game_load_from_tf((uint8_t *)cartridge, game, &saved_best);
        if (tf != ESP_OK) rom = game->embedded;
    }
#ifdef HI_YAKA_PAGED_SRAM
    bool sram_recognized = false;
    bool recovered = false;
    if (imported) {
        esp_err_t storage = game_sram_open(rom, rom_length, &sram_recognized, &recovered);
#ifndef MGBA_TF_ROM_SRAM_LIBRARY
        if (storage == ESP_OK && !sram_recognized) storage = ESP_ERR_INVALID_CRC;
#endif
        if (storage != ESP_OK) {
#ifdef MGBA_TF_ROM_SRAM_LIBRARY
            report_sram_error("open", storage);
#else
            ESP_LOGE(tag, "sram_open_error=%s", esp_err_to_name(storage));
#endif
            return;
        }
#ifdef MGBA_TF_ROM_SRAM_LIBRARY
        GameSramRestore snapshot;
        if (recovered && game_sram_restored_snapshot(&snapshot)) {
            const esp_err_t receipt = game_save_sram_receipt(&snapshot, esp_reset_reason());
            if (receipt != ESP_OK) ESP_LOGW(tag, "sram_receipt_error=%s", esp_err_to_name(receipt));
        }
#endif
#if defined(HI_YAKA_LCD_DEFER_STREAM_DMA) && (defined(MGBA_TF_ROM_UCITY_PAGED_SRAM) || defined(MGBA_TF_ROM_SRAM_LIBRARY))
        lcd_probe_set_deferred_dma();
#endif
    }
#endif
#ifdef MGBA_TF_ROM_CASCADE7_BENCHMARK
    if (!imported || rom_length != TF_ROM_PROBE_SIZE ||
        esp_rom_crc32_le(0, rom, rom_length) != TF_ROM_PROBE_CRC) {
        ESP_LOGE(tag, "cascade7_fixture_identity_failed");
        return;
    }
    lcd_probe_set_deferred_dma();
#endif
    mLogSetDefaultLogger(&core_logger);
    ESP_LOGI(tag, "title=%s rom_source=%s tf_status=%s", game->title,
             imported ? "flash_cache" : tf == ESP_OK ? "tf" : "embedded", esp_err_to_name(tf));
    log_heap("after_tf");
    log_heap("before_core");

    struct mCore *core = GBACoreCreate();
    if (!core || !core->init(core)) {
        ESP_LOGE(tag, "core initialization failed");
        return;
    }
    struct GBA *gba = core->board;
    log_heap("after_core");
    if (!gba->memory.wram || !gba->video.vram) {
        ESP_LOGE(tag, "core RAM incomplete wram=%p vram=%p", gba->memory.wram, gba->video.vram);
        return;
    }
    mCoreInitConfig(core, NULL);
    core->opts.skipBios = true;
    struct VFile *file = VFileFromConstMemory(rom, rom_length);
    if (!file || !core->loadROM(core, file)) {
        ESP_LOGE(tag, "game ROM load failed");
        return;
    }
#ifdef MGBA_TF_ROM_LIBRARY
    if (imported) {
        // Cartridge GPIO must stay detached from the mapped read-only ROM.
        gba->memory.hw.gpioBase = NULL;
#if defined(MGBA_TF_ROM_SRAM_LIBRARY)
        GBASavedataForceType(&gba->memory.savedata, sram_recognized ? SAVEDATA_SRAM : SAVEDATA_FORCE_NONE);
        ESP_LOGI(tag, "tf_sram title=%s supported=%d restored=%d", game->title, sram_recognized, recovered);
#elif defined(MGBA_TF_ROM_CASCADE7_PAGED_SRAM)
        GBASavedataForceType(&gba->memory.savedata, SAVEDATA_SRAM);
#elif !defined(HI_YAKA_PAGED_SRAM)
        GBASavedataForceType(&gba->memory.savedata, SAVEDATA_FORCE_NONE);
#endif
        mCoreConfigSetDefaultIntValue(&core->config, "hiyaka.noCartOverrides", 1);
    }
#endif
    core->setVideoBuffer(core, scanline, 0);
    core->reset(core);
    // The skipped BIOS starts inside a frame. Begin LCD output at the next frame boundary.
    core->runFrame(core);
    log_heap("after_rom_reset");
#ifdef MGBA_TF_ROM_BOARD_PROBE
    const uint32_t signature = core->busRead32(core, 0x02000000);
    const uint16_t pixel = core->busRead16(core, 0x06000000);
    ESP_LOGI(tag, "tf_probe_execution signature=%08" PRIx32 " pixel=%04x", signature, (unsigned)pixel);
    if (signature != 0x324d4150 || pixel != 0x001f) return;
#endif
#ifdef MGBA_GAME_AUDIO
    bool audio_started = false;
#endif
    struct GBAVideoRenderer *renderer = gba->video.renderer;
    draw_scanline = renderer->drawScanline;
#ifdef MGBA_CASCADE7_CORE_PROFILE
    renderer->drawScanline = profile_render_row;
    process_events = gba->cpu->irqh.processEvents;
    gba->cpu->irqh.processEvents = profile_events;
#ifdef MGBA_CASCADE7_CORE_O3
    ESP_LOGI(tag, "cascade7_core_profile optimization=O3");
#else
    ESP_LOGI(tag, "cascade7_core_profile optimization=O2");
#endif
#else
    renderer->drawScanline = render_row;
#endif
#if defined(MGBA_DOT_HUNT_FAST_MODE3) && defined(MGBA_GAME_DIRTY_ROWS)
    write_vram = renderer->writeVRAM;
    renderer->writeVRAM = mark_vram_write;
#endif
#ifdef MGBA_GAME_DIRTY_ROWS
    // Reserve enough CPU for audio when the Lane Dash hazard moves every frame.
    gba->video.frameskip = game->display_frameskip;
    unsigned total_shown = 0;
#else
    gba->video.frameskip = 1;
#endif
    uint32_t previous_keys = UINT32_MAX;
    unsigned shown = 0;
    unsigned sent_rows = 0;
    int64_t active_us = 0;
    int64_t slowest_us = 0;
    int64_t next_save = 0;
    uint32_t pending_best = saved_best;
    int64_t score_changed = 0;
    int64_t exit_held_since = 0;
    const esp_timer_create_args_t timer = {
        .callback = frame_wakeup,
        .arg = xTaskGetCurrentTaskHandle(),
        .name = "gba_pace",
    };
    ESP_ERROR_CHECK(esp_timer_create(&timer, &pace_timer));
#ifdef MGBA_GAME_AUTOTEST
#ifdef MGBA_GAME_AUDIO
    const bool replay = true;
#else
    const bool replay = saved_best == 0;
#endif
    unsigned playback_frames = 0;
    ESP_LOGI(tag, "autotest_replay=%d", replay);
#endif
#ifdef MGBA_TF_ROM_UCITY_BENCHMARK
#ifdef MGBA_TF_ROM_UCITY_PAGED_SRAM
    unsigned benchmark_frame = 1;
#else
    unsigned benchmark_frame = 0;
#endif
#endif
#ifdef MGBA_TF_ROM_CASCADE7_BENCHMARK
    unsigned cascade_frame = 0; // Frame zero has already run before the renderer was attached.
#endif
#ifdef MGBA_TF_ROM_SRAM_MENU_TEST
    unsigned sram_menu_frame = 0;
    if (!sram_recognized || strcmp(game->title, "CASCADE7.GBA") != 0) return;
#endif
    unsigned frames = 0;
    int64_t start = esp_timer_get_time();
    next_frame_ns = start * 1000;
    for (;;) {
        const int64_t frame_start = esp_timer_get_time();
#ifdef MGBA_DOT_HUNT_ACTION_TRACE
        int key_adc_mv;
        const uint32_t keys = game_input_keys_with_millivolts(&key_adc_mv);
#else
        const uint32_t keys = game_input_keys();
#endif
#ifdef MGBA_GAME_AUTOTEST
        uint32_t emulated_keys = keys;
        if (replay && choice == 0) {
            if (playback_frames >= 30 && playback_frames < 65) emulated_keys = 0x011;
            if (playback_frames >= 72 && playback_frames < 75) emulated_keys = 0x041;
            if (playback_frames >= 75 && playback_frames < 110) emulated_keys = 0x011;
        }
        if (replay && choice == 2) {
            if (playback_frames == 20) emulated_keys = 0x040;
            if (playback_frames == 35) emulated_keys = 0x010;
        }
        if (playback_frames == 170) emulated_keys = 0x008;
        if (playback_frames == 185) emulated_keys = 0x008;
        if (playback_frames == 250) emulated_keys = 0x004;
        core->setKeys(core, emulated_keys);
        ++playback_frames;
#else
#ifdef MGBA_TF_ROM_UCITY_BENCHMARK
        // Inject one press at a time after the initial title-screen sample.
#if defined(MGBA_TF_ROM_UCITY_PIPELINE_PROFILE)
        set_pipeline_stage(gba, ++benchmark_frame);
        core->setKeys(core, keys);
#elif defined(MGBA_TF_ROM_UCITY_PAGED_SRAM)
#ifdef MGBA_TF_ROM_UCITY_CITY_HEADLESS
        if (recovered && benchmark_frame == 961) {
            gba->video.frameskipCounter = INT_MAX;
            ESP_LOGI(tag, "city_video_off frame=%u", benchmark_frame);
        }
#endif
        core->setKeys(core, keys | game_sram_keys(recovered, benchmark_frame++));
#elif defined(MGBA_TF_ROM_UCITY_NO_VIDEO)
        if (benchmark_frame++ == 360) {
            gba->video.frameskip = INT_MAX;
            gba->video.frameskipCounter = INT_MAX;
            ESP_LOGI(tag, "game_bench_video_off frame=%u", benchmark_frame);
        }
        core->setKeys(core, keys);
#else
        uint32_t scripted = 0;
        switch (benchmark_frame++) {
        case 360: scripted = 0x008; break;
        case 440: case 520: case 600: case 680: scripted = 0x001; break;
        case 760: scripted = 0x010; break;
        default: break;
        }
        if (scripted) ESP_LOGI(tag, "game_bench_input frame=%u keys=0x%03" PRIx32,
                               benchmark_frame, scripted);
        core->setKeys(core, keys | scripted);
#endif
#elif defined(MGBA_TF_ROM_CASCADE7_BENCHMARK)
        uint32_t scripted = cascade7_replay_keys(++cascade_frame);
        if (cascade_frame == 841) {
            gba->video.frameskip = INT_MAX;
            gba->video.frameskipCounter = INT_MAX;
            ESP_LOGI(tag, "cascade7_video_off frame=%u", cascade_frame);
        }
#ifdef MGBA_TF_ROM_CASCADE7_PAGED_SRAM
        if (recovered) scripted = 0;
#endif
        if (scripted) ESP_LOGI(tag, "cascade7_input frame=%u keys=0x%03" PRIx32, cascade_frame, scripted);
        core->setKeys(core, keys | scripted);
#elif defined(MGBA_TF_ROM_SRAM_MENU_TEST)
        ++sram_menu_frame;
        core->setKeys(core, keys | (recovered ? 0 : cascade7_replay_keys(sram_menu_frame)));
#else
        core->setKeys(core, keys);
#endif
#endif
        bool exit_pressed = (keys & 3u) == 3u;
#ifdef MGBA_TF_ROM_SRAM_MENU_TEST
        exit_pressed |= !recovered && sram_menu_frame >= 600;
#endif
        if (exit_pressed) {
            if (exit_held_since == 0) exit_held_since = frame_start;
            if (frame_start - exit_held_since >= 1000000) {
#ifdef MGBA_TF_ROM_SRAM_LIBRARY
                if (sram_recognized) {
                    const esp_err_t flushed = game_sram_flush("exit");
                    if (flushed != ESP_OK) {
                        report_sram_error("exit", flushed);
                        return;
                    }
                }
#endif
                if (!imported && tf == ESP_OK && pending_best > saved_best) {
                    const esp_err_t result = game_save_to_tf(game, pending_best);
                    ESP_LOGI(tag, "exit_save=%s", esp_err_to_name(result));
                    if (result != ESP_OK) ESP_LOGW(tag, "Latest score could not be saved before returning");
                }
                ESP_LOGI(tag, "exit_to_catalog title=%s", game->title);
                esp_restart();
            }
        } else {
            exit_held_since = 0;
        }
        if (keys != previous_keys) {
            ESP_LOGI(tag, "keys=0x%03" PRIx32 " adc_mv=%d", keys, game_input_millivolts());
            previous_keys = keys;
        }
        const bool should_draw = gba->video.frameskipCounter <= 0;
        rows = 0;
        display_result = ESP_OK;
#ifdef MGBA_GAME_DIRTY_ROWS
        if (should_draw) {
            const bool force = total_shown == 0;
            // Scrub one band at a time, avoiding periodic full-screen deadline misses.
            const int repair = total_shown >= 30 && total_shown % 30 == 0 ?
                (int)((total_shown / 30 - 1) % (160 / MGBA_LCD_BATCH_ROWS)) : -1;
#ifdef MGBA_DOT_HUNT_FAST_MODE3
            full_redraw = force;
            refresh_batch = repair;
#endif
#ifdef MGBA_TF_ROM_UCITY_PIPELINE_PROFILE
            if (pipeline_uses_lcd())
#endif
                lcd_probe_begin_delta_frame(force, repair);
        }
#endif
#ifdef MGBA_CASCADE7_CORE_PROFILE
        const uint32_t core_started = esp_cpu_get_cycle_count();
#endif
        core->runFrame(core);
#ifdef MGBA_CASCADE7_CORE_PROFILE
        core_profile.core += esp_cpu_get_cycle_count() - core_started;
#endif
        ++frames;
        if (should_draw) {
            const bool ok = display_result == ESP_OK && rows == 160;
#ifdef MGBA_TF_ROM_UCITY_PIPELINE_PROFILE
            if (pipeline_uses_lcd()) {
                const int64_t finish_started = esp_timer_get_time();
                lcd_probe_finish(!ok);
                lcd_finish_us += esp_timer_get_time() - finish_started;
            }
#else
#ifdef MGBA_CASCADE7_CORE_PROFILE
            const uint32_t finish_started = esp_cpu_get_cycle_count();
#endif
            lcd_probe_finish(!ok);
#ifdef MGBA_CASCADE7_CORE_PROFILE
            core_profile.lcd_finish += esp_cpu_get_cycle_count() - finish_started;
#endif
#endif
            if (!ok) {
                ESP_LOGE(tag, "display failure rows=%d result=%s", rows, esp_err_to_name(display_result));
                return;
            }
#ifdef MGBA_GAME_DIRTY_ROWS
#ifdef TF_ROM_PROBE_NAME
            if (total_shown == 0) {
                ESP_LOGI(tag, "tf_probe_lcd rows=%d sent=%u first_batch=ok", rows, lcd_probe_delta_rows_sent());
            }
#endif
            ++total_shown;
#ifdef MGBA_TF_ROM_UCITY_PIPELINE_PROFILE
            const unsigned transmitted = pipeline_uses_lcd() ? lcd_probe_delta_rows_sent() : 0;
#else
            const unsigned transmitted = lcd_probe_delta_rows_sent();
#endif
            sent_rows += transmitted;
            shown += transmitted != 0;
#else
            ++shown;
            sent_rows += 160;
#endif
        }
#ifdef MGBA_GAME_AUDIO
        if (!audio_started) {
            audio_started = true;
            const esp_err_t audio = game_audio_start(lcd_probe_i2c_bus(), core);
            ESP_LOGI(tag, "audio=%s", esp_err_to_name(audio));
            log_heap("after_audio");
            next_frame_ns = esp_timer_get_time() * 1000;
        }
#ifdef MGBA_CASCADE7_CORE_PROFILE
        const uint32_t audio_started_cycles = esp_cpu_get_cycle_count();
#endif
        game_audio_submit();
#ifdef MGBA_CASCADE7_CORE_PROFILE
        core_profile.audio += esp_cpu_get_cycle_count() - audio_started_cycles;
#endif
#endif
#ifdef MGBA_DOT_HUNT_ACTION_TRACE
        if (!imported && choice == 0) {
#ifdef MGBA_GAME_AUTOTEST
            trace_dot_hunt_controls(gba, keys, emulated_keys, key_adc_mv);
#else
            trace_dot_hunt_controls(gba, keys, keys, key_adc_mv);
#endif
        }
#endif
        const uint32_t score = imported ? 0 : core->busRead32(core, 0x02000004);
        const int64_t now_frame = esp_timer_get_time();
        const int64_t elapsed = now_frame - frame_start;
        active_us += elapsed;
        if (elapsed > slowest_us) slowest_us = elapsed;
        if (score > pending_best) {
            pending_best = score;
            score_changed = now_frame;
        }
        if (!imported && tf == ESP_OK && pending_best > saved_best && now_frame >= next_save &&
            now_frame - score_changed >= 500000) {
            // Keep synchronous TF setup out of the score sound's playback interval.
            const esp_err_t save = game_save_to_tf(game, pending_best);
            ESP_LOGI(tag, "save=%s score=%" PRIu32 " elapsed_us=%" PRId64,
                     esp_err_to_name(save), pending_best, esp_timer_get_time() - now_frame);
            if (save == ESP_OK) saved_best = pending_best;
            next_save = esp_timer_get_time() + 5000000;
        }
#ifdef MGBA_TF_ROM_SRAM_LIBRARY
        if (sram_recognized) {
#ifdef MGBA_TF_ROM_SRAM_MENU_TEST
            // Keep the last committed image available for the independent reload comparison.
            if (!recovered)
#endif
            {
                const esp_err_t saved = game_sram_autosave(now_frame);
                if (saved != ESP_OK) {
                    report_sram_error("autosave", saved);
                    return;
                }
            }
        }
#endif
#ifdef MGBA_TF_ROM_SRAM_MENU_TEST
        if (recovered && sram_menu_frame == 120) {
            const uint32_t vram = esp_rom_crc32_le(0, (const uint8_t *)gba->video.vram, SIZE_VRAM);
            ESP_LOGI(tag, "tf_sram_menu_test restored=1 frame=%u vram=%08" PRIx32, sram_menu_frame, vram);
        }
#endif
        if (frames == 120) {
            const int64_t now = esp_timer_get_time();
            ESP_LOGI(tag, "game_frames=%u lcd_updates=%u lcd_rows=%u elapsed_us=%" PRId64
                          " active_us=%" PRId64 " slowest_us=%" PRId64 " rom_signature=%08" PRIx32
                          " score=%" PRIu32 " best=%" PRIu32 " heap=%zu dma=%zu",
                     frames, shown, sent_rows, now - start, active_us, slowest_us,
                     core->busRead32(core, 0x02000000), score, saved_best, heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                     heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
#ifdef MGBA_GAME_AUDIO
            game_audio_report();
#endif
#ifdef MGBA_CASCADE7_CORE_PROFILE
            ESP_LOGI(tag, "cascade7_core_cycles frame=%u core=%" PRIu64 " events=%" PRIu64
                          " rows=%" PRIu64 " lcd_finish=%" PRIu64 " audio=%" PRIu64 " event_calls=%u",
                     cascade_frame, core_profile.core, core_profile.events, core_profile.rows,
                     core_profile.lcd_finish, core_profile.audio, core_profile.event_calls);
            memset(&core_profile, 0, sizeof(core_profile));
#endif
#ifdef MGBA_TF_ROM_CASCADE7_BENCHMARK
            const uint32_t vram_crc = esp_rom_crc32_le(0, (const uint8_t *)gba->video.vram, SIZE_VRAM);
            ESP_LOGI(tag, "cascade7_state frame=%u pc=%08" PRIx32 " dispcnt=%04x vram=%08" PRIx32,
                     cascade_frame, (uint32_t)gba->cpu->gprs[15], (unsigned)core->busRead16(core, 0x04000000),
                     vram_crc);
            if (cascade_frame == 960) ESP_LOGI(tag, "cascade7_done frame=%u", cascade_frame);
#endif
#ifdef MGBA_TF_ROM_UCITY_BENCHMARK
            ESP_LOGI(tag, "game_bench_state frames=%u pc=%08" PRIx32 " dispcnt=%04x",
                     benchmark_frame, (uint32_t)gba->cpu->gprs[15],
                     (unsigned)core->busRead16(core, 0x04000000));
#endif
#ifdef MGBA_TF_ROM_UCITY_PIPELINE_PROFILE
            ESP_LOGI(tag, "pipeline_window stage=%u frames=%u raster_us=%" PRId64
                          " lcd_rows_us=%" PRId64 " lcd_finish_us=%" PRId64
                          " timer_wait_us=%" PRId64 " tick_wait_us=%" PRId64 " overdue=%u",
                     (unsigned)pipeline_stage, frames, raster_us, lcd_rows_us, lcd_finish_us,
                     pace_timer_wait_us, pace_tick_wait_us, pace_overdue_frames);
            raster_us = lcd_rows_us = lcd_finish_us = pace_timer_wait_us = pace_tick_wait_us = 0;
            pace_overdue_frames = 0;
#endif
            start = now;
            frames = shown = sent_rows = 0;
            active_us = slowest_us = 0;
        }
#ifdef HI_YAKA_PAGED_SRAM
        if (game_sram_error() != ESP_OK) {
#ifdef MGBA_TF_ROM_SRAM_LIBRARY
            report_sram_error("bus", game_sram_error());
#else
            ESP_LOGE(tag, "sram_io_error=%s", esp_err_to_name(game_sram_error()));
#endif
            return;
        }
#endif
#ifdef MGBA_TF_ROM_CASCADE7_PAGED_SRAM
        if (cascade_frame == (recovered ? 120 : 600)) {
            const bool paged = gba->memory.savedata.type == SAVEDATA_SRAM && !gba->memory.savedata.data;
            const uint32_t vram = esp_rom_crc32_le(0, (const uint8_t *)gba->video.vram, SIZE_VRAM);
            const uint32_t expected_vram = recovered ? 0x3a7257d1 : 0xf1e6271b;
            const uint32_t expected_sram = recovered ? 0x351ee98c : 0x71a77d3d;
            const esp_err_t result = paged && vram == expected_vram ?
                game_sram_cascade7_checkpoint(!recovered, expected_sram) : ESP_ERR_INVALID_STATE;
            ESP_LOGI(tag, "cascade7_sram_done frame=%u restored=%d paged=%d vram=%08" PRIx32 " result=%s",
                     cascade_frame, recovered, paged, vram, esp_err_to_name(result));
            if (result != ESP_OK) return;
            if (!recovered) esp_restart();
        }
#endif
#ifdef MGBA_TF_ROM_UCITY_PAGED_SRAM
        const bool checkpoint = recovered ? benchmark_frame == 700 : benchmark_frame == 1320;
        if (checkpoint) {
            const unsigned mode = core->busRead16(core, 0x04000000);
            const bool backed = gba->memory.savedata.type == SAVEDATA_SRAM && !gba->memory.savedata.data;
            const esp_err_t result = mode == 0x1740 && backed ?
                game_sram_checkpoint(!recovered) : ESP_ERR_INVALID_STATE;
            ESP_LOGI(tag, "sram_replay_done cycles=%u restored=%d mode=%04x paged=%d result=%s",
                     benchmark_frame, recovered, mode, backed, esp_err_to_name(result));
            if (result != ESP_OK) return;
            if (!recovered) esp_restart();
        }
#ifdef MGBA_TF_ROM_UCITY_CITY_HEADLESS
        if (recovered && benchmark_frame == 1201) {
            ESP_LOGI(tag, "city_headless_done frame=%u mode=%04x", benchmark_frame,
                     (unsigned)core->busRead16(core, 0x04000000));
        }
#endif
#endif
        pace_frame();
    }
}
