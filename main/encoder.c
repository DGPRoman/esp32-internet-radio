// Rotary encoder via the PCNT peripheral: quadrature is decoded in hardware, so
// steps are never lost while the CPUs are busy with Wi-Fi or audio. Contact
// bounce on one channel produces +1/-1 pairs that cancel in the counter.
#include "encoder.h"
#include "board.h"
#include "driver/gpio.h"
#include "driver/pulse_cnt.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

static const char *TAG = "enc";
#define DOUBLE_CLICK_US 350000
static pcnt_unit_handle_t unit;
static QueueHandle_t q;

int32_t encoder_raw_count(void) {
    int c = 0;
    pcnt_unit_get_count(unit, &c);
    return c;
}

bool encoder_next_event(input_event_t *ev, uint32_t timeout_ms) {
    return xQueueReceive(q, ev, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

static void post(input_kind_t k, int32_t steps) {
    input_event_t ev = {.kind = k, .steps = steps};
    xQueueSend(q, &ev, 0);
}

typedef struct { int pin; int64_t down_at; bool down; bool long_sent; int stable; int last; int64_t changed; } button_t;

// Returns kind to post, or -1. Debounce: level must hold 20 ms.
static int button_poll(button_t *b, int64_t now, input_kind_t click) {
    int v = gpio_get_level(b->pin);
    if (v != b->last) { b->last = v; b->changed = now; }
    if (v == b->stable || now - b->changed < 20000) {
        if (b->down && !b->long_sent && click == INPUT_CLICK && now - b->down_at > 700000) {
            b->long_sent = true;
            return INPUT_LONG;
        }
        return -1;
    }
    b->stable = v;
    if (v == 0) { b->down = true; b->down_at = now; b->long_sent = false; return -1; }
    bool was_long = b->long_sent;
    b->down = false;
    return was_long ? -1 : (int)click;
}

static void encoder_task(void *arg) {
    button_t btns[3] = {
        {.pin = PIN_ENC_BTN, .stable = 1, .last = 1},
        {.pin = PIN_BTN_LEFT, .stable = 1, .last = 1},
        {.pin = PIN_BTN_RIGHT, .stable = 1, .last = 1},
    };
    const input_kind_t kinds[3] = {INPUT_CLICK, INPUT_LEFT, INPUT_RIGHT};
    int32_t consumed = 0;
    int64_t click_at = 0;   // knob click waiting to see whether a second one follows
    for (;;) {
        int32_t raw = encoder_raw_count();
        int32_t detents = (raw - consumed) / ENC_EDGES_PER_DETENT;
        if (detents) {
            consumed += detents * ENC_EDGES_PER_DETENT;
            ESP_LOGD(TAG, "raw=%ld detents=%ld", (long)raw, (long)detents);
            post(INPUT_ROTATE, detents * ENC_DIRECTION);
        }
        int64_t now = esp_timer_get_time();
        for (int i = 0; i < 3; i++) {
            int k = button_poll(&btns[i], now, kinds[i]);
            if (k == INPUT_CLICK && i == 0) {   // knob: double click = clock, so a single one waits a moment
                if (click_at) { click_at = 0; post(INPUT_CLOCK, 0); }
                else click_at = now;
            } else if (k >= 0) post((input_kind_t)k, 0);
        }
        if (click_at && now - click_at > DOUBLE_CLICK_US) { click_at = 0; post(INPUT_CLICK, 0); }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
}

void encoder_start(void) {
    gpio_reset_pin(PIN_ENC_PWR);
    gpio_set_direction(PIN_ENC_PWR, GPIO_MODE_OUTPUT);
    gpio_set_level(PIN_ENC_PWR, 1);

    pcnt_unit_config_t ucfg = {.low_limit = -30000, .high_limit = 30000, .flags.accum_count = 1};
    ESP_ERROR_CHECK(pcnt_new_unit(&ucfg, &unit));
    pcnt_glitch_filter_config_t f = {.max_glitch_ns = 10000};
    ESP_ERROR_CHECK(pcnt_unit_set_glitch_filter(unit, &f));

    pcnt_chan_config_t ca = {.edge_gpio_num = PIN_ENC_A, .level_gpio_num = PIN_ENC_B};
    pcnt_chan_config_t cb = {.edge_gpio_num = PIN_ENC_B, .level_gpio_num = PIN_ENC_A};
    pcnt_channel_handle_t cha, chb;
    ESP_ERROR_CHECK(pcnt_new_channel(unit, &ca, &cha));
    ESP_ERROR_CHECK(pcnt_new_channel(unit, &cb, &chb));
    // A edge with B low/high, B edge with A low/high -> full x4 quadrature decode.
    ESP_ERROR_CHECK(pcnt_channel_set_edge_action(cha, PCNT_CHANNEL_EDGE_ACTION_DECREASE, PCNT_CHANNEL_EDGE_ACTION_INCREASE));
    ESP_ERROR_CHECK(pcnt_channel_set_level_action(cha, PCNT_CHANNEL_LEVEL_ACTION_KEEP, PCNT_CHANNEL_LEVEL_ACTION_INVERSE));
    ESP_ERROR_CHECK(pcnt_channel_set_edge_action(chb, PCNT_CHANNEL_EDGE_ACTION_INCREASE, PCNT_CHANNEL_EDGE_ACTION_DECREASE));
    ESP_ERROR_CHECK(pcnt_channel_set_level_action(chb, PCNT_CHANNEL_LEVEL_ACTION_KEEP, PCNT_CHANNEL_LEVEL_ACTION_INVERSE));
    ESP_ERROR_CHECK(pcnt_unit_add_watch_point(unit, -30000));
    ESP_ERROR_CHECK(pcnt_unit_add_watch_point(unit, 30000));
    gpio_set_pull_mode(PIN_ENC_A, GPIO_PULLUP_ONLY);
    gpio_set_pull_mode(PIN_ENC_B, GPIO_PULLUP_ONLY);
    ESP_ERROR_CHECK(pcnt_unit_enable(unit));
    ESP_ERROR_CHECK(pcnt_unit_clear_count(unit));
    ESP_ERROR_CHECK(pcnt_unit_start(unit));

    const int btn_pins[] = {PIN_ENC_BTN, PIN_BTN_LEFT, PIN_BTN_RIGHT};
    for (int i = 0; i < 3; i++) {
        gpio_reset_pin(btn_pins[i]);
        gpio_set_direction(btn_pins[i], GPIO_MODE_INPUT);
        if (btn_pins[i] < 34) gpio_set_pull_mode(btn_pins[i], GPIO_PULLUP_ONLY);
    }
    q = xQueueCreate(16, sizeof(input_event_t));
    xTaskCreatePinnedToCore(encoder_task, "enc", 2048, NULL, 6, NULL, 0);
    ESP_LOGI(TAG, "PCNT encoder on A=%d B=%d btn=%d", PIN_ENC_A, PIN_ENC_B, PIN_ENC_BTN);
}
