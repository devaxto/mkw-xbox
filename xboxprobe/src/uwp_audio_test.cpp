// Exercise argument checks and, when available, the XAudio2 feeder with silence.
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstdio>

#include "../../runtime/platform/uwp_audio.h"

static void silence(float *samples, uint32_t frames, void *user) {
    std::fill_n(samples, 2 * frames, 0.0f);
    static_cast<std::atomic<unsigned> *>(user)->fetch_add(1, std::memory_order_relaxed);
}

int main() {
    std::atomic<unsigned> pulled{0};
    if (uwp_audio_open(0, 2, silence, &pulled) || uwp_audio_open(48000, 3, silence, &pulled)
        || uwp_audio_open(48000, 2, nullptr, &pulled)) {
        return 1;
    }
    UwpAudio *audio = uwp_audio_open(48000, 2, silence, &pulled);
    if (!audio) {
        std::puts("UWP XAudio2 argument checks passed; no playable endpoint on this runner");
        return 0;
    }
    uwp_audio_set_ratio(audio, 1.01f);
    for (unsigned attempt = 0; attempt < 100 && pulled.load(std::memory_order_relaxed) < 6; ++attempt)
        Sleep(10);
    uwp_audio_close(audio);
    if (pulled.load(std::memory_order_relaxed) < 6) return 1;
    std::puts("UWP XAudio2 feeder streamed and closed");
    return 0;
}
