#pragma once
#include <stdint.h>
#include "fonts.h"

#define LCD_W 240
#define LCD_H 135
#define RGB(r, g, b) ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))

typedef enum { ALIGN_LEFT, ALIGN_CENTER, ALIGN_RIGHT } align_t;

void lcd_init(void);
void lcd_set_orientation(int swap_xy, int mirror_x, int mirror_y, int gap_x, int gap_y);
void lcd_backlight(int percent);
void lcd_fill(int x, int y, int w, int h, uint16_t color);
// Draws one text line filling the band [x, x+w) x [y, y+font->height) with bg.
void lcd_text(int x, int y, int w, const font_t *f, const char *utf8, uint16_t fg, uint16_t bg, align_t a);
int lcd_text_width(const font_t *f, const char *utf8, int max_bytes);
uint32_t utf8_next(const char **s);
