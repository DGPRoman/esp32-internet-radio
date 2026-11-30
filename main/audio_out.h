#pragma once
#include <stddef.h>
#include <stdint.h>

void audio_out_init(void);
// Reconfigures clock only when the rate changes. Input is interleaved 16-bit.
void audio_out_write(const int16_t *pcm, size_t frames, int channels, uint32_t rate);
void audio_out_set_volume(int percent);   // 0..100, logarithmic-ish curve
int audio_out_get_volume(void);
void audio_out_tone(int hz, int ms);       // test tone straight to I2S
void audio_out_set_pins(int bck, int ws, int dout);
void audio_out_silence(void);
uint32_t audio_out_rate(void);
