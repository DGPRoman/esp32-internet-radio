// Wi-Fi: up to NET_MAX_SAVED remembered networks in NVS, most recently used first.
// A task scans, joins the strongest remembered network in range, and when none
// works opens a WPA2 setup access point with a web form (portal.c). While the
// setup AP is idle it keeps looking for remembered networks in the background.
// Setup opened by hand while connected runs the same pages on the home network
// instead (no AP), so a phone on that Wi-Fi opens the radio's address.
#include "net.h"
#include <stdio.h>
#include <string.h>
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "portal.h"

static const char *TAG = "net";

#define CONNECTED  BIT0
#define FAILED     BIT1
#define REQ_NEW    BIT2
#define REQ_SETUP  BIT3
#define REQ_CLOSE  BIT4

typedef struct { char ssid[33]; char pass[65]; } saved_t;

static EventGroupHandle_t eg;
static SemaphoreHandle_t lock;       // guards saved[], pending, status
static SemaphoreHandle_t scan_lock;
static saved_t saved[NET_MAX_SAVED];
static int n_saved;
static saved_t pending;              // network to try from console / setup page
static volatile net_mode_t mode = NET_CONNECTING;
static char ap_ssid[] = "Radio-Setup";
static char ap_pass[9];
static char status[64];
static bool ap_on;
static bool portal_on;
static char sta_ip[16];

net_mode_t net_mode(void) { return mode; }
const char *net_setup_ssid(void) { return ap_ssid; }
const char *net_setup_pass(void) { return ap_pass; }
const char *net_status_text(void) { return status; }
const char *net_setup_ip(void) { return ap_on ? "" : sta_ip; }

static void set_status(const char *fmt, const char *arg) {
    xSemaphoreTake(lock, portMAX_DELAY);
    snprintf(status, sizeof status, fmt, arg);
    xSemaphoreGive(lock);
}

// ---- saved list --------------------------------------------------------------

