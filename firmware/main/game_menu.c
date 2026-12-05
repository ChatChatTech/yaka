#include "game_menu.h"
#ifdef MGBA_TF_ROM_SRAM_MENU_TEST
#include <string.h>
#endif

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "game_catalog.h"
#include "game_ports.h"
#include "lcd_probe.h"

enum { width = 240, height = 160 };

static const uint8_t letters[26][7] = {
    {14,17,17,31,17,17,17}, {30,17,17,30,17,17,30}, {14,17,16,16,16,17,14},
    {30,17,17,17,17,17,30}, {31,16,16,30,16,16,31}, {31,16,16,30,16,16,16},
    {14,17,16,23,17,17,14}, {17,17,17,31,17,17,17}, {14,4,4,4,4,4,14},
    {7,2,2,2,18,18,12},    {17,18,20,24,20,18,17}, {16,16,16,16,16,16,31},
    {17,27,21,21,17,17,17},{17,25,21,19,17,17,17}, {14,17,17,17,17,17,14},
    {30,17,17,30,16,16,16},{14,17,17,17,21,18,13}, {30,17,17,30,20,18,17},
    {15,16,16,14,1,1,30},  {31,4,4,4,4,4,4},      {17,17,17,17,17,17,14},
    {17,17,17,17,17,10,4}, {17,17,17,21,21,27,17},{17,17,10,4,10,17,17},
    {17,17,10,4,4,4,4},    {31,1,2,4,8,16,31},
};

#ifdef MGBA_TF_ROM_LIBRARY
static const uint8_t digits[10][7] = {
    {14,17,19,21,25,17,14}, {4,12,4,4,4,4,14}, {14,17,1,2,4,8,31},
    {30,1,1,14,1,1,30}, {2,6,10,18,31,2,2}, {31,16,16,30,1,1,30},
    {14,16,16,30,17,17,14}, {31,1,2,4,8,8,8}, {14,17,17,14,17,17,14},
    {14,17,17,15,1,1,14},
};
#endif

static void band(uint16_t *row, int y, int x, int top, int w, int h, uint16_t color)
{
    if (y < top || y >= top + h) return;
    for (int i = x; i < x + w; ++i) row[i] = color;
}

static void label(uint16_t *row, int y, int x, int top, const char *text, int scale, uint16_t color)
{
    if (y < top || y >= top + 7 * scale) return;
    for (; *text; ++text, x += 6 * scale) {
        if (x + 5 * scale > width) break;
        const unsigned line = (y - top) / scale;
        uint8_t bits = 0;
        if (*text >= 'A' && *text <= 'Z') bits = letters[*text - 'A'][line];
#ifdef MGBA_TF_ROM_LIBRARY
        if (*text >= 'a' && *text <= 'z') bits = letters[*text - 'a'][line];
        if (*text >= '0' && *text <= '9') bits = digits[*text - '0'][line];
        if (*text == '.' && line == 6) bits = 4;
        if ((*text == '-' && line == 3) || (*text == '_' && line == 6)) bits = 14;
#endif
        for (int i = 0; i < 5; ++i) {
            if (bits & (16 >> i)) band(row, y, x + i * scale, top, scale, 7 * scale, color);
        }
    }
}

static void thumbnail(uint16_t *row, int y, int top, int index)
{
    const uint16_t mint = 0x45F2;
    const uint16_t gold = 0xFE49;
    const uint16_t coral = 0xFAEA;
    const uint16_t blue = 0x759F;
    const uint16_t inactive = 0x294C;
    band(row, y, 18, top + 3, 28, 24, 0x110B);
    if (index == 0) {
        band(row, y, 22, top + 16, 8, 8, mint);
        band(row, y, 34, top + 7, 7, 7, gold);
    } else if (index == 1) {
        band(row, y, 29, top + 5, 1, 20, inactive);
        band(row, y, 35, top + 5, 1, 20, inactive);
        band(row, y, 24, top + 9, 4, 5, coral);
        band(row, y, 31, top + 19, 4, 5, blue);
    } else {
        band(row, y, 30, top + 6, 4, 6, inactive);
        band(row, y, 24, top + 13, 5, 5, inactive);
        band(row, y, 35, top + 13, 5, 5, gold);
        band(row, y, 30, top + 19, 4, 5, inactive);
    }
}

