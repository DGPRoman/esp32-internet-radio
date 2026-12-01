// ST7789 135x240 on the T-Display. No frame buffer (not enough RAM next to the
// audio pipeline without PSRAM): everything is drawn in 16-row strips.
#include "lcd.h"
#include <string.h>
#include "board.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/spi_master.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_st7789.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "lcd";
#define STRIP_H 16

static esp_lcd_panel_handle_t panel;
static uint16_t *strip;
static SemaphoreHandle_t done;

static bool on_done(esp_lcd_panel_io_handle_t io, esp_lcd_panel_io_event_data_t *e, void *ctx) {
    BaseType_t w = pdFALSE;
    xSemaphoreGiveFromISR(done, &w);
    return w == pdTRUE;
}

static void push(int x, int y, int w, int h) {
    esp_lcd_panel_draw_bitmap(panel, x, y, x + w, y + h, strip);
    xSemaphoreTake(done, portMAX_DELAY);   // strip is reused right after
}

void lcd_set_orientation(int swap, int mx, int my, int gx, int gy) {
    esp_lcd_panel_swap_xy(panel, swap);
    esp_lcd_panel_mirror(panel, mx, my);
    esp_lcd_panel_set_gap(panel, gx, gy);
    ESP_LOGI(TAG, "orientation swap=%d mx=%d my=%d gap=%d,%d", swap, mx, my, gx, gy);
}

void lcd_backlight(int p) {
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, p * p * 1023 / 10000);   // squared: eyes see dim steps better
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

void lcd_init(void) {
    done = xSemaphoreCreateBinary();
    strip = heap_caps_malloc(LCD_W * STRIP_H * 2, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    spi_bus_config_t bus = {.mosi_io_num = PIN_LCD_MOSI, .sclk_io_num = PIN_LCD_SCLK, .miso_io_num = -1,
                            .quadwp_io_num = -1, .quadhd_io_num = -1, .max_transfer_sz = LCD_W * STRIP_H * 2};
    ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO));
    esp_lcd_panel_io_handle_t io;
    esp_lcd_panel_io_spi_config_t ioc = {.dc_gpio_num = PIN_LCD_DC, .cs_gpio_num = PIN_LCD_CS,
                                         .pclk_hz = 40 * 1000 * 1000, .lcd_cmd_bits = 8, .lcd_param_bits = 8,
                                         .spi_mode = 0, .trans_queue_depth = 4,
                                         .on_color_trans_done = on_done};
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)SPI2_HOST, &ioc, &io));
    esp_lcd_panel_dev_config_t pc = {.reset_gpio_num = PIN_LCD_RST, .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
                                     .bits_per_pixel = 16};
    ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(io, &pc, &panel));
    esp_lcd_panel_reset(panel);
    esp_lcd_panel_init(panel);
    esp_lcd_panel_invert_color(panel, true);
    lcd_set_orientation(1, 0, 1, 40, 52);    // landscape, rotated 180 per user (tune with `lcd`)
    lcd_fill(0, 0, LCD_W, LCD_H, 0);
    esp_lcd_panel_disp_on_off(panel, true);

    ledc_timer_config_t t = {.speed_mode = LEDC_LOW_SPEED_MODE, .duty_resolution = LEDC_TIMER_10_BIT,
                             .timer_num = LEDC_TIMER_0, .freq_hz = 5000, .clk_cfg = LEDC_AUTO_CLK};
    ledc_timer_config(&t);
    ledc_channel_config_t ch = {.gpio_num = PIN_LCD_BL, .speed_mode = LEDC_LOW_SPEED_MODE,
                                .channel = LEDC_CHANNEL_0, .timer_sel = LEDC_TIMER_0, .duty = 0};
    ledc_channel_config(&ch);
    lcd_backlight(80);
}

static inline uint16_t be(uint16_t c) { return (uint16_t)(c << 8 | c >> 8); }

void lcd_fill(int x, int y, int w, int h, uint16_t color) {
    if (w <= 0 || h <= 0) return;
    uint16_t c = be(color);
    for (int i = 0; i < w * (h < STRIP_H ? h : STRIP_H); i++) strip[i] = c;
    for (int yy = y; yy < y + h; yy += STRIP_H) {
        int hh = y + h - yy < STRIP_H ? y + h - yy : STRIP_H;
        push(x, yy, w, hh);
    }
}

uint32_t utf8_next(const char **s) {
    const unsigned char *p = (const unsigned char *)*s;
    uint32_t c = *p++;
    int n = c < 0x80 ? 0 : c < 0xE0 ? 1 : c < 0xF0 ? 2 : 3;
    if (n) c &= 0x3F >> n;
    while (n-- && (*p & 0xC0) == 0x80) c = c << 6 | (*p++ & 0x3F);
    *s = (const char *)p;
    return c;
}

static const glyph_t *find(const font_t *f, uint32_t cp) {
    int lo = 0, hi = f->count - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (f->glyphs[mid].cp == cp) return &f->glyphs[mid];
        if (f->glyphs[mid].cp < cp) lo = mid + 1; else hi = mid - 1;
    }
    return cp == '?' ? &f->glyphs[0] : find(f, '?');
}

int lcd_text_width(const font_t *f, const char *s, int max_bytes) {
    const char *end = max_bytes < 0 ? s + strlen(s) : s + max_bytes;
    int w = 0;
    while (*s && s < end) w += find(f, utf8_next(&s))->w;
    return w;
}

// Precomputed blend of fg over bg for the 16 alpha levels of a 4-bit glyph.
static void make_ramp(uint16_t fg, uint16_t bg, uint16_t ramp[16]) {
    int fr = fg >> 11, fgc = (fg >> 5) & 63, fb = fg & 31, br = bg >> 11, bgc = (bg >> 5) & 63, bb = bg & 31;
    for (int a = 0; a < 16; a++) {
        int r = br + (fr - br) * a / 15, g = bgc + (fgc - bgc) * a / 15, b = bb + (fb - bb) * a / 15;
        ramp[a] = be((uint16_t)(r << 11 | g << 5 | b));
    }
}

void lcd_text(int x, int y, int w, const font_t *f, const char *s, uint16_t fg, uint16_t bg, align_t a) {
    uint16_t ramp[16];
    make_ramp(fg, bg, ramp);
    int tw = lcd_text_width(f, s, -1);
    int x0 = a == ALIGN_LEFT ? 0 : a == ALIGN_CENTER ? (w - tw) / 2 : w - tw;
    if (x0 < 0) x0 = 0;
    for (int y0 = 0; y0 < f->height; y0 += STRIP_H) {
        int hh = f->height - y0 < STRIP_H ? f->height - y0 : STRIP_H;
        for (int i = 0; i < w * hh; i++) strip[i] = ramp[0];
        const char *p = s;
        int cx = x0;
        while (*p && cx < w) {
            const glyph_t *g = find(f, utf8_next(&p));
            int stride = (g->w + 1) / 2;
            for (int row = 0; row < hh; row++) {
                const uint8_t *src = f->data + g->off + (y0 + row) * stride;
                uint16_t *dst = strip + row * w;
                for (int col = 0; col < g->w && cx + col < w; col++) {
                    int v = (src[col / 2] >> (col & 1 ? 0 : 4)) & 15;
                    if (v) dst[cx + col] = ramp[v];
                }
            }
            cx += g->w;
        }
        push(x, y + y0, w, hh);
    }
}
