// Stream pipeline:
//   core 0  http task:   HTTP(S) -> strip ICY metadata -> stream buffer
//   core 1  decode task: stream buffer -> esp_audio_codec -> I2S
// The stream buffer absorbs Wi-Fi jitter; the decode task only starts (and
// restarts after an underrun) once it is filled to a watermark.
#include "player.h"
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "audio_out.h"
#include "decoder/esp_audio_dec_default.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "simple_dec/esp_audio_simple_dec.h"
#include "simple_dec/esp_audio_simple_dec_default.h"

static const char *TAG = "player";

#define SB_SIZE (40 * 1024)   // ~1 s at 320 kbps, 2.5 s at 128; smaller leaves AAC too little heap
#define START_WATERMARK (SB_SIZE / 2)
#define IN_CHUNK 2048

static StreamBufferHandle_t sb;
static SemaphoreHandle_t req_mtx, drained;
static TaskHandle_t http_task_h;
static char req_url[512];
static volatile bool req_pending;
static volatile uint32_t gen;                 // bumped on every station change
static volatile esp_audio_simple_dec_type_t stream_type;
static char title[160];
static char icy_name[96];

static struct {
    uint64_t bytes_in, bytes_in_last;
    uint32_t underruns, dec_errors, reconnects;
    uint32_t sample_rate, bitrate;
    uint8_t channels;
    int64_t dec_us, dec_us_last, last_t;
    int http_status;
    bool playing, buffering, http_status_ok;
} st;
static int stats_period = 10;

const char *player_title(void) { return title; }
const char *player_stream_name(void) { return icy_name; }
static volatile uint32_t changes;
uint32_t player_change_count(void) { return changes; }
void player_format(char *buf, int len) {
    if (!st.sample_rate) { buf[0] = 0; return; }
    const char *c = stream_type == ESP_AUDIO_SIMPLE_DEC_TYPE_AAC ? "AAC" : stream_type == ESP_AUDIO_SIMPLE_DEC_TYPE_FLAC ? "FLAC"
                  : stream_type == ESP_AUDIO_SIMPLE_DEC_TYPE_OGG ? "OGG" : "MP3";
    snprintf(buf, len, "%s %lu kbps · %lu.%lu kHz", c, (unsigned long)st.bitrate,
             (unsigned long)(st.sample_rate / 1000), (unsigned long)(st.sample_rate % 1000 / 100));
}
player_state_t player_state(void) {
    if (!st.playing) return PLAYER_STOPPED;
    if (!st.http_status_ok) return PLAYER_CONNECTING;
    return st.buffering ? PLAYER_BUFFERING : PLAYER_PLAYING;
}
void player_set_stats_period(int s) { stats_period = s; }

void player_play(const char *url) {
    xSemaphoreTake(req_mtx, portMAX_DELAY);
    if (url) strlcpy(req_url, url, sizeof req_url); else req_url[0] = 0;
    req_pending = true;
    xSemaphoreGive(req_mtx);
    xTaskNotifyGive(http_task_h);
}
void player_stop(void) { player_play(NULL); }

// ---- HTTP side ----------------------------------------------------------------

static int metaint;
static char ctype[64];

static esp_err_t http_event(esp_http_client_event_t *e) {
    if (e->event_id != HTTP_EVENT_ON_HEADER) return ESP_OK;
    ESP_LOGD(TAG, "hdr %s: %s", e->header_key, e->header_value);
    if (!strcasecmp(e->header_key, "icy-metaint")) metaint = atoi(e->header_value);
    else if (!strcasecmp(e->header_key, "content-type")) strlcpy(ctype, e->header_value, sizeof ctype);
    else if (!strcasecmp(e->header_key, "icy-name")) strlcpy(icy_name, e->header_value, sizeof icy_name);
    return ESP_OK;
}

static esp_audio_simple_dec_type_t type_from_ctype(const char *c) {
    if (strcasestr(c, "aac") || strcasestr(c, "mp4")) return ESP_AUDIO_SIMPLE_DEC_TYPE_AAC;
    if (strcasestr(c, "flac")) return ESP_AUDIO_SIMPLE_DEC_TYPE_FLAC;
    if (strcasestr(c, "ogg")) return ESP_AUDIO_SIMPLE_DEC_TYPE_OGG;
    return ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;
}