static void save_list(void) {
    nvs_handle_t h;
    if (nvs_open("net", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, "saved", saved, sizeof(saved_t) * n_saved);
    nvs_erase_key(h, "ssid");   // pre-list format
    nvs_erase_key(h, "pass");
    nvs_commit(h);
    nvs_close(h);
}

static void load_list(void) {
    nvs_handle_t h;
    if (nvs_open("net", NVS_READONLY, &h) != ESP_OK) return;
    size_t len = sizeof saved;
    if (nvs_get_blob(h, "saved", saved, &len) == ESP_OK) {
        n_saved = len / sizeof(saved_t);
    } else {   // migrate the single network the first firmware stored
        size_t ls = sizeof saved[0].ssid, lp = sizeof saved[0].pass;
        if (nvs_get_str(h, "ssid", saved[0].ssid, &ls) == ESP_OK &&
            nvs_get_str(h, "pass", saved[0].pass, &lp) == ESP_OK) n_saved = 1;
    }
    nvs_close(h);
}

// Put a network first (adding it, dropping the oldest when full).
static void remember(const char *ssid, const char *pass) {
    xSemaphoreTake(lock, portMAX_DELAY);
    saved_t s = {0};
    strlcpy(s.ssid, ssid, sizeof s.ssid);
    strlcpy(s.pass, pass, sizeof s.pass);
    int i;
    for (i = 0; i < n_saved; i++)
        if (!strcmp(saved[i].ssid, ssid)) break;
    if (i == n_saved && n_saved < NET_MAX_SAVED) n_saved++;
    if (i >= n_saved) i = n_saved - 1;
    bool changed = i != 0 || strcmp(saved[0].pass, pass);
    memmove(&saved[1], &saved[0], sizeof(saved_t) * i);
    saved[0] = s;
    if (changed) save_list();
    xSemaphoreGive(lock);
}

int net_saved(char ssids[][33], int max) {
    xSemaphoreTake(lock, portMAX_DELAY);
    int n = n_saved < max ? n_saved : max;
    for (int i = 0; i < n; i++) strlcpy(ssids[i], saved[i].ssid, 33);
    xSemaphoreGive(lock);
    return n;
}

void net_forget(const char *ssid) {
    xSemaphoreTake(lock, portMAX_DELAY);
    for (int i = 0; i < n_saved; i++)
        if (!strcmp(saved[i].ssid, ssid)) {
            memmove(&saved[i], &saved[i + 1], sizeof(saved_t) * (n_saved - i - 1));
            n_saved--;
            save_list();
            ESP_LOGI(TAG, "forgot '%s'", ssid);
            break;
        }
    xSemaphoreGive(lock);
}

// ---- requests from console / portal / UI ---------------------------------------

void net_connect_new(const char *ssid, const char *pass) {
    xSemaphoreTake(lock, portMAX_DELAY);
    strlcpy(pending.ssid, ssid, sizeof pending.ssid);
    strlcpy(pending.pass, pass ? pass : "", sizeof pending.pass);
    xSemaphoreGive(lock);
    xEventGroupSetBits(eg, REQ_NEW);
}
void net_setup_open(void) { xEventGroupSetBits(eg, REQ_SETUP); }
void net_setup_close(void) { xEventGroupSetBits(eg, REQ_CLOSE); }

bool net_wait_connected(int timeout_ms) {
    return xEventGroupWaitBits(eg, CONNECTED, pdFALSE, pdTRUE, pdMS_TO_TICKS(timeout_ms)) & CONNECTED;
}

int net_rssi(void) {
    wifi_ap_record_t ap;
    if (!(xEventGroupGetBits(eg) & CONNECTED) || esp_wifi_sta_get_ap_info(&ap) != ESP_OK) return 0;
    return ap.rssi;
}

// ---- driver events -------------------------------------------------------------

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *d = data;
        if (xEventGroupGetBits(eg) & CONNECTED) ESP_LOGW(TAG, "disconnected reason=%d", d->reason);
        else ESP_LOGI(TAG, "connect failed reason=%d", d->reason);
        xEventGroupClearBits(eg, CONNECTED);
        sta_ip[0] = 0;
        xEventGroupSetBits(eg, FAILED);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = data;
        ESP_LOGI(TAG, "got ip " IPSTR, IP2STR(&e->ip_info.ip));
        snprintf(sta_ip, sizeof sta_ip, IPSTR, IP2STR(&e->ip_info.ip));
        xEventGroupSetBits(eg, CONNECTED);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED) {
        ESP_LOGI(TAG, "phone joined the setup AP");
    }
}

// ---- scanning and joining --------------------------------------------------------

static bool is_saved(const char *ssid, saved_t *out) {
    bool found = false;
    xSemaphoreTake(lock, portMAX_DELAY);
    for (int i = 0; i < n_saved && !found; i++)
        if (!strcmp(saved[i].ssid, ssid)) {
            if (out) *out = saved[i];
            found = true;
        }
    xSemaphoreGive(lock);
    return found;
}

int net_scan(net_scan_t *out, int max) {
    static wifi_ap_record_t rec[NET_MAX_SCAN];
    xSemaphoreTake(scan_lock, portMAX_DELAY);
    wifi_scan_config_t sc = {.show_hidden = false};
    uint16_t n = NET_MAX_SCAN;
    int count = 0;
    if (esp_wifi_scan_start(&sc, true) == ESP_OK && esp_wifi_scan_get_ap_records(&n, rec) == ESP_OK) {
        // records arrive strongest first; drop duplicate SSIDs (mesh / dual band)
        for (int i = 0; i < n && count < max; i++) {
            if (!rec[i].ssid[0]) continue;
            bool dup = false;
            for (int j = 0; j < count && !dup; j++) dup = !strcmp(out[j].ssid, (char *)rec[i].ssid);
            if (dup) continue;
            strlcpy(out[count].ssid, (char *)rec[i].ssid, sizeof out[count].ssid);
            out[count].rssi = rec[i].rssi;
            out[count].secure = rec[i].authmode != WIFI_AUTH_OPEN;
            out[count].saved = is_saved(out[count].ssid, NULL);
            count++;
        }
    } else {
        esp_wifi_clear_ap_list();
    }
    xSemaphoreGive(scan_lock);
    return count;
}

