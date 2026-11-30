#pragma once
#include <stdbool.h>
void app_select_station(int idx);
int app_station(void);        // station being shown (may be ahead of what plays while browsing)
bool app_paused(void);
int app_playing_station(void); // what is actually tuned
void cmds_start(void);