// Some stations send ICY text in CP1251 instead of UTF-8. Convert when the
// bytes are not valid UTF-8 (Ukrainian letters included).
static bool valid_utf8(const unsigned char *s) {
    while (*s) {
        int n = *s < 0x80 ? 0 : (*s & 0xE0) == 0xC0 ? 1 : (*s & 0xF0) == 0xE0 ? 2 : (*s & 0xF8) == 0xF0 ? 3 : -1;
        if (n < 0) return false;
        s++;
        while (n--) { if ((*s & 0xC0) != 0x80) return false; s++; }
    }
    return true;
}

static void cp1251_fix(char *buf, size_t cap) {
    if (valid_utf8((unsigned char *)buf)) return;
    static const struct { uint8_t c; uint16_t u; } extra[] = {
        {0xA8, 0x401}, {0xB8, 0x451}, {0xAA, 0x404}, {0xBA, 0x454}, {0xAF, 0x407},
        {0xBF, 0x457}, {0xB2, 0x406}, {0xB3, 0x456}, {0xA5, 0x490}, {0xB4, 0x491}};
    char out[256];
    size_t o = 0;
    for (const unsigned char *p = (unsigned char *)buf; *p && o + 3 < sizeof out; p++) {
        uint16_t u = *p < 0x80 ? *p : *p >= 0xC0 ? 0x410 + (*p - 0xC0) : '?';
        for (size_t i = 0; i < sizeof extra / sizeof extra[0]; i++) if (extra[i].c == *p) u = extra[i].u;
        if (u < 0x80) out[o++] = (char)u;
        else { out[o++] = (char)(0xC0 | (u >> 6)); out[o++] = (char)(0x80 | (u & 0x3F)); }
    }
    out[o] = 0;
    strlcpy(buf, out, cap);
}

static void parse_meta(const char *m) {
    const char *p = strstr(m, "StreamTitle='");
    if (!p) return;
    p += 13;
    const char *end = strstr(p, "';");
    size_t n = end ? (size_t)(end - p) : strlen(p);
    if (n >= sizeof title) n = sizeof title - 1;
    char t[sizeof title];
    memcpy(t, p, n);
    t[n] = 0;
    cp1251_fix(t, sizeof t);
    if (strcmp(t, title)) {
        strlcpy(title, t, sizeof title);
        changes++;
        ESP_LOGI(TAG, "TITLE %s", title);
    }
}

static bool request_changed(void) { return req_pending; }

