#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Station list, edited from the setup page. Kept in its own NVS partition and
// read one station at a time, so the list costs no RAM while the radio plays.
#define STATION_MAX      40
#define STATION_NAME_LEN 41    // incl. terminator
#define STATION_URL_LEN  201

void stations_init(void);              // seeds the built-in list on first boot
int stations_count(void);
bool station_get(int i, char *name, size_t nlen, char *url, size_t ulen);   // either buffer may be NULL
uint32_t stations_version(void);       // bumps on every change

// Edits return false on a bad index, a full list or an invalid name / URL.
bool station_add(const char *name, const char *url);
bool station_delete(int i);            // refuses to delete the last one
bool station_move(int i, int dir);     // dir -1 = up, +1 = down
