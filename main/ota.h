#pragma once

void ota_start(void);               // HTTP update server + mDNS radio.local
void ota_set_key(const char *key);  // NULL/"" disables OTA
int ota_progress(void);             // -1 idle, 0..100 while receiving
void ota_confirm_if_pending(void);  // cancel rollback once the new image proved itself
