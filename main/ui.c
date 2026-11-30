// Screen layout, landscape 240x135:
//   0..16    top bar: "3/6", state, battery, Wi-Fi bars
//   19..45   station name (bold)
//   50..112  track title, word-wrapped to 3 lines
//   118..134 stream format
// Redraws only the parts whose data changed; polled every 50 ms.
#include "ui.h"
#include <stdio.h>
#include <string.h>
#include "app.h"
#include "battery.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lcd.h"
#include "net.h"
#include "ota.h"
#include "player.h"

#define BG RGB(0, 0, 0)
#define C_DIM RGB(130, 130, 140)
#define C_ACCENT RGB(255, 176, 0)
#define C_TEXT RGB(235, 235, 235)
#define C_BAR RGB(0, 150, 255)
#define C_BAR_BG RGB(40, 40, 48)
#define C_OK RGB(80, 200, 90)
#define C_LOW RGB(230, 60, 50)

static volatile bool force = true;
void ui_redraw(void) { force = true; }

static int rssi_bars(int rssi) {
    return rssi == 0 ? 0 : rssi > -55 ? 4 : rssi > -65 ? 3 : rssi > -75 ? 2 : 1;
}

static void draw_top(int idx, player_state_t ps, int bars) {
    char left[32];
    static const char *names[] = {"стоп", "з'єднання…", "буферизація…", "грає"};
    const char *state = app_paused() ? "пауза" : names[ps];
    snprintf(left, sizeof left, "%d/%d  %s", idx + 1, station_count, state);
    lcd_text(0, 0, 150, &font_small, left, ps == PLAYER_PLAYING ? C_DIM : C_ACCENT, BG, ALIGN_LEFT);
    lcd_fill(208, 0, 32, font_small.height, BG);
    for (int i = 0; i < 4; i++) {
        int h = 4 + i * 3;
        lcd_fill(214 + i * 6, 14 - h, 4, h, i < bars ? C_TEXT : C_BAR_BG);
    }
}

// Battery: "87%" + icon, or "USB" with a full icon when no cell is being drained.
// pct < 0 hides it.
static void draw_battery(int pct, bool usb) {
    char t[8];
    if (pct < 0) { lcd_fill(150, 0, 58, font_small.height, BG); return; }
    snprintf(t, sizeof t, usb ? "USB" : "%d%%", pct);
    uint16_t c = usb ? C_BAR : pct <= 15 ? C_LOW : pct <= 35 ? C_ACCENT : C_OK;
    lcd_text(150, 0, 33, &font_small, t, usb ? C_BAR : C_DIM, BG, ALIGN_RIGHT);
    // outline 20x10 at (185,3) + nub
    const int x = 185, y = 3, w = 20, h = 10;
    lcd_fill(183, 0, 25, font_small.height, BG);
    lcd_fill(x, y, w, 1, C_DIM);
    lcd_fill(x, y + h - 1, w, 1, C_DIM);
    lcd_fill(x, y, 1, h, C_DIM);
    lcd_fill(x + w - 1, y, 1, h, C_DIM);
    lcd_fill(x + w, y + 3, 2, h - 6, C_DIM);
    int fill = usb ? w - 4 : (w - 4) * pct / 100;
    if (fill < 1 && pct > 0) fill = 1;
    if (fill > 0) lcd_fill(x + 2, y + 2, fill, h - 4, c);
}

