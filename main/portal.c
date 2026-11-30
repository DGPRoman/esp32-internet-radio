// Setup pages, only while setup is open: Wi-Fi (pick a network, type its
// password, forget saved ones) and stations (add, delete, reorder). On the
// setup AP a DNS server also answers every name with 192.168.4.1, so phones pop
// up their "sign in to network" page; on the home network there is no DNS.
#include "portal.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_http_server.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "net.h"
#include "stations.h"

static const char *TAG = "portal";
static httpd_handle_t server;
static TaskHandle_t dns_task_h;
static volatile bool dns_run;
static int dns_sock = -1;
static bool captive;

// ---- DNS: reply to any A query with our address -------------------------------

static void dns_task(void *arg) {
    uint8_t buf[256];
    while (dns_run) {
        struct sockaddr_in from;
        socklen_t fl = sizeof from;
        int n = recvfrom(dns_sock, buf, sizeof buf - 16, 0, (struct sockaddr *)&from, &fl);
        if (n < 12) continue;
        // find the end of the question (name + type + class)
        int p = 12;
        while (p < n && buf[p]) p += buf[p] + 1;
        p += 5;
        if (p > n) continue;
        buf[2] = 0x81; buf[3] = 0x80;          // response, recursion available, no error
        buf[6] = 0; buf[7] = 1;                // 1 answer
        buf[8] = buf[9] = buf[10] = buf[11] = 0;
        const uint8_t ans[] = {0xC0, 0x0C, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, 192, 168, 4, 1};
        memcpy(buf + p, ans, sizeof ans);
        sendto(dns_sock, buf, p + sizeof ans, 0, (struct sockaddr *)&from, fl);
    }
    close(dns_sock);
    dns_sock = -1;
    dns_task_h = NULL;
    vTaskDelete(NULL);
}

// ---- helpers --------------------------------------------------------------------

static void send_escaped(httpd_req_t *r, const char *s) {
    char out[128];
    size_t o = 0;
    for (; *s; s++) {
        const char *e = *s == '<' ? "&lt;" : *s == '>' ? "&gt;" : *s == '&' ? "&amp;" : *s == '"' ? "&quot;"
                      : *s == '\'' ? "&#39;" : NULL;
        if (e) { strcpy(out + o, e); o += strlen(e); }
        else out[o++] = *s;
        if (o > sizeof out - 8) { out[o] = 0; httpd_resp_sendstr_chunk(r, out); o = 0; }
    }
    out[o] = 0;
    if (o) httpd_resp_sendstr_chunk(r, out);
}

static void url_decode(char *s) {
    char *o = s;
    for (; *s; s++) {
        if (*s == '+') *o++ = ' ';
        else if (*s == '%' && isxdigit((unsigned char)s[1]) && isxdigit((unsigned char)s[2])) {
            char h[3] = {s[1], s[2], 0};
            *o++ = (char)strtol(h, NULL, 16);
            s += 2;
        } else *o++ = *s;
    }
    *o = 0;
}

static bool form_field(const char *body, const char *key, char *out, size_t len) {
    if (httpd_query_key_value(body, key, out, len) != ESP_OK) { out[0] = 0; return false; }
    url_decode(out);
    return true;
}

static int read_body(httpd_req_t *r, char *buf, size_t len) {
    if (r->content_len >= len) return -1;
    int got = 0;
    while (got < (int)r->content_len) {
        int n = httpd_req_recv(r, buf + got, r->content_len - got);
        if (n <= 0) return -1;
        got += n;
    }
    buf[got] = 0;
    return got;
}

// ---- pages ------------------------------------------------------------------------

static const char HEAD[] =
    "<!doctype html><html lang=uk><head><meta charset=utf-8>"
    "<meta name=viewport content='width=device-width,initial-scale=1'><title>Радіо: налаштування</title><style>"
    "body{font-family:system-ui,sans-serif;max-width:28em;margin:0 auto;padding:1em;background:#111;color:#eee}"
    "h1{font-size:1.3em;color:#ffb000}h2{font-size:1em;color:#aaa;margin-top:1.5em}"
    "label{display:block;padding:.5em;border-bottom:1px solid #333}small{color:#888;float:right}"
    "input[type=text],input[type=password]{width:100%;box-sizing:border-box;padding:.6em;margin:.3em 0;"
    "background:#222;color:#eee;border:1px solid #444;border-radius:4px;font-size:1em}"
    "button{padding:.6em 1.2em;font-size:1em;border:0;border-radius:4px;background:#ffb000;color:#111;margin-top:.5em}"
    "button.l{background:#333;color:#eee;padding:.3em .8em;margin:0}a{color:#6af}.st{color:#f66}"
    "form.f{display:flex;justify-content:space-between;align-items:center;padding:.4em 0;border-bottom:1px solid #333}"
    "nav{display:flex;gap:.5em;margin-bottom:.5em}nav a{flex:1;text-align:center;padding:.5em;border-radius:4px;"
    "background:#222;color:#eee;text-decoration:none}nav a.on{background:#ffb000;color:#111}"
    "ol{padding:0;list-style:none;counter-reset:n}ol li{display:flex;align-items:center;gap:.5em;padding:.4em 0;"
    "border-bottom:1px solid #333;counter-increment:n}ol li:before{content:counter(n);color:#888;min-width:1.5em}"
    "ol li div{flex:1;min-width:0}ol li small{display:block;float:none;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}"
    "ol li form{display:flex;gap:.3em;flex-shrink:0}input[type=url]{width:100%;box-sizing:border-box;padding:.6em;"
    "margin:.3em 0;background:#222;color:#eee;border:1px solid #444;border-radius:4px;font-size:1em}.hint{color:#888;font-size:.9em}"
    "</style></head><body>";

