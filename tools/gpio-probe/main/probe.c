// GPIO probe for LilyGO T-Display: reports every level change on header pins.
// Turn the encoder / press its button and watch which pins move.
#include <stdio.h>
#include "driver/gpio.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

// Header pins not used by the on-board TFT (5,16,18,19,23,4) or flash/UART.
// 34..39 are input-only and have no internal pull-ups.
static const int pins[] = {0, 12, 13, 14, 15, 17, 21, 22, 25, 26, 27,
                           32, 33, 34, 35, 36, 37, 38, 39};
#define NPINS (sizeof(pins) / sizeof(pins[0]))

void app_main(void) {
    // Old firmware powered the encoder from GPIO2 (P_ENC0_PWR = 2).
    gpio_reset_pin(2);
    gpio_set_direction(2, GPIO_MODE_OUTPUT);
    gpio_set_level(2, 1);
    int last[NPINS];
    uint32_t edges[NPINS] = {0};
    for (int i = 0; i < NPINS; i++) {
        gpio_reset_pin(pins[i]);
        gpio_set_direction(pins[i], GPIO_MODE_INPUT);
        if (pins[i] < 34) gpio_set_pull_mode(pins[i], GPIO_PULLUP_ONLY);
        last[i] = gpio_get_level(pins[i]);
    }
    printf("PROBE ready. levels:");
    for (int i = 0; i < NPINS; i++) printf(" %d=%d", pins[i], last[i]);
    printf("\n");

    int64_t next_summary = esp_timer_get_time() + 5000000;
    for (;;) {
        int64_t now = esp_timer_get_time();
        for (int i = 0; i < NPINS; i++) {
            int v = gpio_get_level(pins[i]);
            if (v != last[i]) {
                edges[i]++;
                printf("EDGE t=%lld.%03lld gpio%d %d->%d (n=%lu)\n", now / 1000000,
                       (now / 1000) % 1000, pins[i], last[i], v, (unsigned long)edges[i]);
                last[i] = v;
            }
        }
        if (now > next_summary) {
            printf("SUMMARY edges:");
            for (int i = 0; i < NPINS; i++)
                if (edges[i]) printf(" gpio%d=%lu", pins[i], (unsigned long)edges[i]);
            printf("\n");
            next_summary = now + 5000000;
        }
        vTaskDelay(1);  // 1 ms poll
    }
}
