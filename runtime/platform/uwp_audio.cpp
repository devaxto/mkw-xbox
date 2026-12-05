// XAudio2 callbacks signal the feeder, which owns the preallocated FIFO.
#include "uwp_audio.h"

#include <windows.h>
#include <mmreg.h>
#include <xaudio2.h>

#include <cmath>
#include <new>

namespace {
constexpr unsigned QueueDepth = 3;
constexpr unsigned SurroundChannels = 6;
// WAVEFORMATEXTENSIBLE channel order: FL FR for stereo, then FC LFE BL BR for 5.1.
constexpr DWORD StereoMask = 0x03;
constexpr DWORD SurroundMask = 0x3f;
}

struct UwpAudio final : IXAudio2VoiceCallback, IXAudio2EngineCallback {
    IXAudio2 *engine = nullptr;
    IXAudio2MasteringVoice *master = nullptr;
    IXAudio2SourceVoice *source = nullptr;
    HANDLE stop = nullptr;
    HANDLE buffer_ready = nullptr;
    PTP_WORK work = nullptr;
    UwpAudioPull pull = nullptr;
    void *user = nullptr;
    float buffers[QueueDepth][UWP_AUDIO_BLOCK_FRAMES * SurroundChannels];
    UINT32 bytes = 0;
    bool registered = false;

    void STDMETHODCALLTYPE OnBufferEnd(void *) noexcept override { SetEvent(buffer_ready); }
    void STDMETHODCALLTYPE OnVoiceError(void *, HRESULT) noexcept override { SetEvent(stop); }
    void STDMETHODCALLTYPE OnCriticalError(HRESULT) noexcept override { SetEvent(stop); }
    void STDMETHODCALLTYPE OnVoiceProcessingPassStart(UINT32) noexcept override {}
    void STDMETHODCALLTYPE OnVoiceProcessingPassEnd() noexcept override {}
    void STDMETHODCALLTYPE OnStreamEnd() noexcept override {}
    void STDMETHODCALLTYPE OnBufferStart(void *) noexcept override {}
    void STDMETHODCALLTYPE OnLoopEnd(void *) noexcept override {}
    void STDMETHODCALLTYPE OnProcessingPassStart() noexcept override {}
    void STDMETHODCALLTYPE OnProcessingPassEnd() noexcept override {}

    static void CALLBACK feed(PTP_CALLBACK_INSTANCE, void *context, PTP_WORK) noexcept {
        auto &audio = *static_cast<UwpAudio *>(context);
        HANDLE events[] = {audio.stop, audio.buffer_ready};
        unsigned next = 0;

        for (;;) {
            if (WaitForSingleObjectEx(audio.stop, 0, FALSE) != WAIT_TIMEOUT) return;
            XAUDIO2_VOICE_STATE state{};
            audio.source->GetState(&state, XAUDIO2_VOICE_NOSAMPLESPLAYED);
            if (state.BuffersQueued < QueueDepth) {
                // Source buffers complete in FIFO order. Only the feeder submits buffers.
                float *samples = audio.buffers[next];
                audio.pull(samples, UWP_AUDIO_BLOCK_FRAMES, audio.user);
                XAUDIO2_BUFFER buffer{};
                buffer.AudioBytes = audio.bytes;
                buffer.pAudioData = reinterpret_cast<const BYTE *>(samples);
                if (FAILED(audio.source->SubmitSourceBuffer(&buffer))) return;
                next = (next + 1) % QueueDepth;
            } else if (WaitForMultipleObjectsEx(ARRAYSIZE(events), events, FALSE, INFINITE, FALSE)
                       != WAIT_OBJECT_0 + 1) {
                return;
            }
        }
    }

    ~UwpAudio() {
        if (work) {
            SetEvent(stop);
            WaitForThreadpoolWorkCallbacks(work, TRUE);
            CloseThreadpoolWork(work);
        }
        if (source) source->DestroyVoice();
        if (master) master->DestroyVoice();
        if (registered) engine->UnregisterForCallbacks(this);
        if (engine) engine->Release();
        if (buffer_ready) CloseHandle(buffer_ready);
        if (stop) CloseHandle(stop);
    }
};

UwpAudio *uwp_audio_open(int rate, int channels, UwpAudioPull pull, void *user) {
    if (!pull || rate < XAUDIO2_MIN_SAMPLE_RATE || rate > XAUDIO2_MAX_SAMPLE_RATE
        || (channels != 2 && channels != 6)) return nullptr;
    auto *audio = new (std::nothrow) UwpAudio;
    if (!audio) return nullptr;

    audio->pull = pull;
    audio->user = user;
    audio->bytes = static_cast<UINT32>(UWP_AUDIO_BLOCK_FRAMES * channels * sizeof(float));
    audio->stop = CreateEventExW(nullptr, nullptr, CREATE_EVENT_MANUAL_RESET, EVENT_MODIFY_STATE | SYNCHRONIZE);
    audio->buffer_ready = CreateEventExW(nullptr, nullptr, 0, EVENT_MODIFY_STATE | SYNCHRONIZE);
    if (!audio->stop || !audio->buffer_ready || FAILED(XAudio2Create(&audio->engine))) {
        delete audio;
        return nullptr;
    }
    audio->registered = SUCCEEDED(audio->engine->RegisterForCallbacks(audio));
    if (!audio->registered || FAILED(audio->engine->CreateMasteringVoice(
            &audio->master, XAUDIO2_DEFAULT_CHANNELS, XAUDIO2_DEFAULT_SAMPLERATE, 0, nullptr, nullptr,
            AudioCategory_GameEffects))) {
        delete audio;
        return nullptr;
    }

    WAVEFORMATEXTENSIBLE format{};
    format.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    format.Format.nChannels = static_cast<WORD>(channels);
    format.Format.nSamplesPerSec = static_cast<DWORD>(rate);
    format.Format.wBitsPerSample = 32;
    format.Format.nBlockAlign = static_cast<WORD>(channels * sizeof(float));
    format.Format.nAvgBytesPerSec = format.Format.nSamplesPerSec * format.Format.nBlockAlign;
    format.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    format.Samples.wValidBitsPerSample = format.Format.wBitsPerSample;
    format.dwChannelMask = channels == 6 ? SurroundMask : StereoMask;
    format.SubFormat = {WAVE_FORMAT_IEEE_FLOAT, 0, 0x0010, {0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71}};
    if (FAILED(audio->engine->CreateSourceVoice(&audio->source, &format.Format, 0, 3.0f, audio))
        || FAILED(audio->source->Start())) {
        delete audio;
        return nullptr;
    }
    audio->work = CreateThreadpoolWork(UwpAudio::feed, audio, nullptr);
    if (!audio->work) {
        delete audio;
        return nullptr;
    }
    SubmitThreadpoolWork(audio->work);
    return audio;
}

void uwp_audio_set_ratio(UwpAudio *audio, float ratio) {
    if (audio && std::isfinite(ratio) && ratio >= 0.4f && ratio <= 3.0f)
        audio->source->SetFrequencyRatio(ratio);
}

void uwp_audio_close(UwpAudio *audio) { delete audio; }
