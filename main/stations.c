// Stations in the "stations" NVS partition: key "n" = count, keys "0".."39" =
// "name\turl". A separate partition keeps list edits (and NVS garbage
// collection) away from the Wi-Fi credentials in the main one.
#include "stations.h"
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "stations";
#define PART "stations"
#define NS "st"
#define REC_LEN (STATION_NAME_LEN + STATION_URL_LEN + 1)

// First-boot list, carried over from the old firmware (Skovoroda and New Age
// Music were dead on 2026-11-30 and dropped).
static const char *const defaults[][2] = {
    {"ROKS", "http://online.radioroks.ua/RadioROKS"},
    {"Hromadske", "http://5.9.8.20:8000/stream"},
    {"Radio z Kryjivky", "http://stream.mjoy.ua:8000/radio-z-kryjivky"},
    {"Urban Space", "http://stream.urbanspaceradio.com:8000/urban-space-radio"},
    {"1Live", "http://wdr-1live-live.icecast.wdr.de/wdr/1live/live/mp3/128/stream.mp3"},
    {"Metal", "http://curiosity.shoutca.st:9073/stream"},
};

static SemaphoreHandle_t lock;
static int count;
static volatile uint32_t version;

static void key(char *k, int i) { snprintf(k, 4, "%d", i); }

static bool rec_read(nvs_handle_t h, int i, char *rec) {
    char k[4];
    key(k, i);
    size_t len = REC_LEN;
    return nvs_get_str(h, k, rec, &len) == ESP_OK;
}

static bool rec_write(nvs_handle_t h, int i, const char *rec) {
    char k[4];
    key(k, i);
    return nvs_set_str(h, k, rec) == ESP_OK;
}

static bool finish(nvs_handle_t h, int n) {
    bool ok = nvs_set_i32(h, "n", n) == ESP_OK && nvs_commit(h) == ESP_OK;
    nvs_close(h);
    if (ok) { count = n; version++; }
    return ok;
}

void stations_init(void) {
    lock = xSemaphoreCreateMutex();
    esp_err_t e = nvs_flash_init_partition(PART);
    if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase_partition(PART);
        e = nvs_flash_init_partition(PART);
    }
    if (e != ESP_OK) ESP_LOGE(TAG, "partition: %s", esp_err_to_name(e));
    nvs_handle_t h;
    if (nvs_open_from_partition(PART, NS, NVS_READWRITE, &h) != ESP_OK) return;
    int32_t n = 0;
    if (nvs_get_i32(h, "n", &n) == ESP_OK && n > 0) {
        count = n;
        nvs_close(h);
    } else {
        char rec[REC_LEN];
        int nd = sizeof defaults / sizeof defaults[0];
        for (int i = 0; i < nd; i++) {
            snprintf(rec, sizeof rec, "%s\t%s", defaults[i][0], defaults[i][1]);
            rec_write(h, i, rec);
        }
        finish(h, nd);
        ESP_LOGI(TAG, "seeded %d default stations", nd);
    }
    ESP_LOGI(TAG, "%d stations", count);
}

int stations_count(void) { return count; }
uint32_t stations_version(void) { return version; }

bool station_get(int i, char *name, size_t nlen, char *url, size_t ulen) {
    char rec[REC_LEN];
    bool ok = false;
    if (name && nlen) name[0] = 0;
    if (url && ulen) url[0] = 0;
    xSemaphoreTake(lock, portMAX_DELAY);
    nvs_handle_t h;
    if (i >= 0 && i < count && nvs_open_from_partition(PART, NS, NVS_READONLY, &h) == ESP_OK) {
        ok = rec_read(h, i, rec);
        nvs_close(h);
    }
    xSemaphoreGive(lock);
    if (!ok) return false;
    char *tab = strchr(rec, '\t');
    if (!tab) return false;
    *tab = 0;
    if (name) strlcpy(name, rec, nlen);
    if (url) strlcpy(url, tab + 1, ulen);
    return true;
}

static bool valid(const char *name, const char *url) {
    if (!name[0] || strlen(name) >= STATION_NAME_LEN || strlen(url) >= STATION_URL_LEN) return false;
    if (strncmp(url, "http://", 7) && strncmp(url, "https://", 8)) return false;
    for (const char *p = name; *p; p++) if (*p == '\t' || *p == '\n' || *p == '\r') return false;
    for (const char *p = url; *p; p++) if ((unsigned char)*p <= ' ') return false;
    return true;
}

bool station_add(const char *name, const char *url) {
    if (!valid(name, url)) return false;
    char rec[REC_LEN];
    snprintf(rec, sizeof rec, "%s\t%s", name, url);
    bool ok = false;
    xSemaphoreTake(lock, portMAX_DELAY);
    nvs_handle_t h;
    if (count < STATION_MAX && nvs_open_from_partition(PART, NS, NVS_READWRITE, &h) == ESP_OK)
        ok = rec_write(h, count, rec) ? finish(h, count + 1) : (nvs_close(h), false);
    xSemaphoreGive(lock);
    if (ok) ESP_LOGI(TAG, "added '%s'", name);
    return ok;
}

bool station_delete(int i) {
    char rec[REC_LEN];
    bool ok = false;
    xSemaphoreTake(lock, portMAX_DELAY);
    nvs_handle_t h;
    if (i >= 0 && i < count && count > 1 && nvs_open_from_partition(PART, NS, NVS_READWRITE, &h) == ESP_OK) {
        ok = true;
        for (int j = i; j < count - 1 && ok; j++) ok = rec_read(h, j + 1, rec) && rec_write(h, j, rec);
        if (ok) {
            char k[4];
            key(k, count - 1);
            nvs_erase_key(h, k);
            ok = finish(h, count - 1);
        } else nvs_close(h);
    }
    xSemaphoreGive(lock);
    if (ok) ESP_LOGI(TAG, "deleted #%d", i);
    return ok;
}

bool station_move(int i, int dir) {
    int j = i + dir;
    char a[REC_LEN], b[REC_LEN];
    bool ok = false;
    xSemaphoreTake(lock, portMAX_DELAY);
    nvs_handle_t h;
    if (i >= 0 && i < count && j >= 0 && j < count && nvs_open_from_partition(PART, NS, NVS_READWRITE, &h) == ESP_OK) {
        ok = rec_read(h, i, a) && rec_read(h, j, b) && rec_write(h, i, b) && rec_write(h, j, a);
        if (ok) ok = finish(h, count);
        else nvs_close(h);
    }
    xSemaphoreGive(lock);
    return ok;
}
