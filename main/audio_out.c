// I2S output to the PCM5102 (no MCLK: the module derives it with its PLL).
#include "audio_out.h"
#include <math.h>
#include <string.h>
#include "board.h"
#include "driver/i2s_std.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "i2s";
static i2s_chan_handle_t tx;
static uint32_t cur_rate;
static int volume = 30;
static int32_t gain_q15;          // applied gain, Q15
static SemaphoreHandle_t mtx;
static int16_t scratch[1024 * 2];

static void update_gain(void) {
    // ~50 dB range, perceptually even steps.
    gain_q15 = volume == 0 ? 0 : (int32_t)(32767.0f * powf(10.0f, (volume - 100) * 0.5f / 20.0f));
}

void audio_out_init(void) {
    mtx = xSemaphoreCreateMutex();
    i2s_chan_config_t cc = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    cc.dma_desc_num = 8;
    cc.dma_frame_num = 512;       // 8 x 512 frames = ~93 ms of DMA headroom at 44.1k
    cc.auto_clear = true;         // underrun plays silence, not a looped buzz
    ESP_ERROR_CHECK(i2s_new_channel(&cc, &tx, NULL));
    cur_rate = 44100;
    i2s_std_config_t sc = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(44100),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {.mclk = I2S_GPIO_UNUSED, .bclk = PIN_I2S_BCK, .ws = PIN_I2S_WS,
                     .dout = PIN_I2S_DOUT, .din = I2S_GPIO_UNUSED},
    };
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(tx, &sc));
    ESP_ERROR_CHECK(i2s_channel_enable(tx));
    update_gain();
    ESP_LOGI(TAG, "I2S bck=%d ws=%d dout=%d", PIN_I2S_BCK, PIN_I2S_WS, PIN_I2S_DOUT);
}

void audio_out_set_pins(int bck, int ws, int dout) {
    xSemaphoreTake(mtx, portMAX_DELAY);
    i2s_channel_disable(tx);
    i2s_std_gpio_config_t g = {.mclk = I2S_GPIO_UNUSED, .bclk = bck, .ws = ws, .dout = dout, .din = I2S_GPIO_UNUSED};
    esp_err_t e = i2s_channel_reconfig_std_gpio(tx, &g);
    i2s_channel_enable(tx);
    xSemaphoreGive(mtx);
    ESP_LOGI(TAG, "pins bck=%d ws=%d dout=%d -> %s", bck, ws, dout, esp_err_to_name(e));
}

static void set_rate(uint32_t rate) {
    if (rate == cur_rate || rate == 0) return;
    i2s_channel_disable(tx);
    i2s_std_clk_config_t c = I2S_STD_CLK_DEFAULT_CONFIG(rate);
    i2s_channel_reconfig_std_clock(tx, &c);
    i2s_channel_enable(tx);
    ESP_LOGI(TAG, "rate %lu -> %lu", (unsigned long)cur_rate, (unsigned long)rate);
    cur_rate = rate;
}

uint32_t audio_out_rate(void) { return cur_rate; }
void audio_out_set_volume(int p) { volume = p < 0 ? 0 : p > 100 ? 100 : p; update_gain(); }
int audio_out_get_volume(void) { return volume; }

void audio_out_write(const int16_t *pcm, size_t frames, int channels, uint32_t rate) {
    xSemaphoreTake(mtx, portMAX_DELAY);
    set_rate(rate);
    int32_t g = gain_q15;
    while (frames) {
        size_t n = frames > 1024 ? 1024 : frames;
        for (size_t i = 0; i < n; i++) {
            int32_t l = pcm[i * channels], r = channels > 1 ? pcm[i * channels + 1] : l;
            scratch[2 * i] = (int16_t)((l * g) >> 15);
            scratch[2 * i + 1] = (int16_t)((r * g) >> 15);
        }
        size_t w;
        i2s_channel_write(tx, scratch, n * 4, &w, portMAX_DELAY);
        pcm += n * channels;
        frames -= n;
    }
    xSemaphoreGive(mtx);
}

void audio_out_silence(void) {
    int16_t z[256 * 2] = {0};
    xSemaphoreTake(mtx, portMAX_DELAY);
    size_t w;
    for (int i = 0; i < 16; i++) i2s_channel_write(tx, z, sizeof z, &w, portMAX_DELAY);
    xSemaphoreGive(mtx);
}

void audio_out_tone(int hz, int ms) {
    static int16_t buf[441 * 2];
    uint32_t rate = 44100;
    int frames = (int)((int64_t)rate * ms / 1000);
    float ph = 0, inc = 2.0f * (float)M_PI * hz / rate;
    while (frames > 0) {
        int n = frames > 441 ? 441 : frames;
        for (int i = 0; i < n; i++) {
            int16_t s = (int16_t)(sinf(ph) * 12000);
            buf[2 * i] = buf[2 * i + 1] = s;
            ph += inc;
            if (ph > 2 * (float)M_PI) ph -= 2 * (float)M_PI;
        }
        audio_out_write(buf, n, 2, rate);
        frames -= n;
    }
}
