#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef enum { INPUT_ROTATE, INPUT_CLICK, INPUT_LONG, INPUT_LEFT, INPUT_RIGHT, INPUT_CLOCK } input_kind_t;
typedef struct { input_kind_t kind; int32_t steps; } input_event_t;

void encoder_start(void);
bool encoder_next_event(input_event_t *ev, uint32_t timeout_ms);
int32_t encoder_raw_count(void);   // for debugging (edges, not detents)
