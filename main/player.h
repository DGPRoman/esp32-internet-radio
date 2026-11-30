#pragma once
#include <stdbool.h>
#include <stdint.h>

void player_start(void);
void player_play(const char *url);   // switches stream; NULL stops
void player_stop(void);
void player_print_stats(void);
void player_set_stats_period(int seconds);   // 0 = off
const char *player_title(void);      // last ICY StreamTitle
const char *player_stream_name(void); // icy-name header
typedef enum { PLAYER_STOPPED, PLAYER_CONNECTING, PLAYER_BUFFERING, PLAYER_PLAYING } player_state_t;
player_state_t player_state(void);
uint32_t player_change_count(void);
void player_format(char *buf, int len);   // e.g. "MP3 128 kbps · 44.1 kHz"  // bumps when title/state changes, for the UI
