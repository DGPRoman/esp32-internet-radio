#pragma once
#include <stdbool.h>
#include <stdint.h>

// Screen colors, one per element, chosen on the setup page ("Colors" tab) and
// kept in NVS as 0xRRGGBB.
typedef enum {
    TH_BG, TH_NUM, TH_NAME, TH_TITLE, TH_STATE, TH_DETAIL, TH_BARS, TH_BARS_OFF,
    TH_CLOCK, TH_COLON, TH_TEMP, TH_COND, TH_COUNT
} theme_slot_t;

void theme_init(void);
uint16_t theme(theme_slot_t s);                  // as the LCD wants it (RGB565)
uint32_t theme_rgb(theme_slot_t s);              // 0xRRGGBB
const char *theme_label(theme_slot_t s);         // for the setup page
bool theme_set_all(const uint32_t rgb[TH_COUNT]); // saves and redraws; false if it could not save
void theme_reset(void);                          // back to the defaults

// Backlight, percent (5..100), kept next to the colors.
int theme_brightness(void);
void theme_set_brightness(int percent);   // saves and applies at once
void theme_apply_brightness(void);        // after the LCD is up
int theme_adjust_brightness(int delta);   // from the knob: applies now, saved by theme_save_brightness
void theme_save_brightness(void);         // no flash write if unchanged
int64_t theme_brightness_changed_at(void); // esp_timer time of the last knob change, 0 if none
