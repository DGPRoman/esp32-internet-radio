#include <stdio.h>
#include <string.h>
#include "app.h"
#include "clock.h"
#include "audio_out.h"
#include "encoder.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "net.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "player.h"
#include "stations.h"
#include "theme.h"
#include "ui.h"

static const char *TAG = "app";

// Out-of-memory is the usual failure on this board: say how much was asked for.
static void alloc_failed(size_t size, uint32_t caps, const char *fn) {
    ESP_EARLY_LOGW(TAG, "alloc %u failed (caps 0x%lx) in %s, largest free %u", (unsigned)size, (unsigned long)caps,
                   fn, (unsigned)heap_caps_get_largest_free_block(caps));
}

static int cur_station;       // shown / selected
static bool paused;
static int play_station = -1;
static int64_t tune_at;       // browse: tune once the knob rests
static int64_t dirty_since;   // persist settings a few seconds after the last change
static char cur_url[STATION_URL_LEN];   // to find the selected station again after list edits

int app_station(void) { return cur_station; }
bool app_paused(void) { return paused; }
int app_playing_station(void) { return play_station; }

static int wrap(int idx) {
    int n = stations_count();
    return n ? (idx % n + n) % n : 0;
}

void app_select_station(int idx) {
    char name[STATION_NAME_LEN], url[STATION_URL_LEN];
    cur_station = wrap(idx);
    paused = false;
    tune_at = 0;
    play_station = cur_station;
    station_get(cur_station, name, sizeof name, url, sizeof url);
    strlcpy(cur_url, url, sizeof cur_url);
    ESP_LOGI(TAG, "STATION %d %s", cur_station, name);
    player_play(url);
    dirty_since = esp_timer_get_time();
}

static void save_settings(void) {
    nvs_handle_t h;
    if (nvs_open("radio", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_i32(h, "station", cur_station);
    nvs_commit(h);
    nvs_close(h);
    theme_save_brightness();
    ESP_LOGD(TAG, "settings saved");
}

void app_main(void) {
    heap_caps_register_failed_alloc_callback(alloc_failed);
    esp_err_t e = nvs_flash_init();
    if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }
    int32_t st = 0;
    nvs_handle_t h;
    if (nvs_open("radio", NVS_READONLY, &h) == ESP_OK) {
        nvs_get_i32(h, "station", &st);
        nvs_close(h);
    }
    stations_init();
    theme_init();
    audio_out_init();
    audio_out_set_volume(100);   // volume is the amplifier's physical knob; keep full resolution
    ui_start();
    theme_apply_brightness();
    encoder_start();
    player_start();
    net_start();
    cmds_start();

    cur_station = wrap(st);
    station_get(cur_station, NULL, 0, cur_url, sizeof cur_url);
    play_station = cur_station;
    bool started = false;   // first tune waits for the network (again after setup)
    bool in_setup = false, in_clock = false;
    uint32_t st_ver = stations_version();
    dirty_since = 0;

    for (;;) {
        input_event_t ev;
        if (encoder_next_event(&ev, 500)) {
            switch (ev.kind) {
            case INPUT_ROTATE:
                if (in_clock) {   // clock: the knob sets the screen brightness
                    int b = theme_adjust_brightness(ev.steps * 5);
                    dirty_since = esp_timer_get_time();
                    ESP_LOGI(TAG, "INPUT rotate %+ld -> brightness %d%%", (long)ev.steps, b);
                    break;
                }
                // Browse: show the next station at once, tune when the knob rests.
                cur_station = wrap(cur_station + ev.steps);
                station_get(cur_station, NULL, 0, cur_url, sizeof cur_url);
                if (!in_setup && !in_clock) tune_at = esp_timer_get_time() + 700000;
                ESP_LOGI(TAG, "INPUT rotate %+ld -> browse %d", (long)ev.steps, cur_station);
                break;
            case INPUT_CLICK:
                ESP_LOGI(TAG, "INPUT click -> %s", in_setup ? "close setup" : in_clock ? "close clock" : paused ? "play" : "pause");
                if (in_clock) clock_close();
                else if (in_setup) net_setup_close();
                else if (tune_at || paused) app_select_station(cur_station);
                else { paused = true; player_stop(); }
                break;
            case INPUT_RIGHT:
            case INPUT_LEFT:
                ESP_LOGI(TAG, "INPUT %s", ev.kind == INPUT_RIGHT ? "right" : "left");
                if (in_clock) clock_close();
                else if (in_setup) {
                    cur_station = wrap(cur_station + (ev.kind == INPUT_RIGHT ? 1 : -1));
                    station_get(cur_station, NULL, 0, cur_url, sizeof cur_url);
                }
                else app_select_station(cur_station + (ev.kind == INPUT_RIGHT ? 1 : -1));
                break;
            case INPUT_CLOCK:
                // Double click of the knob: clock and weather, or back to the radio.
                ESP_LOGI(TAG, "INPUT double click -> clock %s", in_clock ? "close" : "open");
                if (in_clock) clock_close();
                else if (!in_setup) clock_open();
                break;
            case INPUT_LONG:
                // Long press: open the Wi-Fi setup access point, or close it again.
                if (in_clock) clock_close();
                ESP_LOGI(TAG, "INPUT long-press -> setup %s", net_mode() == NET_SETUP ? "close" : "open");
                if (net_mode() == NET_SETUP) net_setup_close();
                else net_setup_open();
                break;
            }
        }
        // Clock mode: like setup, the stream stops; it tunes again on leaving.
        bool clk = clock_active();
        if (clk != in_clock) {
            in_clock = clk;
            tune_at = 0;
            if (clk) player_stop();
            else started = false;
            ESP_LOGI(TAG, "clock %s", clk ? "open, playback stopped" : "closed");
        }
        // Setup (Wi-Fi and stations from a phone): stop the stream, its buffers
        // are what the web server needs; tune again once setup closes.
        bool setup = net_mode() == NET_SETUP;
        if (setup != in_setup) {
            in_setup = setup;
            tune_at = 0;
            if (setup) player_stop();
            else started = false;
            ESP_LOGI(TAG, "setup %s", setup ? "open, playback stopped" : "closed");
        }
        if (stations_version() != st_ver) {   // edited: follow the selected station to its new place
            st_ver = stations_version();
            int found = -1;
            char url[STATION_URL_LEN];
            for (int i = 0; i < stations_count() && found < 0; i++)
                if (station_get(i, NULL, 0, url, sizeof url) && !strcmp(url, cur_url)) found = i;
            cur_station = wrap(found >= 0 ? found : cur_station);
            station_get(cur_station, NULL, 0, cur_url, sizeof cur_url);
            play_station = cur_station;
            dirty_since = esp_timer_get_time();
        }
        if (!started && !in_setup && !in_clock && net_wait_connected(0)) {
            started = true;
            if (!paused && player_state() != PLAYER_PLAYING) app_select_station(cur_station);
        }
        if (tune_at && esp_timer_get_time() > tune_at) app_select_station(cur_station);
        if (dirty_since && esp_timer_get_time() - dirty_since > 3000000) {
            save_settings();
            dirty_since = 0;
        }
    }
}
