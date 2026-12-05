// Buffered XAudio2 output for the UWP mixer.
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { UWP_AUDIO_BLOCK_FRAMES = 256 };
typedef struct UwpAudio UwpAudio;
typedef void (*UwpAudioPull)(float *out, uint32_t frames, void *user);

// The sink pulls interleaved stereo or 5.1 float samples on its worker.
// The caller keeps user alive until close returns and serializes open/close/ratio.
UwpAudio *uwp_audio_open(int rate, int channels, UwpAudioPull pull, void *user);
void uwp_audio_set_ratio(UwpAudio *audio, float ratio);
void uwp_audio_close(UwpAudio *audio);

#ifdef __cplusplus
}
#endif
