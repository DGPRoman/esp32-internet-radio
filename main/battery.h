#pragma once
#include <stdbool.h>

void battery_init(void);
int battery_raw_mv(void);      // one averaged reading, no smoothing
int battery_mv(void);          // smoothed; call periodically
bool battery_on_usb(int mv);   // above any LiPo voltage: charger/USB supplies the rail
int battery_percent(int mv);
