#include <inttypes.h>
#include <stdint.h>

#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mgba/core/core.h"
#include "mgba/gba/core.h"
#include "mgba/internal/gba/gba.h"
#include "mgba/internal/gba/renderers/video-software.h"
#include "mgba-util/vfs.h"
#include "lcd_probe.h"

static const char *const tag = "hiyaka_mgba";

/* ARM7TDMI diagnostic ROM. It stores 0x59414B41 at 0x02000000 and loops.
 * Entry branches over the cartridge header. The HLE BIOS is supplied by mGBA.
 */
static color_t scanline[240];
static unsigned red_rows;
static color_t frame_marker_color;
static bool frame_marker_matches;
static bool send_to_lcd;
static int lcd_rows;
static esp_err_t lcd_result;
static void (*draw_scanline)(struct GBAVideoRenderer *, int);

static const uint32_t rom[1024] = {
    [0] = 0xEA00002E,      /* b 0x080000C0 */
    [0xA0 / 4] = 0x414B4159, /* title: YAKA */
    [0xAC / 4] = 0x54535948,
    [0xB0 / 4] = 0x00903030, /* maker and fixed header byte */
    [0xC0 / 4] = 0xE3A00402, /* mov r0, #0x02000000 */
    [0xC4 / 4] = 0xE59F1034, /* ldr r1, signature */
    [0xC8 / 4] = 0xE5801000, /* str r1, [r0] */
    [0xCC / 4] = 0xE59F0030, /* ldr r0, DISPCNT */
    [0xD0 / 4] = 0xE59F1030, /* ldr r1, mode 3 + BG2 */
    [0xD4 / 4] = 0xE1C010B0, /* strh r1, [r0] */
    [0xD8 / 4] = 0xE59F002C, /* ldr r0, VRAM */
    [0xDC / 4] = 0xE3A0101F, /* mov r1, #0x1f (red) */
    [0xE0 / 4] = 0xE59F2028, /* ldr r2, red pixel count */
    [0xE4 / 4] = 0xE0C010B2, /* strh r1, [r0], #2 */
    [0xE8 / 4] = 0xE2522001, /* subs r2, r2, #1 */
    [0xEC / 4] = 0x1AFFFFFC, /* bne 0x080000E4 */
    [0xF0 / 4] = 0xEAFFFFFE, /* b . */
    [0x100 / 4] = 0x59414B41,
    [0x104 / 4] = 0x04000000,
    [0x108 / 4] = 0x00000403,
    [0x10C / 4] = 0x06000000,
    [0x110 / 4] = 240 * 16,
};

static void log_memory(const char *stage)
{
    const uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    const uint32_t dma_caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA;
    ESP_LOGI(tag, "%s free=%zu largest=%zu minimum=%zu dma_free=%zu dma_largest=%zu", stage,
             heap_caps_get_free_size(caps), heap_caps_get_largest_free_block(caps),
             heap_caps_get_minimum_free_size(caps), heap_caps_get_free_size(dma_caps),
             heap_caps_get_largest_free_block(dma_caps));
}

enum { marker_x = 112, marker_y = 72, marker_width = 16, marker_height = 16 };

static void render_scanline(struct GBAVideoRenderer *renderer, int y)
{
    struct GBAVideoSoftwareRenderer *software = (struct GBAVideoSoftwareRenderer *)renderer;
    /* A shared destination row cannot retain pixels from a prior frame. */
    software->scanlineDirty[y >> 5] |= UINT32_C(1) << (y & 31);
    draw_scanline(renderer, y);
    if (y == 0 && scanline[0] == mColorFrom555(0x001F)) {
        ++red_rows;
    }
    if (send_to_lcd && lcd_result == ESP_OK && y == lcd_rows) {
        if (y >= marker_y && y < marker_y + marker_height) {
            for (int x = marker_x; x < marker_x + marker_width; ++x) {
                frame_marker_matches &= scanline[x] == frame_marker_color;
            }
        }
        lcd_result = lcd_probe_write_row(y, scanline);
        if (lcd_result == ESP_OK) {
            ++lcd_rows;
        }
    }
}

/* The host toggles a marker in emulated VRAM to verify the renderer and transport
 * with changing pixels. The cartridge still executes during every emulated frame.
 */
