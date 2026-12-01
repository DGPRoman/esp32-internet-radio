// Screen layout, landscape 240x135:
//   0..22    top bar: big "3/6", state, Wi-Fi bars
//   23..49   station name (bold)
//   50..112  track title, word-wrapped to 3 lines
//   118..134 stream format
// Clock mode has its own layout, see draw_clock.
// Redraws only the parts whose data changed; polled every 50 ms.
#include "ui.h"
#include <stdio.h>
#include <string.h>
#include "app.h"
#include "clock.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"
#include "lcd.h"
#include "net.h"
#include "player.h"
#include "stations.h"
#include "theme.h"

// Colors come from the theme (setup page, "Colors" tab).
#define BG theme(TH_BG)
#define C_NUM theme(TH_NUM)
#define C_NAME theme(TH_NAME)
#define C_TITLE theme(TH_TITLE)
#define C_STATE theme(TH_STATE)
#define C_DETAIL theme(TH_DETAIL)
#define C_BARS theme(TH_BARS)
#define C_BARS_OFF theme(TH_BARS_OFF)
#define C_CLOCK theme(TH_CLOCK)
#define C_COLON theme(TH_COLON)
#define C_TEMP theme(TH_TEMP)
#define C_COND theme(TH_COND)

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
    lcd_text(0, 0, nw, &font_num, num, C_NUM, BG, ALIGN_LEFT);
    lcd_fill(0, font_num.height, nw, TOP_H - font_num.height, BG);
    lcd_fill(nw, 0, 208 - nw, sy, BG);
    lcd_text(nw, sy, 208 - nw, &font_small, state, ps == PLAYER_PLAYING ? C_DETAIL : C_STATE, BG, ALIGN_LEFT);
    lcd_fill(208, 0, 32, TOP_H, BG);
    for (int i = 0; i < 4; i++) {
        int h = 4 + i * 3;
        lcd_fill(214 + i * 6, font_num.ascent - h, 4, h, i < bars ? C_BARS : C_BARS_OFF);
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
        lcd_text(0, y0 + ln * font_text.height, w, &font_text, buf, C_TITLE, BG, ALIGN_LEFT);
    }
}

// Setup AP instructions in the title + format area.
static void draw_setup(void) {
    char l[64];
    if (net_setup_ip()[0]) {   // on the home network: phone on the same Wi-Fi
        lcd_text(0, 50, LCD_W, &font_text, "On a phone on this Wi-Fi:", C_TITLE, BG, ALIGN_LEFT);
        snprintf(l, sizeof l, "%s", net_setup_ip());
        lcd_text(0, 50 + font_text.height, LCD_W, &font_text, l, C_NAME, BG, ALIGN_LEFT);
        lcd_text(0, 50 + 2 * font_text.height, LCD_W, &font_text, "Press the knob when done", C_DETAIL, BG, ALIGN_LEFT);
        lcd_text(0, 118, LCD_W, &font_small, "stations and Wi-Fi, playback paused", C_DETAIL, BG, ALIGN_LEFT);
        return;
    }
    snprintf(l, sizeof l, "Wi-Fi: %s", net_setup_ssid());
    lcd_text(0, 50, LCD_W, &font_text, l, C_TITLE, BG, ALIGN_LEFT);
    snprintf(l, sizeof l, "Password: %s", net_setup_pass());
    lcd_text(0, 50 + font_text.height, LCD_W, &font_text, l, C_NAME, BG, ALIGN_LEFT);
    lcd_text(0, 50 + 2 * font_text.height, LCD_W, &font_text, "Open 192.168.4.1", C_TITLE, BG, ALIGN_LEFT);
    lcd_text(0, 118, LCD_W, &font_small, net_status_text(), C_DETAIL, BG, ALIGN_LEFT);
}

// Clock mode, 240x135: time (cropped bold font, blinking colon), date, then the
// weather. Each part is redrawn only when its text changes.
#define CK_Y 2          // time
#define CK_DATE_Y 58
#define CK_WX_Y 84      // temperature + condition
#define CK_LINE_Y 116   // high / low / wind

