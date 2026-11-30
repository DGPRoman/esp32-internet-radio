// LilyGO T-Display + PCM5102 + rotary encoder. Pins measured with tools/gpio-probe
// on 2026-11-30; I2S taken from the old firmware config and confirmed by ear.
#pragma once

// Rotary encoder: one detent = 2 edges (half a quadrature cycle).
// Clockwise: ENC_A changes before ENC_B.
#define PIN_ENC_A     17
#define PIN_ENC_B     33
#define PIN_ENC_BTN   21   // active low
#define PIN_ENC_PWR   2    // old firmware powered the encoder from here; kept high
#define ENC_EDGES_PER_DETENT 2
#define ENC_DIRECTION (+1)   // verified 2026-11-30: clockwise = positive

// On-board buttons (active low; 35 has an external pull-up)
#define PIN_BTN_LEFT  0
#define PIN_BTN_RIGHT 35

// PCM5102: tone confirmed audible 2026-11-30
#define PIN_I2S_BCK   26
#define PIN_I2S_WS    25
#define PIN_I2S_DOUT  22

// Battery: 100k/100k divider to GPIO34 (ADC1 channel 6), enabled by GPIO14 high
#define PIN_BAT_EN      14
#define BAT_ADC_CHANNEL ADC_CHANNEL_6

// On-board ST7789 135x240
#define PIN_LCD_MOSI  19
#define PIN_LCD_SCLK  18
#define PIN_LCD_CS    5
#define PIN_LCD_DC    16
#define PIN_LCD_RST   23
#define PIN_LCD_BL    4