static void send_nav(httpd_req_t *r, bool stations_tab) {
    httpd_resp_sendstr_chunk(r, stations_tab ? "<nav><a class=on href=/s>Станції</a><a href=/w>Wi-Fi</a></nav>"
                                             : "<nav><a href=/s>Станції</a><a class=on href=/w>Wi-Fi</a></nav>");
}

static void send_close(httpd_req_t *r) {
    httpd_resp_sendstr_chunk(r, "<form method=post action=/close><p><button>Готово: закрити налаштування</button></p>"
                                "<p class=hint>Або натисніть енкодер на радіо.</p></form>");
}

static esp_err_t see_other(httpd_req_t *r, const char *where) {
    httpd_resp_set_status(r, "303 See Other");
    httpd_resp_set_hdr(r, "Location", where);
    return httpd_resp_send(r, NULL, 0);
}

static esp_err_t page_wifi(httpd_req_t *r) {
    static net_scan_t found[NET_MAX_SCAN];
    int n = net_scan(found, NET_MAX_SCAN);
    char saved[NET_MAX_SAVED][33];
    int ns = net_saved(saved, NET_MAX_SAVED);

    httpd_resp_set_type(r, "text/html; charset=utf-8");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    httpd_resp_sendstr_chunk(r, HEAD);
    send_nav(r, false);
    httpd_resp_sendstr_chunk(r, "<h1>Підключення до Wi-Fi</h1>");
    const char *st = net_status_text();
    if (!strncmp(st, "не вдалося", strlen("не вдалося"))) {
        httpd_resp_sendstr_chunk(r, "<p class=st>");
        send_escaped(r, st);
        httpd_resp_sendstr_chunk(r, ". Перевірте пароль.</p>");
    }
    httpd_resp_sendstr_chunk(r, "<form method=post action=/connect><h2>Мережі поруч "
                                "<a href=/w>оновити</a></h2>");
    for (int i = 0; i < n; i++) {
        char rs[64];
        httpd_resp_sendstr_chunk(r, "<label><input type=radio name=ssid value=\"");
        send_escaped(r, found[i].ssid);
        httpd_resp_sendstr_chunk(r, i == 0 ? "\" checked> " : "\"> ");
        send_escaped(r, found[i].ssid);
        snprintf(rs, sizeof rs, "<small>%s%s %d dBm</small></label>", found[i].saved ? "збережена · " : "",
                 found[i].secure ? "🔒" : "", found[i].rssi);
        httpd_resp_sendstr_chunk(r, rs);
    }
    if (!n) httpd_resp_sendstr_chunk(r, "<p>Нічого не знайдено.</p>");
    httpd_resp_sendstr_chunk(r,
        "<label><input type=radio name=ssid value=''" );
    httpd_resp_sendstr_chunk(r, n ? ">" : " checked>");
    httpd_resp_sendstr_chunk(r, " інша (прихована): <input type=text name=other maxlength=32></label>"
        "<h2>Пароль</h2><input type=password name=pass maxlength=64 autocomplete=off>"
        "<p><button>Підключити</button></p></form>");
    if (ns) {
        httpd_resp_sendstr_chunk(r, "<h2>Збережені (радіо пам'ятає до 5)</h2>");
        for (int i = 0; i < ns; i++) {
            httpd_resp_sendstr_chunk(r, "<form class=f method=post action=/forget><span>");
            send_escaped(r, saved[i]);
            httpd_resp_sendstr_chunk(r, "</span><input type=hidden name=ssid value=\"");
            send_escaped(r, saved[i]);
            httpd_resp_sendstr_chunk(r, "\"><button class=l>забути</button></form>");
        }
    }
    send_close(r);
    httpd_resp_sendstr_chunk(r, "</body></html>");
    return httpd_resp_sendstr_chunk(r, NULL);
}

