// Battery voltage on the T-Display: LiPo -> 100k/100k divider -> GPIO34 (ADC1_CH6),
// divider enabled by driving GPIO14 high. ADC1 does not conflict with Wi-Fi.
#include "battery.h"
#include "board.h"
#include "driver/gpio.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"

static const char *TAG = "bat";
static adc_oneshot_unit_handle_t adc;
static adc_cali_handle_t cali;
static int filtered_mv;

void battery_init(void) {
    gpio_config_t g = {.pin_bit_mask = 1ULL << PIN_BAT_EN, .mode = GPIO_MODE_OUTPUT};
    gpio_config(&g);
    gpio_set_level(PIN_BAT_EN, 1);

    adc_oneshot_unit_init_cfg_t uc = {.unit_id = ADC_UNIT_1};
    ESP_ERROR_CHECK(adc_oneshot_new_unit(&uc, &adc));
    adc_oneshot_chan_cfg_t cc = {.atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_12};
    ESP_ERROR_CHECK(adc_oneshot_config_channel(adc, BAT_ADC_CHANNEL, &cc));
    adc_cali_line_fitting_config_t cal = {.unit_id = ADC_UNIT_1, .atten = ADC_ATTEN_DB_12,
                                          .bitwidth = ADC_BITWIDTH_12};
    if (adc_cali_create_scheme_line_fitting(&cal, &cali) != ESP_OK) {
        ESP_LOGW(TAG, "no ADC calibration, readings approximate");
        cali = NULL;
    }
}

int battery_raw_mv(void) {
    int sum = 0;
    for (int i = 0; i < 16; i++) {
        int raw = 0, mv = 0;
        adc_oneshot_read(adc, BAT_ADC_CHANNEL, &raw);
        if (cali) adc_cali_raw_to_voltage(cali, raw, &mv);
        else mv = raw * 3300 / 4095;
        sum += mv;
    }
    return sum / 16 * 2;   // 1:2 divider
}

int battery_mv(void) {
    int mv = battery_raw_mv();
    // Light smoothing: audio load makes the cell voltage wobble.
    filtered_mv = filtered_mv ? (filtered_mv * 3 + mv) / 4 : mv;
    return filtered_mv;
}

bool battery_on_usb(int mv) { return mv > 4350; }   // charger output, no cell or charging

int battery_percent(int mv) {
    // LiPo discharge curve under light load.
    static const int pts[][2] = {{4150, 100}, {4050, 90}, {3970, 80}, {3900, 70}, {3840, 60},
                                 {3790, 50}, {3750, 40}, {3720, 30}, {3690, 20}, {3620, 10},
                                 {3450, 0}};
    if (mv >= pts[0][0]) return 100;
    for (int i = 1; i < (int)(sizeof pts / sizeof pts[0]); i++)
        if (mv >= pts[i][0])
            return pts[i][1] + (mv - pts[i][0]) * (pts[i - 1][1] - pts[i][1]) / (pts[i - 1][0] - pts[i][0]);
    return 0;
}