static bool try_join(const saved_t *n) {
    wifi_config_t wc = {0};
    strlcpy((char *)wc.sta.ssid, n->ssid, sizeof wc.sta.ssid);
    strlcpy((char *)wc.sta.password, n->pass, sizeof wc.sta.password);
    wc.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    wc.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    if (xEventGroupGetBits(eg) & CONNECTED) {   // let the old link's disconnect event land first
        xEventGroupClearBits(eg, FAILED);
        esp_wifi_disconnect();
        xEventGroupWaitBits(eg, FAILED, pdFALSE, pdFALSE, pdMS_TO_TICKS(1000));
    }
    xEventGroupClearBits(eg, CONNECTED | FAILED);
    esp_wifi_set_config(WIFI_IF_STA, &wc);
    ESP_LOGI(TAG, "joining '%s'", n->ssid);
    set_status("підключення: %s", n->ssid);
    esp_wifi_connect();
    EventBits_t b = xEventGroupWaitBits(eg, CONNECTED | FAILED, pdFALSE, pdFALSE, pdMS_TO_TICKS(15000));
    if (b & CONNECTED) {
        remember(n->ssid, n->pass);
        set_status("%s", n->ssid);
        return true;
    }
    esp_wifi_disconnect();
    set_status("не вдалося: %s", n->ssid);
    return false;
}

// Strongest remembered network in range, then the next, ...
static bool join_known(void) {
    static net_scan_t found[NET_MAX_SCAN];
    int n = net_scan(found, NET_MAX_SCAN);
    for (int i = 0; i < n; i++) {
        saved_t s;
        if (found[i].saved && is_saved(found[i].ssid, &s) && try_join(&s)) return true;
    }
    return false;
}

static void ap_start(void) {
    snprintf(ap_pass, sizeof ap_pass, "%08lu", (unsigned long)(esp_random() % 100000000));
    wifi_config_t ac = {0};
    strlcpy((char *)ac.ap.ssid, ap_ssid, sizeof ac.ap.ssid);
    ac.ap.ssid_len = strlen(ap_ssid);
    strlcpy((char *)ac.ap.password, ap_pass, sizeof ac.ap.password);
    ac.ap.authmode = WIFI_AUTH_WPA2_PSK;
    ac.ap.max_connection = 2;
    ac.ap.channel = 1;
    esp_wifi_set_mode(WIFI_MODE_APSTA);
    esp_wifi_set_config(WIFI_IF_AP, &ac);
    ap_on = true;
    portal_start(true);
    portal_on = true;
    mode = NET_SETUP;
    ESP_LOGI(TAG, "setup AP '%s' up, open http://192.168.4.1/", ap_ssid);
}

// Pages on the home network, no AP.
static void lan_setup_start(void) {
    portal_start(false);
    portal_on = true;
    mode = NET_SETUP;
    set_status("%s", "");
    ESP_LOGI(TAG, "setup on the home network: http://%s/", sta_ip);
}

static void setup_stop(void) {
    if (portal_on) { portal_stop(); portal_on = false; }
    if (!ap_on) return;
    esp_wifi_set_mode(WIFI_MODE_STA);
    ap_on = false;
    ESP_LOGI(TAG, "setup AP closed");
}

static int ap_clients(void) {
    wifi_sta_list_t l;
    return esp_wifi_ap_get_sta_list(&l) == ESP_OK ? l.num : 0;
}