static esp_err_t simple_page(httpd_req_t *r, const char *html) {
    httpd_resp_set_type(r, "text/html; charset=utf-8");
    httpd_resp_sendstr_chunk(r, HEAD);
    httpd_resp_sendstr_chunk(r, html);
    httpd_resp_sendstr_chunk(r, "</body></html>");
    return httpd_resp_sendstr_chunk(r, NULL);
}

static esp_err_t post_connect(httpd_req_t *r) {
    char body[300], ssid[33], other[33], pass[65];
    if (read_body(r, body, sizeof body) < 0) return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "too long");
    form_field(body, "ssid", ssid, sizeof ssid);
    form_field(body, "other", other, sizeof other);
    form_field(body, "pass", pass, sizeof pass);
    if (!ssid[0]) strlcpy(ssid, other, sizeof ssid);
    if (!ssid[0]) return see_other(r, "/w");
    ESP_LOGI(TAG, "connect requested: '%s'", ssid);
    net_connect_new(ssid, pass);
    return simple_page(r, "<h1>Підключаюсь…</h1><p>Дивіться на екран радіо. Якщо вийде, "
                          "ця мережа налаштування зникне, а мережу буде збережено.</p>"
                          "<p>Якщо ні, налаштування залишиться: відкрийте <a href=/w>192.168.4.1</a> ще раз.</p>");
}

static esp_err_t post_forget(httpd_req_t *r) {
    char body[120], ssid[33];
    if (read_body(r, body, sizeof body) >= 0 && form_field(body, "ssid", ssid, sizeof ssid)) net_forget(ssid);
    return see_other(r, "/w");
}

// ---- stations ---------------------------------------------------------------------

static esp_err_t page_stations(httpd_req_t *r) {
    char name[STATION_NAME_LEN], url[STATION_URL_LEN], q[8], line[96];
    int n = stations_count();
    httpd_resp_set_type(r, "text/html; charset=utf-8");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    httpd_resp_sendstr_chunk(r, HEAD);
    send_nav(r, true);
    snprintf(line, sizeof line, "<h1>Станції <small>%d з %d</small></h1>", n, STATION_MAX);
    httpd_resp_sendstr_chunk(r, line);
    if (httpd_req_get_url_query_str(r, q, sizeof q) == ESP_OK && !strcmp(q, "e=1"))
        httpd_resp_sendstr_chunk(r, "<p class=st>Не вдалося додати: потрібні назва й адреса, що починається "
                                    "з http:// або https://, без пробілів.</p>");
    httpd_resp_sendstr_chunk(r, "<ol>");
    for (int i = 0; i < n; i++) {
        if (!station_get(i, name, sizeof name, url, sizeof url)) continue;
        httpd_resp_sendstr_chunk(r, "<li><div>");
        send_escaped(r, name);
        httpd_resp_sendstr_chunk(r, "<small>");
        send_escaped(r, url);
        snprintf(line, sizeof line, "</small></div><form method=post action=/s/edit><input type=hidden name=i value=%d>", i);
        httpd_resp_sendstr_chunk(r, line);
        if (i > 0) httpd_resp_sendstr_chunk(r, "<button class=l name=a value=up>↑</button>");
        if (i < n - 1) httpd_resp_sendstr_chunk(r, "<button class=l name=a value=down>↓</button>");
        if (n > 1) {
            httpd_resp_sendstr_chunk(r, "<button class=l name=a value=del onclick=\"return confirm('Видалити «");
            send_escaped(r, name);
            httpd_resp_sendstr_chunk(r, "»?')\">✕</button>");
        }
        httpd_resp_sendstr_chunk(r, "</form></li>");
    }
    httpd_resp_sendstr_chunk(r, "</ol>");
    if (n < STATION_MAX)
        httpd_resp_sendstr_chunk(r,
            "<h2>Додати станцію</h2><form method=post action=/s/add>"
            "<input type=text name=n placeholder='Назва' maxlength=40 required>"
            "<input type=url name=u placeholder='http://…' maxlength=200 required>"
            "<button>Додати</button></form>"
            "<p class=hint>Працюють потоки MP3 та AAC за адресою http://. Адреси https:// і ті, що "
            "перенаправляють на https, можуть не грати: на шифрування бракує пам'яті.</p>");
    send_close(r);
    httpd_resp_sendstr_chunk(r, "</body></html>");
    return httpd_resp_sendstr_chunk(r, NULL);
}

// Cut a UTF-8 string to fit len bytes without splitting a character.
static void utf8_fit(char *s, size_t len) {
    size_t n = strlen(s);
    if (n < len) return;
    n = len - 1;
    while (n && ((unsigned char)s[n] & 0xC0) == 0x80) n--;
    s[n] = 0;
}

