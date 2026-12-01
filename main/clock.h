#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

// Clock and weather mode. Opened by a long press of a side button; playback is
// stopped meanwhile and a small task fetches the time (SNTP) and the weather
// (Open-Meteo over plain http), so nothing of it exists while the radio plays.
typedef struct {
    bool valid;
    int temp, hi, lo;   // degrees C
    int wind;           // km/h
    int code;           // WMO weather code
} weather_t;

void clock_open(void);
void clock_close(void);
bool clock_active(void);

bool clock_now(struct tm *tm);            // false until the time is known
bool clock_weather(weather_t *w);         // false until a fetch succeeded
const char *clock_status(void);           // "" or why there is no weather ("no Wi-Fi", ...)
const char *clock_condition(int code);    // "Partly cloudy", ...
uint32_t clock_version(void);             // bumps when weather, status or location change

// The place the weather is for, set from the setup page.
bool clock_location_get(double *lat, double *lon, char *name, size_t nlen);   // false if never set; pointers may be NULL
bool clock_location_set(double lat, double lon, const char *name);            // false if out of range
