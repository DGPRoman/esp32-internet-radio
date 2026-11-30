#include <stdio.h>
#include "app.h"
#include "audio_out.h"
#include "encoder.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "net.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "player.h"
#include "ui.h"

static const char *TAG = "app";

// Out-of-memory is the usual failure on this board: say how much was asked for.
static void alloc_failed(size_t size, uint32_t caps, const char *fn) {
    ESP_EARLY_LOGW(TAG, "alloc %u failed (caps 0x%lx) in %s, largest free %u", (unsigned)size, (unsigned long)caps,
                   fn, (unsigned)heap_caps_get_largest_free_block(caps));
}

// Carried over from the old firmware station list (Skovoroda and New Age Music
// were dead on 2026-11-30 and dropped).
const station_t stations[] = {
    {"ROKS", "http://online.radioroks.ua/RadioROKS"},
    {"Hromadske", "http://5.9.8.20:8000/stream"},
    {"Radio z Kryjivky", "http://stream.mjoy.ua:8000/radio-z-kryjivky"},
    {"Urban Space", "http://stream.urbanspaceradio.com:8000/urban-space-radio"},
    {"1Live", "http://wdr-1live-live.icecast.wdr.de/wdr/1live/live/mp3/128/stream.mp3"},
    {"Metal", "http://curiosity.shoutca.st:9073/stream"},
};
const int station_count = sizeof stations / sizeof stations[0];

static int cur_station;       // shown / selected
static bool paused;
static int play_station = -1;
static int64_t tune_at;       // browse: tune once the knob rests
static int64_t dirty_since;   // persist settings a few seconds after the last change

int app_station(void) { return cur_station; }
bool app_paused(void) { return paused; }
int app_playing_station(void) { return play_station; }

void app_select_station(int idx) {
    cur_station = (idx % station_count + station_count) % station_count;
    paused = false;
    tune_at = 0;
    play_station = cur_station;
    ESP_LOGI(TAG, "STATION %d %s", cur_station, stations[cur_station].name);
    player_play(stations[cur_station].url);
    dirty_since = esp_timer_get_time();
}

static void save_settings(void) {
    nvs_handle_t h;
    if (nvs_open("radio", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_i32(h, "station", cur_station);
    nvs_commit(h);
    nvs_close(h);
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
    audio_out_init();
    audio_out_set_volume(100);   // volume is the amplifier's physical knob; keep full resolution
    ui_start();
    encoder_start();
    player_start();
    net_start();
    cmds_start();

    cur_station = st % station_count;
    play_station = cur_station;
    bool started = false;   // first tune waits for the network
    dirty_since = 0;

    for (;;) {
        input_event_t ev;
        if (encoder_next_event(&ev, 500)) {
            switch (ev.kind) {
            case INPUT_ROTATE:
                // Browse: show the next station at once, tune when the knob rests.
                cur_station = ((cur_station + ev.steps) % station_count + station_count) % station_count;
                tune_at = esp_timer_get_time() + 700000;
                ESP_LOGI(TAG, "INPUT rotate %+ld -> browse %d %s", (long)ev.steps, cur_station, stations[cur_station].name);
                break;
            case INPUT_CLICK:
                ESP_LOGI(TAG, "INPUT click -> %s", paused ? "play" : "pause");
                if (tune_at || paused) app_select_station(cur_station);
                else { paused = true; player_stop(); }
                break;
            case INPUT_RIGHT:
                ESP_LOGI(TAG, "INPUT right");
                app_select_station(cur_station + 1);
                break;
            case INPUT_LEFT:
                ESP_LOGI(TAG, "INPUT left");
                app_select_station(cur_station - 1);
                break;
            case INPUT_LONG:
                // Long press: open the Wi-Fi setup access point, or close it again.
                ESP_LOGI(TAG, "INPUT long-press -> wifi setup %s", net_mode() == NET_SETUP ? "close" : "open");
                if (net_mode() == NET_SETUP) net_setup_close();
                else net_setup_open();
                break;
            }
        }
        if (!started && net_wait_connected(0)) {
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