static void run_display_test(struct mCore *core, struct GBA *gba, int skip)
{
    const unsigned target = 60;
    const uint32_t initial_frame = core->frameCounter(core);
    unsigned shown = 0;
    unsigned marker_checks = 0;
    unsigned errors = 0;
    int64_t active_us = 0;
    int64_t max_display_us = 0;
    gba->video.frameskip = skip;
    gba->video.frameskipCounter = 0;
    const int64_t wall_start = esp_timer_get_time();
    for (unsigned frame = 0; frame < target; ++frame) {
        const bool should_draw = gba->video.frameskipCounter <= 0;
        const int64_t start = esp_timer_get_time();
        lcd_result = ESP_OK;
        lcd_rows = 0;
        frame_marker_matches = true;
        if (should_draw) {
            const uint16_t color = (shown / 8) % 2 == 0 ? 0x03E0 : 0x7C00;
            frame_marker_color = mColorFrom555(color);
            for (int y = marker_y; y < marker_y + marker_height; ++y) {
                for (int x = marker_x; x < marker_x + marker_width; ++x) {
                    core->busWrite16(core, 0x06000000 + 2 * (y * 240 + x), color);
                }
            }
        }
        send_to_lcd = should_draw;
        core->runFrame(core);
        send_to_lcd = false;
        const int64_t elapsed = esp_timer_get_time() - start;
        active_us += elapsed;
        if (should_draw) {
            const bool frame_ok = lcd_result == ESP_OK && lcd_rows == 160;
            lcd_probe_finish(shown == 0 || !frame_ok);
            if (!frame_ok) {
                ESP_LOGE(tag, "display frame=%u skip=%d rows=%d error=%s",
                         frame, skip, lcd_rows, esp_err_to_name(lcd_result));
                ++errors;
                break;
            }
            marker_checks += frame_marker_matches;
            ++shown;
            if (elapsed > max_display_us) max_display_us = elapsed;
        }
        vTaskDelay(1);
    }
    const int64_t wall_us = esp_timer_get_time() - wall_start;
    const uint32_t frames = core->frameCounter(core) - initial_frame;
    const unsigned expected = target / (unsigned)(skip + 1);
    const bool passed = !errors && frames == target && shown == expected && marker_checks == shown
                        && core->busRead32(core, 0x02000000) == 0x59414B41;
    ESP_LOGI(tag, "sustain=%s skip=%d emulated=%" PRIu32 " displayed=%u marker_ok=%u errors=%u"
                  " active_us=%" PRId64 " wall_us=%" PRId64 " max_display_us=%" PRId64,
             passed ? "PASS" : "FAIL", skip, frames, shown, marker_checks, errors,
             active_us, wall_us, max_display_us);
    log_memory("after_sustain");
}

static void allocation_failed(size_t size, uint32_t caps, const char *function)
{
    esp_rom_printf("mGBA allocation failed: size=%u caps=0x%x function=%s\n",
                   (unsigned)size, (unsigned)caps, function);
}

void app_main(void)
{
    /* The first-article NS4150B enable is active high on GPIO23. */
    if (gpio_set_level(GPIO_NUM_23, 0) != ESP_OK ||
        gpio_set_direction(GPIO_NUM_23, GPIO_MODE_OUTPUT) != ESP_OK) {
        ESP_LOGE(tag, "Could not keep the amplifier disabled");
        return;
    }
    ESP_ERROR_CHECK(heap_caps_register_failed_alloc_callback(allocation_failed));
    ESP_LOGI(tag, "struct_sizes gba=%zu arm=%zu", sizeof(struct GBA), sizeof(struct ARMCore));
    log_memory("before_lcd_reservation");
    // Reserve GDMA descriptors before the GBA allocates its large RAM areas.
    const esp_err_t lcd_ready = lcd_probe_init();
    ESP_LOGI(tag, "lcd_reservation=%s", esp_err_to_name(lcd_ready));
    log_memory("before_core");
    struct mCore *core = GBACoreCreate();
    if (!core || !core->init(core)) {
        log_memory("core_init_failed");
        return;
    }
    log_memory("after_core_init");
    mCoreInitConfig(core, NULL);
    core->opts.skipBios = true;
    struct VFile *file = VFileFromConstMemory(rom, sizeof(rom));
    if (!file || !core->loadROM(core, file)) {
        ESP_LOGE(tag, "ROM load failed");
        mCoreConfigDeinit(&core->config);
        core->deinit(core);
        return;
    }
    core->reset(core);
    log_memory("after_rom_reset");

    const uint32_t initial_frame = core->frameCounter(core);
    int64_t duration = 0;
    int64_t worst_frame = 0;
    for (unsigned frame = 0; frame < 60; ++frame) {
        const int64_t start = esp_timer_get_time();
        core->runFrame(core);
        const int64_t elapsed = esp_timer_get_time() - start;
        duration += elapsed;
        if (elapsed > worst_frame) {
            worst_frame = elapsed;
        }
        vTaskDelay(1);
    }
    const uint32_t signature = core->busRead32(core, 0x02000000);
    const uint32_t frames = core->frameCounter(core) - initial_frame;
    const bool passed = signature == 0x59414B41 && frames == 60;
    ESP_LOGI(tag, "smoke=%s signature=%08" PRIx32 " frames=%" PRIu32
                  " elapsed_us=%" PRId64 " worst_frame_us=%" PRId64,
             passed ? "PASS" : "FAIL", signature, frames, duration, worst_frame);
    log_memory("after_frames");
    if (passed) {
        core->setVideoBuffer(core, scanline, 0);
        core->reset(core);
        struct GBA *gba = core->board;
        struct GBAVideoRenderer *renderer = gba->video.renderer;
        draw_scanline = renderer->drawScanline;
        renderer->drawScanline = render_scanline;
        int64_t render_duration = 0;
        for (unsigned frame = 0; frame < 60; ++frame) {
            const int64_t start = esp_timer_get_time();
            core->runFrame(core);
            render_duration += esp_timer_get_time() - start;
            vTaskDelay(1);
        }
        ESP_LOGI(tag, "scanline=%s matching_red_rows=%u elapsed_us=%" PRId64,
                 red_rows >= 59 ? "PASS" : "FAIL", red_rows, render_duration);
        log_memory("after_scanline");
        if (red_rows >= 59 && lcd_ready == ESP_OK) {
            run_display_test(core, gba, 0);
            run_display_test(core, gba, 1);
        }
        renderer->drawScanline = draw_scanline;
    }
    mCoreConfigDeinit(&core->config);
    core->deinit(core);
}
