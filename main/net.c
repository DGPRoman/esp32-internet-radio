// Wi-Fi station with credentials kept in NVS (set them with the `wifi` console command).
#include "net.h"
#include <string.h>
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "nvs.h"

static const char *TAG = "net";
static EventGroupHandle_t eg;
#define CONNECTED BIT0

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *d = data;
        xEventGroupClearBits(eg, CONNECTED);
        ESP_LOGW(TAG, "disconnected reason=%d, retrying", d->reason);
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = data;
        ESP_LOGI(TAG, "got ip " IPSTR " rssi=%d", IP2STR(&e->ip_info.ip), net_rssi());
        xEventGroupSetBits(eg, CONNECTED);
    }
}

static bool load(wifi_config_t *wc) {
    nvs_handle_t h;
    if (nvs_open("net", NVS_READONLY, &h) != ESP_OK) return false;
    size_t ls = sizeof wc->sta.ssid, lp = sizeof wc->sta.password;
    bool ok = nvs_get_str(h, "ssid", (char *)wc->sta.ssid, &ls) == ESP_OK &&
              nvs_get_str(h, "pass", (char *)wc->sta.password, &lp) == ESP_OK;
    nvs_close(h);
    return ok;
}

void net_start(void) {
    eg = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t ic = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&ic));
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL);
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    wifi_config_t wc = {0};
    if (!load(&wc)) {
        ESP_LOGW(TAG, "no credentials; use: wifi <ssid> <password>");
        return;
    }
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_ps(WIFI_PS_NONE);   // power save adds latency spikes to the stream
    ESP_LOGI(TAG, "connecting to '%s'", (char *)wc.sta.ssid);
}

void net_set_credentials(const char *ssid, const char *pass) {
    nvs_handle_t h;
    ESP_ERROR_CHECK(nvs_open("net", NVS_READWRITE, &h));
    nvs_set_str(h, "ssid", ssid);
    nvs_set_str(h, "pass", pass);
    nvs_commit(h);
    nvs_close(h);
    wifi_config_t wc = {0};
    strlcpy((char *)wc.sta.ssid, ssid, sizeof wc.sta.ssid);
    strlcpy((char *)wc.sta.password, pass, sizeof wc.sta.password);
    esp_wifi_disconnect();
    esp_wifi_stop();
    esp_wifi_set_config(WIFI_IF_STA, &wc);
    esp_wifi_start();
    esp_wifi_set_ps(WIFI_PS_NONE);
    ESP_LOGI(TAG, "credentials saved, connecting to '%s'", ssid);
}

bool net_wait_connected(int timeout_ms) {
    return xEventGroupWaitBits(eg, CONNECTED, pdFALSE, pdTRUE, pdMS_TO_TICKS(timeout_ms)) & CONNECTED;
}

int net_rssi(void) {
    wifi_ap_record_t ap;
    return esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? ap.rssi : 0;
}
