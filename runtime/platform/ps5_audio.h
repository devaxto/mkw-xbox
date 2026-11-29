// PS5 sound output (ps5_audio.c): an AudioOut port fed by a thread of its own.
#pragma once

#include <stdint.h>

// Fills frames of out_ch interleaved s16 channels (2, or 8 for 7.1 in the system's order FL FR FC LFE BL BR SL SR).
typedef void (*Ps5AudioPull)(int16_t *out, uint32_t frames, int out_ch, void *user);

// Opens the port at 48 kHz with out_ch channels (8 or 2; 8 falls back to 2 when refused) and starts its thread.
// Returns the channels opened, 0 when there is no sound.
int ps5_audio_open(int out_ch, Ps5AudioPull pull, void *user);
void ps5_audio_close(void);