static void draw_clock(bool full) {
    static int last_min, last_colon, last_day, shown_b = -1;
    static uint32_t last_ver;
    char s[48];
    struct tm t;
    bool ok = clock_now(&t);
    if (full) {
        lcd_fill(0, 0, LCD_W, LCD_H, BG);
        last_min = last_colon = last_day = shown_b = -2;
        last_ver = ~clock_version();
    }
    int wd = lcd_text_width(&font_clock, "00", -1), wc = lcd_text_width(&font_clock, ":", -1);
    int x0 = (LCD_W - 2 * wd - wc) / 2;
    int min = ok ? t.tm_hour * 60 + t.tm_min : -1;
    if (min != last_min) {
        snprintf(s, sizeof s, ok ? "%02d" : "--", t.tm_hour);
        lcd_text(x0, CK_Y, wd, &font_clock, s, C_CLOCK, BG, ALIGN_LEFT);
        snprintf(s, sizeof s, ok ? "%02d" : "--", t.tm_min);
        lcd_text(x0 + wd + wc, CK_Y, wd, &font_clock, s, C_CLOCK, BG, ALIGN_LEFT);
        last_min = min;
    }
    int colon = !ok || (t.tm_sec & 1);
    if (colon != last_colon) {
        lcd_text(x0 + wd, CK_Y, wc, &font_clock, colon ? ":" : " ", C_COLON, BG, ALIGN_LEFT);
        last_colon = colon;
    }
    // Turning the knob here sets the brightness: show it in the date line for a moment.
    int64_t adj = theme_brightness_changed_at();
    bool show_b = adj && esp_timer_get_time() - adj < 1500000;
    if (show_b) {
        if (theme_brightness() != shown_b) {
            shown_b = theme_brightness();
            snprintf(s, sizeof s, "Brightness %d%%", shown_b);
            lcd_text(0, CK_DATE_Y, LCD_W, &font_text, s, C_STATE, BG, ALIGN_CENTER);
        }
        last_day = -2;   // date comes back once this times out
    } else shown_b = -1;
    int day = ok ? t.tm_yday + 1000 * t.tm_year : -1;
    if (!show_b && day != last_day) {
        if (ok) {
            char wd3[8], mon[8];
            strftime(wd3, sizeof wd3, "%a", &t);
            strftime(mon, sizeof mon, "%b", &t);
            snprintf(s, sizeof s, "%s, %d %s", wd3, t.tm_mday, mon);
        } else strlcpy(s, "Waiting for the network…", sizeof s);
        lcd_text(0, CK_DATE_Y, LCD_W, &font_text, s, C_DETAIL, BG, ALIGN_CENTER);
        last_day = day;
    }
    if (clock_version() == last_ver) return;
    last_ver = clock_version();
    weather_t w;
    char place[41];
    lcd_fill(0, CK_WX_Y, LCD_W, LCD_H - CK_WX_Y, BG);
    if (!clock_location_get(NULL, NULL, place, sizeof place)) {
        lcd_text(0, CK_WX_Y, LCD_W, &font_text, "No location set", C_STATE, BG, ALIGN_CENTER);
        lcd_text(0, CK_LINE_Y, LCD_W, &font_small, "Hold the knob, then Location", C_DETAIL, BG, ALIGN_CENTER);
    } else if (!clock_weather(&w)) {
        const char *st = clock_status();
        lcd_text(0, CK_WX_Y, LCD_W, &font_text, st[0] ? st : "Loading weather…", st[0] ? C_STATE : C_DETAIL, BG, ALIGN_CENTER);
        lcd_text(0, CK_LINE_Y, LCD_W, &font_small, place, C_DETAIL, BG, ALIGN_CENTER);
    } else {
        snprintf(s, sizeof s, "%d°C", w.temp);
        int tw = lcd_text_width(&font_big, s, -1);
        const char *cond = clock_condition(w.code);
        int cw = lcd_text_width(&font_text, cond, -1);
        int x = (LCD_W - tw - 10 - cw) / 2;
        if (x < 0) x = 0;
        lcd_text(x, CK_WX_Y, tw, &font_big, s, C_TEMP, BG, ALIGN_LEFT);
        lcd_text(x + tw + 10, CK_WX_Y + 4, LCD_W - x - tw - 10, &font_text, cond, C_COND, BG, ALIGN_LEFT);
        snprintf(s, sizeof s, "%d° / %d°   wind %d km/h", w.hi, w.lo, w.wind);
        lcd_text(0, CK_LINE_Y, LCD_W, &font_small, s, C_DETAIL, BG, ALIGN_CENTER);
    }
}

static void draw_format(void) {
    char f[48];
    player_format(f, sizeof f);
    lcd_text(0, 118, LCD_W, &font_small, f, C_DETAIL, BG, ALIGN_LEFT);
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
    bool was_clock = false;
    for (;;) {
        bool f = force;
        force = false;
        if (clock_active()) {
            draw_clock(f || !was_clock);
            was_clock = true;
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        if (was_clock) { was_clock = false; force = true; continue; }   // back to the radio: redraw it all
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
                lcd_text(0, TOP_H, LCD_W, &font_big, name, C_NAME, BG, ALIGN_LEFT);
                last_idx = idx;
            }
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        // Station: the configured name; the stream's own icy-name is shown under it
        // only while no track title is known.
        if (f || idx != last_idx) {
            lcd_text(0, TOP_H, LCD_W, &font_big, name, C_NAME, BG, ALIGN_LEFT);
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
