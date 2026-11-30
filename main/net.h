#pragma once
#include <stdbool.h>

#define NET_MAX_SAVED 5
#define NET_MAX_SCAN 16

typedef enum { NET_CONNECTING, NET_CONNECTED, NET_SETUP } net_mode_t;

typedef struct {
    char ssid[33];
    int rssi;
    bool secure;
    bool saved;
} net_scan_t;

void net_start(void);
bool net_wait_connected(int timeout_ms);
int net_rssi(void);
net_mode_t net_mode(void);

// Saved networks, most recently used first. The radio connects to the strongest
// one in range; when none works it opens the setup access point.
int net_saved(char ssids[][33], int max);
void net_forget(const char *ssid);
// Try a network now (from the console or the setup page). Saved only if it connects.
void net_connect_new(const char *ssid, const char *pass);

// Setup pages (Wi-Fi and stations). Opened while connected they run on the home
// network at net_setup_ip(); otherwise on the setup access point (phone joins
// it, any page opens the form at 192.168.4.1).
void net_setup_open(void);
const char *net_setup_ip(void);           // "" while setup runs on the AP
void net_setup_close(void);              // back to trying saved networks
const char *net_setup_ssid(void);
const char *net_setup_pass(void);
const char *net_status_text(void);        // last result, e.g. "не вдалося: Home"
int net_scan(net_scan_t *out, int max);   // blocking, ~2 s; strongest first