// Streams one URL until it ends, fails, or a new request arrives.
static void stream_url(const char *url) {
    metaint = 0; ctype[0] = 0; icy_name[0] = 0; title[0] = 0;
    st.http_status_ok = false; changes++;
    esp_http_client_config_t cfg = {
        .url = url,
        .event_handler = http_event,
        .buffer_size = 4096,
        .buffer_size_tx = 1024,
        .timeout_ms = 3000,   // also bounds how long a dead server delays a station switch
        .crt_bundle_attach = esp_crt_bundle_attach,
        .user_agent = "esp32-internet-radio/0.1",
        .keep_alive_enable = true,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    esp_http_client_set_header(c, "Icy-MetaData", "1");
    esp_http_client_set_header(c, "Accept", "*/*");
    int status = 0;
    for (int hop = 0; hop < 5; hop++) {
        if (esp_http_client_open(c, 0) != ESP_OK) { ESP_LOGE(TAG, "connect failed: %s", url); goto out; }
        esp_http_client_fetch_headers(c);
        status = esp_http_client_get_status_code(c);
        st.http_status = status;
        if (status >= 300 && status < 400) {
            esp_http_client_set_redirection(c);
            esp_http_client_close(c);
            ESP_LOGI(TAG, "redirect %d", status);
            continue;
        }
        break;
    }
    if (status != 200) { ESP_LOGE(TAG, "HTTP %d", status); goto out; }
    stream_type = type_from_ctype(ctype);
    cp1251_fix(icy_name, sizeof icy_name);
    st.http_status_ok = true; changes++;
    ESP_LOGI(TAG, "stream '%s' type=%s metaint=%d", icy_name, ctype[0] ? ctype : "?", metaint);

    static char buf[IN_CHUNK];
    static char meta[16 * 255 + 1];
    int until_meta = metaint;   // audio bytes left before next metadata block
    int64_t last_data = esp_timer_get_time();
    while (!request_changed()) {
        int n = esp_http_client_read(c, buf, sizeof buf);
        if (n < 0) { ESP_LOGW(TAG, "read error %d", n); break; }
        if (n == 0) {
            if (esp_http_client_is_complete_data_received(c) ||
                esp_timer_get_time() - last_data > 10000000) { ESP_LOGW(TAG, "stream ended / stalled"); break; }
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        last_data = esp_timer_get_time();
        st.bytes_in += n;
        int off = 0;
        while (off < n) {
            if (metaint && until_meta == 0) {
                // metadata block: 1 length byte (x16), then text; may span reads
                int len = (uint8_t)buf[off++] * 16, got = 0;
                while (got < len) {
                    int take = n - off < len - got ? n - off : len - got;
                    memcpy(meta + got, buf + off, take);
                    got += take; off += take;
                    if (got < len) {
                        n = esp_http_client_read(c, buf, sizeof buf);
                        if (n <= 0) goto out;
                        st.bytes_in += n; off = 0;
                    }
                }
                meta[len] = 0;
                if (len) parse_meta(meta);
                until_meta = metaint;
                continue;
            }
            int take = n - off;
            if (metaint && take > until_meta) take = until_meta;
            size_t sent = 0;
            while (sent < (size_t)take && !request_changed())
                sent += xStreamBufferSend(sb, buf + off + sent, take - sent, pdMS_TO_TICKS(100));
            off += take;
            if (metaint) until_meta -= take;
        }
    }
out:
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    st.http_status_ok = false; changes++;
}

static void http_task(void *arg) {
    char url[sizeof req_url] = "";
    for (;;) {
        if (!url[0]) ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (req_pending) {
            xSemaphoreTake(req_mtx, portMAX_DELAY);
            strlcpy(url, req_url, sizeof url);
            req_pending = false;
            xSemaphoreGive(req_mtx);
            gen++;                                        // tell decoder to flush
            xSemaphoreTake(drained, pdMS_TO_TICKS(2000)); // wait until it did
            st.reconnects = 0;
        }
        if (!url[0]) { st.playing = false; continue; }
        st.playing = true;
        ESP_LOGI(TAG, "open %s", url);
        stream_url(url);
        if (!req_pending && url[0]) {               // dropped: retry with backoff
            st.reconnects++;
            int wait = st.reconnects < 5 ? 1000 * st.reconnects : 5000;
            ESP_LOGW(TAG, "reconnect #%lu in %d ms", (unsigned long)st.reconnects, wait);
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait));
        }
    }
}

// ---- decode side ----------------------------------------------------------------