static void net_task(void *arg) {
    int rounds = 0;
    for (;;) {
        EventBits_t req = xEventGroupGetBits(eg) & (REQ_NEW | REQ_SETUP | REQ_CLOSE);
        xEventGroupClearBits(eg, req);

        if (req & REQ_NEW) {
            saved_t p;
            xSemaphoreTake(lock, portMAX_DELAY);
            p = pending;
            xSemaphoreGive(lock);
            if (mode != NET_SETUP) mode = NET_CONNECTING;
            if (try_join(&p)) { setup_stop(); mode = NET_CONNECTED; rounds = 0; }
            else if (mode != NET_SETUP) rounds = 0;   // fall back to the saved list
            else if (!ap_on) ap_start();               // home-network setup lost its network
            continue;
        }
        if ((req & REQ_SETUP) && mode == NET_CONNECTED) {
            lan_setup_start();
            continue;
        }
        if ((req & REQ_SETUP) && mode != NET_SETUP) {
            esp_wifi_disconnect();
            xEventGroupClearBits(eg, CONNECTED);
            set_status("%s", "");
            ap_start();
            continue;
        }
        if ((req & REQ_CLOSE) && mode == NET_SETUP) {
            setup_stop();
            mode = (xEventGroupGetBits(eg) & CONNECTED) ? NET_CONNECTED : NET_CONNECTING;
            rounds = 0;
            continue;
        }

        if (mode == NET_CONNECTED) {
            // Wait for a drop or a request.
            EventBits_t b = xEventGroupWaitBits(eg, FAILED | REQ_NEW | REQ_SETUP, pdFALSE, pdFALSE, portMAX_DELAY);
            if (b & FAILED) { mode = NET_CONNECTING; rounds = 0; }
            continue;
        }

        if (mode == NET_SETUP && !ap_on) {
            // Home-network setup: if that network drops, fall back to the AP.
            EventBits_t b = xEventGroupWaitBits(eg, FAILED | REQ_NEW | REQ_CLOSE, pdFALSE, pdFALSE, portMAX_DELAY);
            if ((b & FAILED) && !(b & (REQ_NEW | REQ_CLOSE))) {
                ESP_LOGW(TAG, "home network lost during setup, opening the setup AP");
                ap_start();
            }
            continue;
        }
        if (mode == NET_SETUP) {
            // While nobody uses the form, keep checking for remembered networks.
            EventBits_t b = xEventGroupWaitBits(eg, REQ_NEW | REQ_CLOSE, pdFALSE, pdFALSE, pdMS_TO_TICKS(60000));
            if (!(b & (REQ_NEW | REQ_CLOSE)) && n_saved && !ap_clients() && join_known()) {
                setup_stop();
                mode = NET_CONNECTED;
            }
            continue;
        }

        // NET_CONNECTING
        if (n_saved == 0) { ap_start(); continue; }
        if (join_known()) { mode = NET_CONNECTED; rounds = 0; continue; }
        if (++rounds >= 3) {   // ~30-60 s without any remembered network
            ESP_LOGW(TAG, "no remembered network works, opening setup");
            ap_start();
            continue;
        }
        xEventGroupWaitBits(eg, REQ_NEW | REQ_SETUP, pdFALSE, pdFALSE, pdMS_TO_TICKS(5000));
    }
}

void net_start(void) {
    eg = xEventGroupCreate();
    lock = xSemaphoreCreateMutex();
    scan_lock = xSemaphoreCreateMutex();
    load_list();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    esp_netif_create_default_wifi_ap();
    wifi_init_config_t ic = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&ic));
    esp_wifi_set_storage(WIFI_STORAGE_RAM);   // our list in NVS is the source of truth
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL);
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_ps(WIFI_PS_NONE);   // power save adds latency spikes to the stream
    ESP_LOGI(TAG, "%d remembered network(s)", n_saved);
    xTaskCreatePinnedToCore(net_task, "net", 4096, NULL, 4, NULL, 0);
}
