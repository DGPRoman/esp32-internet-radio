#include "clock.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_sntp.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "net.h"
#include "nvs.h"

static const char *TAG = "clock";
#define REFRESH_MS 600000   // weather every 10 minutes while the mode is open
#define RETRY_MS 30000

static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool active;
static TaskHandle_t task;
static weather_t wx;
static volatile uint32_t version;
static volatile int wstate;   // index into states[]
static volatile bool loc_changed;
static const char *const states[] = {"", "no Wi-Fi", "weather failed"};

bool clock_active(void) { return active; }
uint32_t clock_version(void) { return version; }
const char *clock_status(void) { return states[wstate]; }

bool clock_now(struct tm *tm) {
    time_t t = time(NULL);
    if (t < 1700000000) return false;   // never synced
    localtime_r(&t, tm);
    return true;
}

bool clock_weather(weather_t *w) {
    taskENTER_CRITICAL(&mux);
    *w = wx;
    taskEXIT_CRITICAL(&mux);
    return w->valid;
}

const char *clock_condition(int c) {
    switch (c) {
    case 0: return "Clear";
    case 1: return "Mostly clear";
    case 2: return "Partly cloudy";
    case 3: return "Overcast";
    case 45: case 48: return "Fog";
    case 51: case 53: case 55: return "Drizzle";
    case 56: case 57: return "Freezing drizzle";
    case 61: case 63: case 65: return "Rain";
    case 66: case 67: return "Freezing rain";
    case 71: case 73: case 75: return "Snow";
    case 77: return "Snow grains";
    case 80: case 81: case 82: return "Showers";
    case 85: case 86: return "Snow showers";
    case 95: return "Thunderstorm";
    case 96: case 99: return "Thunderstorm, hail";
    }
    return "";
}

// ---- location and time zone, kept in the "radio" NVS namespace ---------------------

bool clock_location_get(double *lat, double *lon, char *name, size_t nlen) {
    nvs_handle_t h;
    char a[16], b[16];
    size_t la = sizeof a, lb = sizeof b;
    if (name && nlen) name[0] = 0;
    if (nvs_open("radio", NVS_READONLY, &h) != ESP_OK) return false;
    bool ok = nvs_get_str(h, "lat", a, &la) == ESP_OK && nvs_get_str(h, "lon", b, &lb) == ESP_OK;
    if (ok && name && nlen) {
        size_t ln = nlen;
        if (nvs_get_str(h, "place", name, &ln) != ESP_OK) name[0] = 0;
    }
    nvs_close(h);
    if (ok && lat) *lat = atof(a);
    if (ok && lon) *lon = atof(b);
    return ok;
}

bool clock_location_set(double lat, double lon, const char *name) {
    if (!(lat >= -90 && lat <= 90 && lon >= -180 && lon <= 180)) return false;
    nvs_handle_t h;
    char a[16], b[16];
    snprintf(a, sizeof a, "%.4f", lat);
    snprintf(b, sizeof b, "%.4f", lon);
    if (nvs_open("radio", NVS_READWRITE, &h) != ESP_OK) return false;
    bool ok = nvs_set_str(h, "lat", a) == ESP_OK && nvs_set_str(h, "lon", b) == ESP_OK &&
              nvs_set_str(h, "place", name ? name : "") == ESP_OK && nvs_commit(h) == ESP_OK;
    nvs_close(h);
    if (!ok) return false;
    ESP_LOGI(TAG, "location %s, %s '%s'", a, b, name ? name : "");
    taskENTER_CRITICAL(&mux);
    wx.valid = false;   // the old place's weather would mislead
    taskEXIT_CRITICAL(&mux);
    loc_changed = true;
    version++;
    if (task) xTaskNotifyGive(task);
    return true;
}

// POSIX TZ strings count east of Greenwich as negative: UTC+2 is "UTC-2:00".
static void apply_utc_offset(int off) {
    int neg = -off;
    char tz[24];
    snprintf(tz, sizeof tz, "UTC%s%d:%02d", neg < 0 ? "-" : "", abs(neg) / 3600, abs(neg) % 3600 / 60);
    setenv("TZ", tz, 1);
    tzset();
}

static void load_utc_offset(void) {
    nvs_handle_t h;
    int32_t off = 0;
    if (nvs_open("radio", NVS_READONLY, &h) == ESP_OK) {
        nvs_get_i32(h, "utc", &off);
        nvs_close(h);
    }
    apply_utc_offset(off);
}

