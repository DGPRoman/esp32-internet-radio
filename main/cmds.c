// UART console for live debugging (also driven by the host-side serial bridge).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "app.h"
#include "audio_out.h"
#include "encoder.h"
#include "esp_console.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "net.h"
#include "clock.h"
#include "player.h"
#include "stations.h"
#include "lcd.h"
#include "ui.h"

static int c_wifi(int argc, char **argv) {
    if (argc == 1 || !strcmp(argv[1], "list")) {
        char s[NET_MAX_SAVED][33];
        int n = net_saved(s, NET_MAX_SAVED);
        for (int i = 0; i < n; i++) printf("%d %s\n", i, s[i]);
        printf("mode=%d status=%s\n", net_mode(), net_status_text());
        return 0;
    }
    if (!strcmp(argv[1], "setup")) { net_setup_open(); return 0; }
    if (!strcmp(argv[1], "close")) { net_setup_close(); return 0; }
    if (!strcmp(argv[1], "scan")) {
        static net_scan_t f[NET_MAX_SCAN];
        int n = net_scan(f, NET_MAX_SCAN);
        for (int i = 0; i < n; i++) printf("%4d %c%c %s\n", f[i].rssi, f[i].secure ? '*' : ' ', f[i].saved ? 'S' : ' ', f[i].ssid);
        return 0;
    }
    if (!strcmp(argv[1], "forget") && argc > 2) { net_forget(argv[2]); return 0; }
    net_connect_new(argv[1], argc > 2 ? argv[2] : "");
    return 0;
}
static int c_clock(int argc, char **argv) {
    if (net_mode() == NET_SETUP) return 0;
    if (clock_active()) clock_close(); else clock_open();
    return 0;
}
static int c_loc(int argc, char **argv) {
    double lat, lon;
    char name[41];
    if (argc >= 3) {
        printf(clock_location_set(atof(argv[1]), atof(argv[2]), argc > 3 ? argv[3] : "") ? "ok\n" : "out of range\n");
    } else {
        struct tm t;
        if (clock_location_get(&lat, &lon, name, sizeof name)) printf("%.4f %.4f %s\n", lat, lon, name);
        else printf("not set\n");
        if (clock_now(&t)) printf("%04d-%02d-%02d %02d:%02d:%02d\n", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec);
        else printf("time not synced\n");
    }
    return 0;
}
static int c_play(int argc, char **argv) {
    if (argc < 2) app_select_station(app_station());
    else if (!strncmp(argv[1], "http", 4)) player_play(argv[1]);
    else app_select_station(atoi(argv[1]));
    return 0;
}
static int c_stop(int argc, char **argv) { player_stop(); return 0; }
static int c_vol(int argc, char **argv) {
    if (argc > 1) audio_out_set_volume(atoi(argv[1]));
    printf("vol=%d\n", audio_out_get_volume());
    return 0;
}
static int c_list(int argc, char **argv) {
    char name[STATION_NAME_LEN], url[STATION_URL_LEN];
    for (int i = 0; i < stations_count(); i++) {
        station_get(i, name, sizeof name, url, sizeof url);
        printf("%c%d %s  %s\n", i == app_station() ? '*' : ' ', i, name, url);
    }
    return 0;
}
static int c_stat(int argc, char **argv) {
    if (argc > 1) player_set_stats_period(atoi(argv[1]));
    player_print_stats();
    printf("title: %s\nrssi: %d\nenc raw: %ld\n", player_title(), net_rssi(), (long)encoder_raw_count());
    return 0;
}
static int c_tone(int argc, char **argv) {
    player_stop();
    vTaskDelay(pdMS_TO_TICKS(200));
    int hz = argc > 1 ? atoi(argv[1]) : 440, ms = argc > 2 ? atoi(argv[2]) : 2000;
    printf("tone %d Hz %d ms\n", hz, ms);
    audio_out_tone(hz, ms);
    return 0;
}
static int c_i2spins(int argc, char **argv) {
    if (argc < 4) { printf("usage: i2spins <bck> <ws> <dout>\n"); return 1; }
    audio_out_set_pins(atoi(argv[1]), atoi(argv[2]), atoi(argv[3]));
    return 0;
}
static int c_log(int argc, char **argv) {
    if (argc < 3) { printf("usage: log <tag|*> <none|error|warn|info|debug|verbose>\n"); return 1; }
    const char *lv[] = {"none", "error", "warn", "info", "debug", "verbose"};
    for (int i = 0; i < 6; i++)
        if (!strcmp(argv[2], lv[i])) { esp_log_level_set(argv[1], (esp_log_level_t)i); return 0; }
    return 1;
}
static int c_tasks(int argc, char **argv) {
    static char buf[1024];
#if CONFIG_FREERTOS_USE_STATS_FORMATTING_FUNCTIONS
    vTaskList(buf);
    printf("name          state prio stack num core\n%s", buf);
#else
    (void)buf;
    printf("enable CONFIG_FREERTOS_USE_TRACE_FACILITY + STATS_FORMATTING\n");
#endif
    return 0;
}
static int c_lcd(int argc, char **argv) {
    if (argc == 2) { lcd_backlight(atoi(argv[1])); return 0; }
    if (argc < 6) { printf("usage: lcd <swap> <mirror_x> <mirror_y> <gap_x> <gap_y> | lcd <backlight%%>\n"); return 1; }
    lcd_set_orientation(atoi(argv[1]), atoi(argv[2]), atoi(argv[3]), atoi(argv[4]), atoi(argv[5]));
    ui_redraw();
    return 0;
}
static int c_reboot(int argc, char **argv) { esp_restart(); return 0; }

void cmds_start(void) {
    esp_console_repl_t *repl;
    esp_console_repl_config_t rc = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    rc.prompt = "radio>";
    rc.task_core_id = 0;
    esp_console_dev_uart_config_t uc = ESP_CONSOLE_DEV_UART_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_console_new_repl_uart(&uc, &rc, &repl));
    const esp_console_cmd_t cmds[] = {
        {.command = "wifi", .help = "wifi [list|scan|setup|close|forget <ssid>|<ssid> <password>]", .func = c_wifi},
        {.command = "clock", .help = "toggle clock and weather mode", .func = c_clock},
        {.command = "loc", .help = "loc [lat lon [name]]: weather location", .func = c_loc},
        {.command = "play", .help = "play [index|url]", .func = c_play},
        {.command = "stop", .help = "stop playback", .func = c_stop},
        {.command = "vol", .help = "vol [0-100]", .func = c_vol},
        {.command = "list", .help = "list stations", .func = c_list},
        {.command = "stat", .help = "stat [period_s]: pipeline stats, 0 disables periodic", .func = c_stat},
        {.command = "tone", .help = "tone [hz] [ms]: sine to I2S", .func = c_tone},
        {.command = "i2spins", .help = "i2spins <bck> <ws> <dout>", .func = c_i2spins},
        {.command = "log", .help = "log <tag|*> <level>", .func = c_log},
        {.command = "tasks", .help = "FreeRTOS task list", .func = c_tasks},
        {.command = "lcd", .help = "lcd <swap> <mx> <my> <gx> <gy> | lcd <backlight%>", .func = c_lcd},
        {.command = "reboot", .help = "restart", .func = c_reboot},
    };
    for (size_t i = 0; i < sizeof cmds / sizeof cmds[0]; i++) ESP_ERROR_CHECK(esp_console_cmd_register(&cmds[i]));
    esp_console_register_help_command();
    ESP_ERROR_CHECK(esp_console_start_repl(repl));
}