static esp_err_t draw_menu(uint16_t *row, int selected, bool tf_ready, bool have_roms)
{
    for (int y = 0; y < height; ++y) {
        band(row, y, 0, 0, width, height, 0x0864);
        band(row, y, 0, 0, width, 30, 0x112B);
        band(row, y, 0, 29, width, 1, 0x35AF);
        label(row, y, 13, 8, "YAKA ARCADE", 2, 0xFFFF);
        label(row, y, 173, 11, tf_ready ? "TF READY" : "BUILT IN", 1, 0x85F5);
        for (int i = 0; i < GAME_COUNT; ++i) {
            const int top = 34 + 33 * i;
            const uint16_t edge = i == selected ? 0x55F2 : 0x2129;
            band(row, y, 8, top, 224, 30, edge);
            band(row, y, 11, top + 1, 220, 28, i == selected ? 0x222C : 0x1108);
            thumbnail(row, y, top, i);
            const GameSpec *game = game_catalog(i);
            label(row, y, 54, top + 4, game->title, 2, 0xFFFF);
            label(row, y, 55, top + 20, game->description, 1, 0xADF9);
        }
        band(row, y, 0, 137, width, 23, 0x112B);
        label(row, y, 12, 140, "UP DOWN BROWSE", 1, 0xBEBB);
        label(row, y, 156, 140, "PWR A PLAY", 1, 0x85F5);
        label(row, y, 12, 150, have_roms ? "PWR B TF ROMS" : "HOLD BOTH PWR KEYS TO EXIT", 1, 0xA533);
        const esp_err_t result = lcd_probe_write_row(y, row);
        if (result != ESP_OK) {
            lcd_probe_finish(true);
            return result;
        }
    }
    lcd_probe_finish(false);
    return ESP_OK;
}

#ifdef MGBA_TF_ROM_LIBRARY
static esp_err_t draw_tf_menu(uint16_t* row, const TfRomLibrary* library, int selected, const char* message)
{
    const int first = (selected / 5) * 5;
    for (int y = 0; y < height; ++y) {
        band(row, y, 0, 0, width, height, 0x0864);
        band(row, y, 0, 0, width, 30, 0x112B);
        label(row, y, 13, 8, "TF ROMS", 2, 0xFFFF);
        if (message) {
            label(row, y, 14, 57, message, 1, 0xFE49);
            label(row, y, 14, 84, "PWR A BACK TO MENU", 1, 0x85F5);
        } else {
            for (int i = first; i < first + 5 && i < (int)library->count; ++i) {
                const int top = 36 + 19 * (i - first);
                band(row, y, 8, top, 224, 16, i == selected ? 0x35AF : 0x112B);
                label(row, y, 13, top + 5, library->name[i], 1, 0xFFFF);
            }
            band(row, y, 0, 137, width, 23, 0x112B);
#ifdef MGBA_TF_ROM_SRAM_LIBRARY
            label(row, y, 12, 139, "PWR A PLAY   PWR B BACK", 1, 0x85F5);
            label(row, y, 12, 150, "SAVE SUPPORTED ON SELECT ROMS", 1, 0xA533);
#else
            label(row, y, 12, 145, "PWR A PLAY   PWR B BACK", 1, 0x85F5);
#endif
        }
        const esp_err_t status = lcd_probe_write_row(y, row);
        if (status != ESP_OK) {
            lcd_probe_finish(true);
            return status;
        }
    }
    lcd_probe_finish(false);
    return ESP_OK;
}

int game_show_tf_error(uint16_t* row, const char* message)
{
    return draw_tf_menu(row, NULL, 0, message);
}

