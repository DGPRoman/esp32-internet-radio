#pragma once
#include <stdbool.h>
void net_start(void);
void net_set_credentials(const char *ssid, const char *pass);  // saves to NVS, reconnects
bool net_wait_connected(int timeout_ms);
int net_rssi(void);
