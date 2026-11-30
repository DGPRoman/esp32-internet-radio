// Over-the-air updates: a small HTTP server on port 80.
//   GET  /      -> running version, partition, heap
//   POST /ota   -> raw app image in the body, header X-OTA-Key must match the key
//                  stored with the `otakey` console command. No key set = OTA disabled.
// The new image boots in "pending verify" state; main.c marks it valid once the
// radio has been up on Wi-Fi for a while, otherwise the bootloader rolls back.
#include "ota.h"
#include <string.h>
#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/constant_time.h"
#include "mdns.h"
#include "nvs.h"
#include "player.h"

static const char *TAG = "ota";
static volatile int progress = -1;

int ota_progress(void) { return progress; }

void ota_set_key(const char *key) {
    nvs_handle_t h;
    if (nvs_open("ota", NVS_READWRITE, &h) != ESP_OK) return;
    if (key && *key) nvs_set_str(h, "key", key);
    else nvs_erase_key(h, "key");
    nvs_commit(h);
    nvs_close(h);
    ESP_LOGI(TAG, "%s", key && *key ? "key saved" : "key cleared, OTA disabled");
}

static bool key_ok(httpd_req_t *req) {
    char want[65] = "", got[65] = "";
    nvs_handle_t h;
    size_t n = sizeof want;
    if (nvs_open("ota", NVS_READONLY, &h) != ESP_OK) return false;
    esp_err_t e = nvs_get_str(h, "key", want, &n);
    nvs_close(h);
    if (e != ESP_OK || !want[0]) return false;
    if (httpd_req_get_hdr_value_str(req, "X-OTA-Key", got, sizeof got) != ESP_OK) return false;
    size_t lw = strlen(want);
    return strlen(got) == lw && mbedtls_ct_memcmp(want, got, lw) == 0;
}

static esp_err_t info_get(httpd_req_t *req) {
    const esp_app_desc_t *d = esp_app_get_description();
    const esp_partition_t *p = esp_ota_get_running_partition();
    char buf[256];
    snprintf(buf, sizeof buf, "{\"project\":\"%s\",\"version\":\"%s\",\"idf\":\"%s\",\"built\":\"%s %s\","
             "\"partition\":\"%s\",\"heap\":%u}\n",
             d->project_name, d->version, d->idf_ver, d->date, d->time, p->label,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, buf);
}

static void restart_later(void *arg) {
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
}

static esp_err_t ota_post(httpd_req_t *req) {
    if (!key_ok(req)) {
        ESP_LOGW(TAG, "rejected: bad or missing key");
        httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "bad key (set one with `otakey` on the console)");
        return ESP_FAIL;
    }
    const esp_partition_t *dst = esp_ota_get_next_update_partition(NULL);
    if (!dst || req->content_len == 0 || req->content_len > dst->size) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad size");
        return ESP_FAIL;
    }
    // Free the stream buffers' worth of CPU and Wi-Fi for the upload.
    player_stop();
    progress = 0;
    ESP_LOGI(TAG, "receiving %d bytes into %s", req->content_len, dst->label);

    esp_ota_handle_t h;
    esp_err_t e = esp_ota_begin(dst, OTA_WITH_SEQUENTIAL_WRITES, &h);
    char *buf = malloc(2048);
    int left = req->content_len, last_log = -10;
    while (e == ESP_OK && buf && left > 0) {
        int n = httpd_req_recv(req, buf, left < 2048 ? left : 2048);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (n <= 0) { e = ESP_FAIL; break; }
        if (left == (int)req->content_len) {   // first chunk: check it is this project
            const size_t off = sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t);
            const esp_app_desc_t *nd = (const esp_app_desc_t *)(buf + off);
            if (n < (int)(off + sizeof *nd) || nd->magic_word != ESP_APP_DESC_MAGIC_WORD ||
                strncmp(nd->project_name, esp_app_get_description()->project_name, sizeof nd->project_name)) {
                ESP_LOGE(TAG, "not a %s image", esp_app_get_description()->project_name);
                e = ESP_ERR_INVALID_VERSION;
                break;
            }
            ESP_LOGI(TAG, "image version %s", nd->version);
        }
        e = esp_ota_write(h, buf, n);
        left -= n;
        progress = (int)(100LL * (req->content_len - left) / req->content_len);
        if (progress >= last_log + 10) { ESP_LOGI(TAG, "%d%%", progress); last_log = progress; }
    }
    free(buf);
    if (!buf) e = ESP_ERR_NO_MEM;
    if (e == ESP_OK) e = esp_ota_end(h);   // validates the image (magic, checksum, chip)
    else esp_ota_abort(h);
    if (e == ESP_OK) e = esp_ota_set_boot_partition(dst);
    if (e != ESP_OK) {
        progress = -1;
        ESP_LOGE(TAG, "failed: %s", esp_err_to_name(e));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, esp_err_to_name(e));
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "done, rebooting into %s", dst->label);
    httpd_resp_sendstr(req, "ok, rebooting\n");
    xTaskCreate(restart_later, "reboot", 2048, NULL, 5, NULL);
    return ESP_OK;
}

void ota_start(void) {
    httpd_config_t c = HTTPD_DEFAULT_CONFIG();
    c.core_id = 0;
    c.stack_size = 4096;
    c.max_open_sockets = 2;
    c.recv_wait_timeout = 10;
    httpd_handle_t s;
    if (httpd_start(&s, &c) != ESP_OK) { ESP_LOGE(TAG, "httpd failed"); return; }
    httpd_uri_t info = {.uri = "/", .method = HTTP_GET, .handler = info_get};
    httpd_uri_t up = {.uri = "/ota", .method = HTTP_POST, .handler = ota_post};
    httpd_register_uri_handler(s, &info);
    httpd_register_uri_handler(s, &up);

    if (mdns_init() == ESP_OK) {
        mdns_hostname_set("radio");
        mdns_instance_name_set("ESP32 internet radio");
        mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);
    }
    ESP_LOGI(TAG, "update server on http://radio.local/ (version %s)", esp_app_get_description()->version);
}

void ota_confirm_if_pending(void) {
    esp_ota_img_states_t st;
    const esp_partition_t *p = esp_ota_get_running_partition();
    if (esp_ota_get_state_partition(p, &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY) {
        esp_ota_mark_app_valid_cancel_rollback();
        ESP_LOGI(TAG, "new firmware in %s marked valid", p->label);
    }
}
