#include "theme.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "lcd.h"
#include "nvs.h"
#include "ui.h"

static const char *TAG = "theme";

static const struct { const char *label; uint32_t def; } slots[TH_COUNT] = {
    [TH_BG] = {"Background", 0x000000},
    [TH_NUM] = {"Station number", 0xEBEBEB},
    [TH_NAME] = {"Station name", 0xFFB000},
    [TH_TITLE] = {"Track title", 0xEBEBEB},
    [TH_STATE] = {"Status (stopped, connecting…)", 0xFFB000},
    [TH_DETAIL] = {"Details (playing, format, date)", 0x82828C},
    [TH_BARS] = {"Wi-Fi bars", 0xEBEBEB},
    [TH_BARS_OFF] = {"Wi-Fi bars, unused", 0x282830},
    [TH_CLOCK] = {"Clock digits", 0xEBEBEB},
    [TH_COLON] = {"Clock colon", 0xFFB000},
    [TH_TEMP] = {"Temperature", 0xFFB000},
    [TH_COND] = {"Weather condition", 0xEBEBEB},
};

static uint32_t rgb[TH_COUNT];
static uint16_t c565[TH_COUNT];
static int bright = 80, saved_bright = 80;
static int64_t adj_at;

static void apply(void) {
    for (int i = 0; i < TH_COUNT; i++)
        c565[i] = RGB((rgb[i] >> 16) & 255, (rgb[i] >> 8) & 255, rgb[i] & 255);
}

uint16_t theme(theme_slot_t s) { return c565[s]; }
uint32_t theme_rgb(theme_slot_t s) { return rgb[s]; }
const char *theme_label(theme_slot_t s) { return slots[s].label; }

// Stored as one string of 6 hex digits per slot; a shorter string (older
// firmware) leaves the new slots at their defaults.
void theme_init(void) {
    for (int i = 0; i < TH_COUNT; i++) rgb[i] = slots[i].def;
    nvs_handle_t h;
    char s[6 * TH_COUNT + 1];
    size_t n = sizeof s;
    if (nvs_open("radio", NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_str(h, "colors", s, &n) == ESP_OK) {
            for (int i = 0; i < TH_COUNT && (size_t)(i + 1) * 6 <= strlen(s); i++) {
                char one[7];
                memcpy(one, s + 6 * i, 6);
                one[6] = 0;
                rgb[i] = (uint32_t)strtoul(one, NULL, 16) & 0xFFFFFF;
            }
        }
        int32_t b;
        if (nvs_get_i32(h, "bright", &b) == ESP_OK && b >= 5 && b <= 100) bright = saved_bright = b;
        nvs_close(h);
    }
    apply();
}

int theme_brightness(void) { return bright; }
void theme_apply_brightness(void) { lcd_backlight(bright); }

void theme_set_brightness(int p) {
    if (p < 5) p = 5;
    if (p > 100) p = 100;
    bright = p;
    lcd_backlight(p);
    saved_bright = -1;
    theme_save_brightness();
}

int theme_adjust_brightness(int delta) {
    int p = bright + delta;
    bright = p < 5 ? 5 : p > 100 ? 100 : p;
    lcd_backlight(bright);
    adj_at = esp_timer_get_time();
    return bright;
}

int64_t theme_brightness_changed_at(void) { return adj_at; }

void theme_save_brightness(void) {
    if (bright == saved_bright) return;
    nvs_handle_t h;
    if (nvs_open("radio", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_i32(h, "bright", bright);
    nvs_commit(h);
    nvs_close(h);
    saved_bright = bright;
}

bool theme_set_all(const uint32_t in[TH_COUNT]) {
    char s[6 * TH_COUNT + 1];
    for (int i = 0; i < TH_COUNT; i++) snprintf(s + 6 * i, 7, "%06lX", (unsigned long)(in[i] & 0xFFFFFF));
    nvs_handle_t h;
    if (nvs_open("radio", NVS_READWRITE, &h) != ESP_OK) return false;
    bool ok = nvs_set_str(h, "colors", s) == ESP_OK && nvs_commit(h) == ESP_OK;
    nvs_close(h);
    if (!ok) return false;
    for (int i = 0; i < TH_COUNT; i++) rgb[i] = in[i] & 0xFFFFFF;
    apply();
    ESP_LOGI(TAG, "colors %s", s);
    ui_redraw();
    return true;
}

void theme_reset(void) {
    uint32_t d[TH_COUNT];
    for (int i = 0; i < TH_COUNT; i++) d[i] = slots[i].def;
    theme_set_all(d);
}
