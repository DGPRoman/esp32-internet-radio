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
#include "clock.h"
#include "net.h"
#include "stations.h"
#include "theme.h"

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
    "<!doctype html><html lang=en><head><meta charset=utf-8>"
    "<meta name=viewport content='width=device-width,initial-scale=1'><title>Radio setup</title><style>"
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
    ".hint{color:#888;font-size:.9em}"
    "</style></head><body>";

static void send_nav(httpd_req_t *r, bool stations_tab) {
    httpd_resp_sendstr_chunk(r, stations_tab ? "<nav><a class=on href=/s>Stations</a><a href=/w>Wi-Fi</a><a href=/l>Location</a><a href=/c>Colors</a></nav>"
                                             : "<nav><a href=/s>Stations</a><a class=on href=/w>Wi-Fi</a><a href=/l>Location</a><a href=/c>Colors</a></nav>");
}

static void send_close(httpd_req_t *r) {
    httpd_resp_sendstr_chunk(r, "<form method=post action=/close><p><button>Done: close setup</button></p>"
                                "<p class=hint>Or press the knob on the radio.</p></form>");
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
    httpd_resp_sendstr_chunk(r, "<h1>Connect to Wi-Fi</h1>");
    const char *st = net_status_text();
    if (!strncmp(st, "failed", strlen("failed"))) {
        httpd_resp_sendstr_chunk(r, "<p class=st>");
        send_escaped(r, st);
        httpd_resp_sendstr_chunk(r, ". Check the password.</p>");
    }
    httpd_resp_sendstr_chunk(r, "<form method=post action=/connect><h2>Networks nearby "
                                "<a href=/w>refresh</a></h2>");
    for (int i = 0; i < n; i++) {
        char rs[64];
        httpd_resp_sendstr_chunk(r, "<label><input type=radio name=ssid value=\"");
        send_escaped(r, found[i].ssid);
        httpd_resp_sendstr_chunk(r, i == 0 ? "\" checked> " : "\"> ");
        send_escaped(r, found[i].ssid);
        snprintf(rs, sizeof rs, "<small>%s%s %d dBm</small></label>", found[i].saved ? "saved · " : "",
                 found[i].secure ? "🔒" : "", found[i].rssi);
        httpd_resp_sendstr_chunk(r, rs);
    }
    if (!n) httpd_resp_sendstr_chunk(r, "<p>No networks found.</p>");
    httpd_resp_sendstr_chunk(r,
        "<label><input type=radio name=ssid value=''" );
    httpd_resp_sendstr_chunk(r, n ? ">" : " checked>");
    httpd_resp_sendstr_chunk(r, " other (hidden): <input type=text name=other maxlength=32></label>"
        "<h2>Password</h2><input type=password name=pass maxlength=64 autocomplete=off>"
        "<p><button>Connect</button></p></form>");
    if (ns) {
        httpd_resp_sendstr_chunk(r, "<h2>Saved (the radio keeps up to 5)</h2>");
        for (int i = 0; i < ns; i++) {
            httpd_resp_sendstr_chunk(r, "<form class=f method=post action=/forget><span>");
            send_escaped(r, saved[i]);
            httpd_resp_sendstr_chunk(r, "</span><input type=hidden name=ssid value=\"");
            send_escaped(r, saved[i]);
            httpd_resp_sendstr_chunk(r, "\"><button class=l>forget</button></form>");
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
    return simple_page(r, "<h1>Connecting…</h1><p>Watch the radio's screen. If it works, this setup "
                          "network goes away and the network is saved.</p>"
                          "<p>If not, setup stays open: open <a href=/w>192.168.4.1</a> again.</p>");
}

static esp_err_t post_forget(httpd_req_t *r) {
    char body[120], ssid[33];
    if (read_body(r, body, sizeof body) >= 0 && form_field(body, "ssid", ssid, sizeof ssid)) net_forget(ssid);
    return see_other(r, "/w");
}

// ---- stations ---------------------------------------------------------------------

// The stations page and the catalog are static files in flash (web/); the page
// talks to the JSON API below.
extern const char stations_html_start[] asm("_binary_stations_html_start");
extern const char stations_html_end[] asm("_binary_stations_html_end");
extern const char catalog_js_start[] asm("_binary_catalog_js_start");
extern const char catalog_js_end[] asm("_binary_catalog_js_end");
extern const char location_html_start[] asm("_binary_location_html_start");
extern const char location_html_end[] asm("_binary_location_html_end");
extern const char colors_html_start[] asm("_binary_colors_html_start");
extern const char colors_html_end[] asm("_binary_colors_html_end");

static esp_err_t page_stations(httpd_req_t *r) {
    httpd_resp_set_type(r, "text/html; charset=utf-8");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    return httpd_resp_send(r, stations_html_start, stations_html_end - stations_html_start - 1);
}

static esp_err_t page_catalog(httpd_req_t *r) {
    httpd_resp_set_type(r, "text/javascript; charset=utf-8");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    return httpd_resp_send(r, catalog_js_start, catalog_js_end - catalog_js_start - 1);
}

static void send_json_str(httpd_req_t *r, const char *s) {
    char out[96];
    size_t o = 0;
    out[o++] = '"';
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') { out[o++] = '\\'; out[o++] = c; }
        else if (c < 0x20) o += snprintf(out + o, 7, "\\u%04x", c);
        else out[o++] = c;
        if (o > sizeof out - 8) { out[o] = 0; httpd_resp_sendstr_chunk(r, out); o = 0; }
    }
    out[o++] = '"';
    out[o] = 0;
    httpd_resp_sendstr_chunk(r, out);
}

// {"ok":true,"ap":false,"max":40,"list":[{"n":"ROKS","u":"http://..."},...]}
static esp_err_t send_list(httpd_req_t *r, bool ok) {
    char name[STATION_NAME_LEN], url[STATION_URL_LEN], line[64];
    httpd_resp_set_type(r, "application/json");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    snprintf(line, sizeof line, "{\"ok\":%s,\"ap\":%s,\"max\":%d,\"list\":[", ok ? "true" : "false",
             captive ? "true" : "false", STATION_MAX);
    httpd_resp_sendstr_chunk(r, line);
    for (int i = 0, n = stations_count(); i < n; i++) {
        if (!station_get(i, name, sizeof name, url, sizeof url)) continue;
        httpd_resp_sendstr_chunk(r, i ? ",{\"n\":" : "{\"n\":");
        send_json_str(r, name);
        httpd_resp_sendstr_chunk(r, ",\"u\":");
        send_json_str(r, url);
        httpd_resp_sendstr_chunk(r, "}");
    }
    httpd_resp_sendstr_chunk(r, "]}");
    return httpd_resp_sendstr_chunk(r, NULL);
}

static esp_err_t api_stations(httpd_req_t *r) { return send_list(r, true); }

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

static esp_err_t api_add(httpd_req_t *r) {
    char name[3 * STATION_NAME_LEN], url[3 * STATION_URL_LEN];
    if (read_body(r, body, sizeof body) < 0) return send_list(r, false);
    form_field(body, "n", name, sizeof name);
    form_field(body, "u", url, sizeof url);
    for (char *p = name; *p; p++) if (*p == '\t' || *p == '\r' || *p == '\n') *p = ' ';
    trim(name);
    trim(url);
    utf8_fit(name, STATION_NAME_LEN);
    return send_list(r, station_add(name, url));
}

static esp_err_t api_edit(httpd_req_t *r) {
    char a[8], i[8];
    bool ok = false;
    if (read_body(r, body, sizeof body) >= 0 && form_field(body, "a", a, sizeof a) && form_field(body, "i", i, sizeof i)) {
        int idx = atoi(i);
        if (!strcmp(a, "up")) ok = station_move(idx, -1);
        else if (!strcmp(a, "down")) ok = station_move(idx, +1);
        else if (!strcmp(a, "del")) ok = station_delete(idx);
    }
    return send_list(r, ok);
}

// ---- weather location --------------------------------------------------------------

static esp_err_t page_location(httpd_req_t *r) {
    httpd_resp_set_type(r, "text/html; charset=utf-8");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    return httpd_resp_send(r, location_html_start, location_html_end - location_html_start - 1);
}

// {"ok":true,"ap":false,"set":true,"lat":50.45,"lon":30.52,"name":"Kyiv"}
static esp_err_t send_loc(httpd_req_t *r, bool ok) {
    double lat = 0, lon = 0;
    char name[STATION_NAME_LEN], line[96];
    bool set = clock_location_get(&lat, &lon, name, sizeof name);
    httpd_resp_set_type(r, "application/json");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    snprintf(line, sizeof line, "{\"ok\":%s,\"ap\":%s,\"set\":%s,\"lat\":%.4f,\"lon\":%.4f,\"name\":",
             ok ? "true" : "false", captive ? "true" : "false", set ? "true" : "false", lat, lon);
    httpd_resp_sendstr_chunk(r, line);
    send_json_str(r, name);
    httpd_resp_sendstr_chunk(r, "}");
    return httpd_resp_sendstr_chunk(r, NULL);
}

static esp_err_t api_loc_get(httpd_req_t *r) { return send_loc(r, true); }

static esp_err_t api_loc_set(httpd_req_t *r) {
    char lat[24], lon[24], name[3 * STATION_NAME_LEN];
    bool ok = false;
    if (read_body(r, body, sizeof body) >= 0 && form_field(body, "lat", lat, sizeof lat) &&
        form_field(body, "lon", lon, sizeof lon)) {
        form_field(body, "name", name, sizeof name);
        for (char *p = name; *p; p++) if (*p == '\t' || *p == '\r' || *p == '\n') *p = ' ';
        trim(name);
        utf8_fit(name, STATION_NAME_LEN);
        ok = clock_location_set(atof(lat), atof(lon), name);
    }
    return send_loc(r, ok);
}

// ---- screen colors -----------------------------------------------------------------

static esp_err_t page_colors(httpd_req_t *r) {
    httpd_resp_set_type(r, "text/html; charset=utf-8");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    return httpd_resp_send(r, colors_html_start, colors_html_end - colors_html_start - 1);
}

// {"ok":true,"c":["#000000",...],"names":["Background",...]}
static esp_err_t send_colors(httpd_req_t *r, bool ok) {
    char line[40];
    httpd_resp_set_type(r, "application/json");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    snprintf(line, sizeof line, "{\"ok\":%s,\"b\":%d,\"c\":[", ok ? "true" : "false", theme_brightness());
    httpd_resp_sendstr_chunk(r, line);
    for (int i = 0; i < TH_COUNT; i++) {
        snprintf(line, sizeof line, "%s\"#%06lx\"", i ? "," : "", (unsigned long)theme_rgb(i));
        httpd_resp_sendstr_chunk(r, line);
    }
    httpd_resp_sendstr_chunk(r, "],\"names\":[");
    for (int i = 0; i < TH_COUNT; i++) {
        if (i) httpd_resp_sendstr_chunk(r, ",");
        send_json_str(r, theme_label(i));
    }
    httpd_resp_sendstr_chunk(r, "]}");
    return httpd_resp_sendstr_chunk(r, NULL);
}

static esp_err_t api_colors_get(httpd_req_t *r) { return send_colors(r, true); }

// POST c=rrggbb,rrggbb,... (one per element, in order), reset=1 or b=<brightness %>
static esp_err_t api_colors_set(httpd_req_t *r) {
    char v[16 * TH_COUNT];   // commas arrive as %2C
    bool ok = false;
    if (read_body(r, body, sizeof body) >= 0) {
        if (form_field(body, "b", v, sizeof v)) { theme_set_brightness(atoi(v)); ok = true; }
        else if (form_field(body, "reset", v, sizeof v)) { theme_reset(); ok = true; }
        else if (form_field(body, "c", v, sizeof v)) {
            uint32_t c[TH_COUNT];
            int n = 0;
            for (char *p = v; *p && n < TH_COUNT;) {
                char *e;
                unsigned long x = strtoul(p, &e, 16);
                if (e - p != 6) break;
                c[n++] = (uint32_t)x;
                p = *e == ',' ? e + 1 : e;
            }
            ok = n == TH_COUNT && theme_set_all(c);
        }
    }
    return send_colors(r, ok);
}

// Setup on the AP is usually about Wi-Fi; on the home network about stations.
static esp_err_t page_root(httpd_req_t *r) { return captive ? page_wifi(r) : page_stations(r); }

static esp_err_t post_close(httpd_req_t *r) {
    net_setup_close();
    return simple_page(r, "<h1>Done</h1><p>Setup is closed and the radio plays again. "
                          "To open it again, hold the knob.</p>");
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
    c.max_uri_handlers = 20;
    c.max_open_sockets = 4;
    c.lru_purge_enable = true;
    if (httpd_start(&server, &c) != ESP_OK) { ESP_LOGE(TAG, "httpd failed"); server = NULL; return; }
    const httpd_uri_t uris[] = {
        {.uri = "/", .method = HTTP_GET, .handler = page_root},
        {.uri = "/w", .method = HTTP_GET, .handler = page_wifi},
        {.uri = "/s", .method = HTTP_GET, .handler = page_stations},
        {.uri = "/catalog.js", .method = HTTP_GET, .handler = page_catalog},
        {.uri = "/api/stations", .method = HTTP_GET, .handler = api_stations},
        {.uri = "/l", .method = HTTP_GET, .handler = page_location},
        {.uri = "/api/loc", .method = HTTP_GET, .handler = api_loc_get},
        {.uri = "/api/loc", .method = HTTP_POST, .handler = api_loc_set},
        {.uri = "/c", .method = HTTP_GET, .handler = page_colors},
        {.uri = "/api/colors", .method = HTTP_GET, .handler = api_colors_get},
        {.uri = "/api/colors", .method = HTTP_POST, .handler = api_colors_set},
        {.uri = "/api/add", .method = HTTP_POST, .handler = api_add},
        {.uri = "/api/edit", .method = HTTP_POST, .handler = api_edit},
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
