// Screen layout, landscape 240x135:
//   0..22    top bar: big "3/6", state, Wi-Fi bars
//   23..49   station name (bold)
//   50..112  track title, word-wrapped to 3 lines
//   118..134 stream format
// Redraws only the parts whose data changed; polled every 50 ms.
#include "ui.h"
#include <stdio.h>
#include <string.h>
#include "app.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lcd.h"
#include "net.h"
#include "player.h"
#include "stations.h"

#define BG RGB(0, 0, 0)
#define C_DIM RGB(130, 130, 140)
#define C_ACCENT RGB(255, 176, 0)
#define C_TEXT RGB(235, 235, 235)
#define C_BAR RGB(0, 150, 255)
#define C_BAR_BG RGB(40, 40, 48)
#define C_OK RGB(80, 200, 90)
#define C_LOW RGB(230, 60, 50)

#define TOP_H 23   // top bar height; the station name starts here

static volatile bool force = true;
void ui_redraw(void) { force = true; }

static int rssi_bars(int rssi) {
    return rssi == 0 ? 0 : rssi > -55 ? 4 : rssi > -65 ? 3 : rssi > -75 ? 2 : 1;
}

static void draw_top(int idx, player_state_t ps, int bars) {
    char num[24];
    static const char *names[] = {"stopped", "connecting…", "buffering…", "playing"};
    const char *state = net_mode() == NET_SETUP ? "setup"
                      : app_paused() ? "paused"
                      : net_mode() == NET_CONNECTING && ps != PLAYER_PLAYING ? "finding Wi-Fi…"
                      : names[ps];
    // Number in the cropped digit font; the state sits on the same baseline.
    snprintf(num, sizeof num, "%d/%d", idx + 1, stations_count());
    int nw = lcd_text_width(&font_num, num, -1) + 10;
    int sy = font_num.ascent - font_small.ascent;
    lcd_text(0, 0, nw, &font_num, num, C_TEXT, BG, ALIGN_LEFT);
    lcd_fill(0, font_num.height, nw, TOP_H - font_num.height, BG);
    lcd_fill(nw, 0, 208 - nw, sy, BG);
    lcd_text(nw, sy, 208 - nw, &font_small, state, ps == PLAYER_PLAYING ? C_DIM : C_ACCENT, BG, ALIGN_LEFT);
    lcd_fill(208, 0, 32, TOP_H, BG);
    for (int i = 0; i < 4; i++) {
        int h = 4 + i * 3;
        lcd_fill(214 + i * 6, font_num.ascent - h, 4, h, i < bars ? C_TEXT : C_BAR_BG);
    }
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

// Setup AP instructions in the title + format area.
static void draw_setup(void) {
    char l[64];
    if (net_setup_ip()[0]) {   // on the home network: phone on the same Wi-Fi
        lcd_text(0, 50, LCD_W, &font_text, "On a phone on this Wi-Fi:", C_TEXT, BG, ALIGN_LEFT);
        snprintf(l, sizeof l, "%s", net_setup_ip());
        lcd_text(0, 50 + font_text.height, LCD_W, &font_text, l, C_ACCENT, BG, ALIGN_LEFT);
        lcd_text(0, 50 + 2 * font_text.height, LCD_W, &font_text, "Press the knob when done", C_DIM, BG, ALIGN_LEFT);
        lcd_text(0, 118, LCD_W, &font_small, "stations and Wi-Fi, playback paused", C_DIM, BG, ALIGN_LEFT);
        return;
    }
    snprintf(l, sizeof l, "Wi-Fi: %s", net_setup_ssid());
    lcd_text(0, 50, LCD_W, &font_text, l, C_TEXT, BG, ALIGN_LEFT);
    snprintf(l, sizeof l, "Password: %s", net_setup_pass());
    lcd_text(0, 50 + font_text.height, LCD_W, &font_text, l, C_ACCENT, BG, ALIGN_LEFT);
    lcd_text(0, 50 + 2 * font_text.height, LCD_W, &font_text, "Open 192.168.4.1", C_TEXT, BG, ALIGN_LEFT);
    lcd_text(0, 118, LCD_W, &font_small, net_status_text(), C_DIM, BG, ALIGN_LEFT);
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
    int tick = 0, bars = 0;
    char name[STATION_NAME_LEN] = "";
    uint32_t last_ver = ~0u;
    for (;;) {
        bool f = force;
        force = false;
        if (f) lcd_fill(0, 0, LCD_W, LCD_H, BG);
        int idx = app_station();
        player_state_t ps = player_state();
        if (stations_version() != last_ver) {   // list edited: redraw name and count
            last_ver = stations_version();
            last_idx = -1;
        }
        if (idx != last_idx) station_get(idx, name, sizeof name, NULL, 0);
        if (tick++ % 40 == 0) bars = rssi_bars(net_rssi());
        static net_mode_t last_mode = -1;
        static char last_status[64];
        net_mode_t wm = net_mode();
        bool setup_changed = wm != last_mode || (wm == NET_SETUP && strcmp(last_status, net_status_text()));
        if (setup_changed) {
            if (wm == NET_SETUP) draw_setup();
            else if (last_mode == NET_SETUP) { last_name[0] = 1; last_name[1] = 0; last_chg = ~player_change_count(); }
            strlcpy(last_status, net_status_text(), sizeof last_status);
        }
        if (f || idx != last_idx || ps != last_ps || bars != last_bars || app_paused() != last_paused || wm != last_mode) {
            draw_top(idx, ps, bars);
            last_ps = ps; last_bars = bars; last_paused = app_paused();
        }
        last_mode = wm;
        if (wm == NET_SETUP) {
            if (f) draw_setup();
            if (f || idx != last_idx) {
                lcd_text(0, TOP_H, LCD_W, &font_big, name, C_ACCENT, BG, ALIGN_LEFT);
                last_idx = idx;
            }
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        // Station: the configured name; the stream's own icy-name is shown under it
        // only while no track title is known.
        if (f || idx != last_idx) {
            lcd_text(0, TOP_H, LCD_W, &font_big, name, C_ACCENT, BG, ALIGN_LEFT);
            last_idx = idx;
            last_chg = ~player_change_count();   // force title redraw
        }
        uint32_t chg = player_change_count();
        if (f || chg != last_chg) {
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
    xTaskCreatePinnedToCore(ui_task, "ui", 4096, NULL, 3, NULL, 0);
}