int game_menu_select(uint16_t *row, bool tf_ready, const TfRomLibrary *library)
#else
int game_menu_select(uint16_t *row, bool tf_ready)
#endif
{
    int selected = 0;
    uint32_t last = 0;
    bool armed = false;
    bool have_roms = false;
#ifdef MGBA_TF_ROM_LIBRARY
    bool tf_page = false;
    int tf_selected = 0;
    have_roms = library && library->count > 0;
    ESP_LOGI("yaka_arcade", "tf_roms=%u", have_roms ? library->count : 0);
#endif
    ESP_LOGI("yaka_arcade", "menu=ready entries=%u tf=%d", GAME_COUNT, tf_ready);
    if (draw_menu(row, selected, tf_ready, have_roms) != ESP_OK) return -1;
#if defined(MGBA_GAME_AUTOTEST) || defined(MGBA_TF_ROM_SRAM_MENU_TEST)
    unsigned poll = 0;
#endif
#ifdef MGBA_TF_ROM_SRAM_MENU_TEST
    unsigned test_index = 0;
    while (have_roms && test_index < library->count &&
           strcmp(library->name[test_index], "CASCADE7.GBA") != 0) ++test_index;
    if (!have_roms || test_index == library->count) return -1;
#endif
    for (;;) {
        uint32_t keys = game_input_keys();
#ifdef MGBA_GAME_AUTOTEST
        // Exercise the same menu transition code as the buttons during an automated run.
        if (poll % 2 == 1 && poll < 2 * MGBA_MENU_TEST_INDEX) keys = 0x080;
        if (poll == 2 * MGBA_MENU_TEST_INDEX + 1) keys = 0x001;
        ++poll;
#elif defined(MGBA_TF_ROM_SRAM_MENU_TEST)
        // Exercise the ordinary TF page, selection and confirmation transitions.
        if (poll == 1) keys = 0x002;
        if (poll >= 3 && poll < 3 + 2 * test_index && poll % 2) keys = 0x080;
        if (poll == 3 + 2 * test_index) keys = 0x001;
        ++poll;
#endif
        if (keys == 0) armed = true;
        const uint32_t pressed = armed ? keys & ~last : 0;
        last = keys;
#ifdef MGBA_TF_ROM_LIBRARY
        if (have_roms && (pressed & 0x002)) {
            tf_page = !tf_page;
            ESP_LOGI("yaka_arcade", "menu=page name=%s", tf_page ? "tf" : "arcade");
            const esp_err_t status = tf_page ? draw_tf_menu(row, library, tf_selected, NULL) :
                draw_menu(row, selected, tf_ready, have_roms);
            if (status != ESP_OK) return -1;
            continue;
        }
        if (tf_page) {
            const int total = (int)library->count;
            int tf_next = tf_selected;
            if (pressed & 0x040) tf_next = (tf_selected + total - 1) % total;
            if (pressed & 0x080) tf_next = (tf_selected + 1) % total;
            if (tf_next != tf_selected) {
                tf_selected = tf_next;
                if (draw_tf_menu(row, library, tf_selected, NULL) != ESP_OK) return -1;
            }
            if (pressed & 0x009) {
                ESP_LOGI("yaka_arcade", "menu=tf_launch index=%d name=%s", tf_selected, library->name[tf_selected]);
                while (game_input_keys() != 0) vTaskDelay(1);
                return GAME_COUNT + tf_selected;
            }
            vTaskDelay(1);
            continue;
        }
#endif
        int next = selected;
        if (pressed & 0x040) next = (selected + GAME_COUNT - 1) % GAME_COUNT;
        if (pressed & 0x080) next = (selected + 1) % GAME_COUNT;
        if (next != selected) {
            selected = next;
            ESP_LOGI("yaka_arcade", "menu=selection index=%d title=%s", selected, game_catalog(selected)->title);
            if (draw_menu(row, selected, tf_ready, have_roms) != ESP_OK) return -1;
        }
        if (pressed & 0x009) {
            ESP_LOGI("yaka_arcade", "menu=launch index=%d title=%s", selected, game_catalog(selected)->title);
            while (game_input_keys() != 0) vTaskDelay(1);
            return selected;
        }
        vTaskDelay(1);
    }
}