static void store_utc_offset(int off) {
    static int stored = -1000000;   // skip flash writes when nothing changed
    if (off == stored) return;
    nvs_handle_t h;
    if (nvs_open("radio", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_i32(h, "utc", off);
    nvs_commit(h);
    nvs_close(h);
    stored = off;
}

// ---- weather ----------------------------------------------------------------------------

static bool num_in(const char *s, const char *key, double *v) {
    const char *p = s ? strstr(s, key) : NULL;
    if (!p) return false;
    p += strlen(key);
    char *e;
    *v = strtod(p, &e);
    return e != p;
}

static bool parse(const char *b) {
    double t, code, wind = 0, hi, lo, utc;
    const char *cur = strstr(b, "\"current\":{"), *day = strstr(b, "\"daily\":{");
    if (!num_in(cur, "\"temperature_2m\":", &t) || !num_in(cur, "\"weather_code\":", &code)) return false;
    num_in(cur, "\"wind_speed_10m\":", &wind);
    if (!num_in(day, "\"temperature_2m_max\":[", &hi)) hi = t;
    if (!num_in(day, "\"temperature_2m_min\":[", &lo)) lo = t;
    if (num_in(b, "\"utc_offset_seconds\":", &utc)) {
        apply_utc_offset((int)utc);
        store_utc_offset((int)utc);
    }
    weather_t w = {.valid = true, .temp = (int)lround(t), .hi = (int)lround(hi), .lo = (int)lround(lo),
                   .wind = (int)lround(wind), .code = (int)code};
    taskENTER_CRITICAL(&mux);
    wx = w;
    taskEXIT_CRITICAL(&mux);
    ESP_LOGI(TAG, "weather %d C (%d..%d), wind %d, code %d", w.temp, w.lo, w.hi, w.wind, w.code);
    return true;
}

static bool fetch(void) {
    double lat, lon;
    if (!clock_location_get(&lat, &lon, NULL, 0)) return false;
    char url[256];
    snprintf(url, sizeof url,
             "http://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f"
             "&current=temperature_2m,weather_code,wind_speed_10m"
             "&daily=temperature_2m_max,temperature_2m_min&forecast_days=1&timezone=auto", lat, lon);
    esp_http_client_config_t cfg = {.url = url, .timeout_ms = 8000, .buffer_size = 1024};
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    char *buf = malloc(1536);
    bool ok = false;
    if (c && buf && esp_http_client_open(c, 0) == ESP_OK) {
        int got = 0, n;
        if (esp_http_client_fetch_headers(c) >= 0 && esp_http_client_get_status_code(c) == 200) {
            while (got < 1535 && (n = esp_http_client_read(c, buf + got, 1535 - got)) > 0) got += n;
            buf[got] = 0;
            ok = parse(buf);
        }
        esp_http_client_close(c);
    }
    if (!ok) ESP_LOGW(TAG, "weather fetch failed");
    free(buf);
    if (c) esp_http_client_cleanup(c);
    return ok;
}

static void clock_task(void *arg) {
    int64_t next = 0;
    for (;;) {
        if (!active) {
            if (esp_sntp_enabled()) esp_sntp_stop();
            taskENTER_CRITICAL(&mux);
            bool quit = !active;
            if (quit) task = NULL;
            taskEXIT_CRITICAL(&mux);
            if (quit) vTaskDelete(NULL);
        } else if (net_wait_connected(0)) {
            if (!esp_sntp_enabled()) {
                esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
                esp_sntp_setservername(0, "pool.ntp.org");
                esp_sntp_init();
            }
            int64_t now = esp_timer_get_time() / 1000;
            if (loc_changed) { loc_changed = false; next = 0; }
            if (now >= next && clock_location_get(NULL, NULL, NULL, 0)) {
                bool ok = fetch();
                next = now + (ok ? REFRESH_MS : RETRY_MS);
                wstate = ok ? 0 : 2;
                version++;
            }
        } else if (wstate != 1) {
            wstate = 1;
            version++;
        }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
    }
}

void clock_open(void) {
    taskENTER_CRITICAL(&mux);
    active = true;
    bool create = !task;
    taskEXIT_CRITICAL(&mux);
    load_utc_offset();
    wstate = 0;
    version++;
    ESP_LOGI(TAG, "open");
    if (create) xTaskCreate(clock_task, "clock", 6144, NULL, 2, &task);
}

void clock_close(void) {
    active = false;
    version++;
    ESP_LOGI(TAG, "close");
    if (task) xTaskNotifyGive(task);
}