static void trim(char *s) {
    char *p = s;
    while (*p == ' ') p++;
    memmove(s, p, strlen(p) + 1);
    for (size_t n = strlen(s); n && s[n - 1] == ' '; n--) s[n - 1] = 0;
}

static char body[1024];   // handlers run one at a time in the server task

static esp_err_t post_station_add(httpd_req_t *r) {
    char name[3 * STATION_NAME_LEN], url[3 * STATION_URL_LEN];
    if (read_body(r, body, sizeof body) < 0) return see_other(r, "/s?e=1");
    form_field(body, "n", name, sizeof name);
    form_field(body, "u", url, sizeof url);
    for (char *p = name; *p; p++) if (*p == '\t' || *p == '\r' || *p == '\n') *p = ' ';
    trim(name);
    trim(url);
    utf8_fit(name, STATION_NAME_LEN);
    return see_other(r, station_add(name, url) ? "/s" : "/s?e=1");
}

static esp_err_t post_station_edit(httpd_req_t *r) {
    char a[8], i[8];
    if (read_body(r, body, sizeof body) >= 0 && form_field(body, "a", a, sizeof a) && form_field(body, "i", i, sizeof i)) {
        int idx = atoi(i);
        if (!strcmp(a, "up")) station_move(idx, -1);
        else if (!strcmp(a, "down")) station_move(idx, +1);
        else if (!strcmp(a, "del")) station_delete(idx);
    }
    return see_other(r, "/s");
}

// Setup on the AP is usually about Wi-Fi; on the home network about stations.
static esp_err_t page_root(httpd_req_t *r) { return captive ? page_wifi(r) : page_stations(r); }

static esp_err_t post_close(httpd_req_t *r) {
    net_setup_close();
    return simple_page(r, "<h1>Готово</h1><p>Налаштування закрито, радіо знову грає. "
                          "Щоб відкрити їх ще раз, затисніть енкодер.</p>");
}

// Anything else (OS captive-portal probes, typed URLs) goes to the form.
static esp_err_t redirect_404(httpd_req_t *r, httpd_err_code_t err) {
    httpd_resp_set_status(r, "302 Found");
    httpd_resp_set_hdr(r, "Location", captive ? "http://192.168.4.1/" : "/");
    return httpd_resp_send(r, NULL, 0);
}

static void dns_start(void) {
    if (dns_task_h) return;
    dns_sock = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(53), .sin_addr.s_addr = htonl(INADDR_ANY)};
    struct timeval tv = {.tv_sec = 1};
    setsockopt(dns_sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    if (dns_sock >= 0 && bind(dns_sock, (struct sockaddr *)&a, sizeof a) == 0) {
        dns_run = true;
        xTaskCreatePinnedToCore(dns_task, "dns", 3072, NULL, 3, &dns_task_h, 0);
    } else {
        ESP_LOGE(TAG, "dns bind failed");
        if (dns_sock >= 0) { close(dns_sock); dns_sock = -1; }
    }
}

void portal_start(bool on_ap) {
    captive = on_ap;
    if (on_ap) dns_start();
    if (server) return;
    httpd_config_t c = HTTPD_DEFAULT_CONFIG();
    c.core_id = 0;
    c.stack_size = 6144;
    c.max_uri_handlers = 10;
    c.max_open_sockets = 4;
    c.lru_purge_enable = true;
    if (httpd_start(&server, &c) != ESP_OK) { ESP_LOGE(TAG, "httpd failed"); server = NULL; return; }
    const httpd_uri_t uris[] = {
        {.uri = "/", .method = HTTP_GET, .handler = page_root},
        {.uri = "/w", .method = HTTP_GET, .handler = page_wifi},
        {.uri = "/s", .method = HTTP_GET, .handler = page_stations},
        {.uri = "/s/add", .method = HTTP_POST, .handler = post_station_add},
        {.uri = "/s/edit", .method = HTTP_POST, .handler = post_station_edit},
        {.uri = "/connect", .method = HTTP_POST, .handler = post_connect},
        {.uri = "/forget", .method = HTTP_POST, .handler = post_forget},
        {.uri = "/close", .method = HTTP_POST, .handler = post_close},
    };
    for (size_t i = 0; i < sizeof uris / sizeof uris[0]; i++) httpd_register_uri_handler(server, &uris[i]);
    httpd_register_err_handler(server, HTTPD_404_NOT_FOUND, redirect_404);
    ESP_LOGI(TAG, "portal up (%s)", on_ap ? "setup AP" : "home network");
}

void portal_stop(void) {
    if (server) { httpd_stop(server); server = NULL; }
    dns_run = false;   // task exits within 1 s (socket timeout) and frees itself
    for (int i = 0; i < 20 && dns_task_h; i++) vTaskDelay(pdMS_TO_TICKS(100));
}