// Word-wrap into up to 3 lines; the last line gets an ellipsis if text remains.
static void draw_title(const char *t) {
    const int lines = 3, y0 = 50, w = LCD_W;
    const char *p = t;
    for (int ln = 0; ln < lines; ln++) {
        char buf[200] = "";
        while (*p == ' ') p++;
        const char *best = NULL, *q = p;
        while (*q) {
            const char *nx = q;
            utf8_next(&nx);
            if (lcd_text_width(&font_text, p, (int)(nx - p)) > w) break;
            q = nx;
            if (*q == ' ' || !*q) best = q;
        }
        if (!*q) best = q;                 // rest fits
        if (!best) best = q > p ? q : p;   // single long word: hard break
        size_t n = (size_t)(best - p);
        if (n >= sizeof buf - 4) n = sizeof buf - 4;
        memcpy(buf, p, n);
        buf[n] = 0;
        p = best;
        if (ln == lines - 1 && *p) {
            // trim until "…" fits
            while (n && lcd_text_width(&font_text, buf, -1) + lcd_text_width(&font_text, "…", -1) > w) {
                do n--; while (n && (buf[n] & 0xC0) == 0x80);
                buf[n] = 0;
            }
            strcat(buf, "…");
        }
        lcd_text(0, y0 + ln * font_text.height, w, &font_text, buf, C_TEXT, BG, ALIGN_LEFT);
    }
}

static void draw_format(void) {
    char f[48];
    player_format(f, sizeof f);
    lcd_text(0, 118, LCD_W, &font_small, f, C_DIM, BG, ALIGN_LEFT);
}

static void ui_task(void *arg) {
    int last_idx = -1, last_bars = -1;
    bool last_paused = false;
    player_state_t last_ps = -1;
    uint32_t last_chg = 0;
    char last_name[192] = "";
    int tick = 0, bars = 0, pct = -1, last_pct = -2;
    bool usb = false, last_usb = false;
    for (;;) {
        bool f = force;
        force = false;
        if (f) lcd_fill(0, 0, LCD_W, LCD_H, BG);
        int idx = app_station();
        player_state_t ps = player_state();
        if (tick++ % 40 == 0) bars = rssi_bars(net_rssi());
        if (tick % 100 == 1) {   // every 5 s
            int mv = battery_mv();
            usb = battery_on_usb(mv);
            int p = battery_percent(mv);
            // hysteresis: ignore 1% jitter
            if (usb || pct < 0 || p > pct + 1 || p < pct - 1) pct = p;
        }
        if (f || pct != last_pct || usb != last_usb) {
            draw_battery(pct, usb);
            last_pct = pct; last_usb = usb;
        }
        if (f || idx != last_idx || ps != last_ps || bars != last_bars || app_paused() != last_paused) {
            draw_top(idx, ps, bars);
            last_ps = ps; last_bars = bars; last_paused = app_paused();
        }
        // Station: the configured name; the stream's own icy-name is shown under it
        // only while no track title is known.
        if (f || idx != last_idx) {
            lcd_text(0, 19, LCD_W, &font_big, stations[idx].name, C_ACCENT, BG, ALIGN_LEFT);
            last_idx = idx;
            last_chg = ~player_change_count();   // force title redraw
        }
        static int last_ota = -1;
        int op = ota_progress();
        if (op != last_ota) {
            if (op >= 0) {
                char t[48];
                snprintf(t, sizeof t, "Оновлення прошивки %d%%", op);
                lcd_text(0, 50, LCD_W, &font_text, t, C_ACCENT, BG, ALIGN_LEFT);
                lcd_fill(0, 50 + font_text.height, LCD_W, 2 * font_text.height, BG);
                lcd_fill(0, 50 + font_text.height + 6, LCD_W * op / 100, 8, C_ACCENT);
                strcpy(last_name, "\x01");   // force title redraw afterwards
                last_chg = ~player_change_count();
            }
            last_ota = op;
        }
        uint32_t chg = player_change_count();
        if (op < 0 && (f || chg != last_chg)) {
            const char *t = player_title();
            const char *nm = player_stream_name();
            if (!t[0]) t = nm[0] ? nm : "";
            if (idx != app_playing_station()) t = "";   // browsing: old title would mislead
            if (f || strcmp(t, last_name)) {
                draw_title(t);
                strlcpy(last_name, t, sizeof last_name);
            }
            if (idx == app_playing_station()) draw_format();
            else lcd_fill(0, 118, LCD_W, font_small.height, BG);
            last_chg = chg;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

void ui_start(void) {
    lcd_init();
    battery_init();
    xTaskCreatePinnedToCore(ui_task, "ui", 4096, NULL, 3, NULL, 0);
}