static void decode_task(void *arg) {
    static uint8_t in[IN_CHUNK * 2];
    size_t in_len = 0;
    uint32_t out_cap = 8192;
    uint8_t *out = heap_caps_malloc(out_cap, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    esp_audio_simple_dec_handle_t dec = NULL;
    uint32_t my_gen = gen;
    bool buffering = true;

    for (;;) {
        if (my_gen != gen) {
            if (dec) { esp_audio_simple_dec_close(dec); dec = NULL; }
            xStreamBufferReset(sb);
            in_len = 0;
            my_gen = gen;
            buffering = true;
            st.sample_rate = 0;
            audio_out_silence();
            xSemaphoreGive(drained);
        }
        if (st.buffering != buffering) { st.buffering = buffering; changes++; }
        if (buffering) {
            if (xStreamBufferBytesAvailable(sb) < START_WATERMARK) { vTaskDelay(pdMS_TO_TICKS(20)); continue; }
            buffering = false;
            ESP_LOGI(TAG, "buffer ready (%u bytes), playing", (unsigned)xStreamBufferBytesAvailable(sb));
        }
        size_t got = xStreamBufferReceive(sb, in + in_len, sizeof in - in_len, pdMS_TO_TICKS(50));
        in_len += got;
        if (in_len == 0) {
            if (st.playing) { st.underruns++; ESP_LOGW(TAG, "UNDERRUN #%lu, rebuffering", (unsigned long)st.underruns); }
            buffering = true;
            continue;
        }
        if (!dec) {
            esp_audio_simple_dec_cfg_t cfg = {.dec_type = stream_type};
            if (esp_audio_simple_dec_open(&cfg, &dec) != ESP_AUDIO_ERR_OK) {
                ESP_LOGE(TAG, "decoder open failed for type %d", stream_type);
                in_len = 0; vTaskDelay(pdMS_TO_TICKS(200)); continue;
            }
        }
        esp_audio_simple_dec_raw_t raw = {.buffer = in, .len = in_len};
        while (raw.len) {
            esp_audio_simple_dec_out_t o = {.buffer = out, .len = out_cap};
            int64_t t0 = esp_timer_get_time();
            esp_audio_err_t r = esp_audio_simple_dec_process(dec, &raw, &o);
            st.dec_us += esp_timer_get_time() - t0;
            if (r == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
                out_cap = o.needed_size;
                free(out);
                out = heap_caps_malloc(out_cap, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
                ESP_LOGI(TAG, "pcm buffer -> %lu", (unsigned long)out_cap);
                continue;
            }
            if (r != ESP_AUDIO_ERR_OK) {
                if (r != ESP_AUDIO_ERR_DATA_LACK) {
                    st.dec_errors++;
                    ESP_LOGW(TAG, "decode err %d (consumed %lu)", r, (unsigned long)raw.consumed);
                    if (!raw.consumed) raw.consumed = 1;  // skip a byte to resync
                } else if (!raw.consumed) break;
            }
            raw.buffer += raw.consumed;
            raw.len -= raw.consumed;
            if (o.decoded_size) {
                if (!st.sample_rate) {
                    esp_audio_simple_dec_info_t info;
                    esp_audio_simple_dec_get_info(dec, &info);
                    // MP3 reports kbps, AAC bits per second
                    if (info.bitrate > 2000) info.bitrate = (info.bitrate + 500) / 1000;
                    st.sample_rate = info.sample_rate; st.channels = info.channel; st.bitrate = info.bitrate;
                    changes++;
                    ESP_LOGI(TAG, "format %lu Hz, %u ch, %u bit, %lu kbps", (unsigned long)info.sample_rate,
                             info.channel, info.bits_per_sample, (unsigned long)info.bitrate);
                }
                int ch = st.channels ? st.channels : 2;
                audio_out_write((int16_t *)out, o.decoded_size / (2 * ch), ch, st.sample_rate);
            }
            if (my_gen != gen) break;
        }
        memmove(in, raw.buffer, raw.len);
        in_len = raw.len;
    }
}

void player_print_stats(void) {
    int64_t now = esp_timer_get_time();
    double dt = (now - st.last_t) / 1e6;
    if (dt <= 0) dt = 1;
    double kbps = (st.bytes_in - st.bytes_in_last) * 8 / 1000.0 / dt;
    double cpu = (st.dec_us - st.dec_us_last) / 1e4 / dt;   // % of one core
    st.bytes_in_last = st.bytes_in; st.dec_us_last = st.dec_us; st.last_t = now;
    printf("STAT %s buf=%u%% in=%.0fkbps fmt=%luHz/%uch dec_cpu=%.1f%% under=%lu decerr=%lu recon=%lu http=%d "
           "vol=%d heap=%u min=%u blk=%u\n",
           !st.playing ? "stopped" : st.buffering ? "buffering" : "playing",
           (unsigned)(xStreamBufferBytesAvailable(sb) * 100 / SB_SIZE), kbps,
           (unsigned long)st.sample_rate, st.channels, cpu, (unsigned long)st.underruns,
           (unsigned long)st.dec_errors, (unsigned long)st.reconnects, st.http_status, audio_out_get_volume(),
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT), (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
}

static void stats_task(void *arg) {
    for (;;) {
        int p = stats_period;
        vTaskDelay(pdMS_TO_TICKS((p > 0 ? p : 1) * 1000));
        if (p > 0 && st.playing) player_print_stats();
    }
}

void player_start(void) {
    esp_audio_dec_register_default();
    esp_audio_simple_dec_register_default();
    // Static (in .bss) rather than on the heap: a 40 KB heap block splits the
    // biggest free region, and the AAC decoder needs ~35 KB in one piece.
    static uint8_t sb_mem[SB_SIZE + 1];
    static StaticStreamBuffer_t sb_ctl;
    sb = xStreamBufferCreateStatic(SB_SIZE, 1, sb_mem, &sb_ctl);
    req_mtx = xSemaphoreCreateMutex();
    drained = xSemaphoreCreateBinary();
    st.last_t = esp_timer_get_time();
    xTaskCreatePinnedToCore(decode_task, "decode", 6144, NULL, 10, NULL, 1);
    xTaskCreatePinnedToCore(http_task, "http", 6144, NULL, 8, &http_task_h, 0);
    xTaskCreatePinnedToCore(stats_task, "stats", 3072, NULL, 2, NULL, 0);
}
