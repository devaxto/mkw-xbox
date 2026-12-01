// DualSense haptics from the game's HD rumble on the PS5. MKW_PS5_HAPTICS: 1 (default) the haptic actuators, as the
// Switch 2's HD rumble plays both bands; 0 the two-motor rumble as before; probe as 1 after a 1 s 160 Hz pulse on the
// left actuator then the right, logged.
//
// PS5 titles drive the DualSense's voice-coil actuators as audio: an AudioOut port of type 10 (vibration) for the pad's
// user, S16 stereo at 48 kHz, one channel per actuator, with the pad in advanced vibration mode (1); the template puts it
// in compatible mode (2, two emulated motors) when the pad opens (PS5_VulkanTemplate platform.c). The approach is the one
// mcla-recomp shipped on the PS5 (its PR #30) and KytyPS5 documents (its PR #843); ideas only, no code taken. HD rumble
// is two sine bands per side (amp/freq low and high), the same shape: each side's samples are those two sines, phase
// kept across grains, amplitude ramped over each 256-sample grain (5.3 ms, about the game's update rate) so changes do
// not click. A side the game has not updated for 250 ms fades out (ov_input.c's RUMBLE_STALE_NS). Any failure falls
// back to compatible mode and the two-motor rumble.
#ifdef MKW_PS5_NATIVE
#include "platform.h"
#include "ps5_haptics.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

extern void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
extern const char *cfg_get(const char *name);

int sceUserServiceGetInitialUser(int32_t *user_id);
int scePadGetHandle(int32_t user_id, int32_t port_type, int32_t index);
int scePadSetVibrationMode(int32_t handle, int32_t mode);
int sceAudioOutInit(void);
int sceAudioOutOpen(int32_t user_id, int32_t type, int32_t index, uint32_t len, uint32_t freq, uint32_t param);
int sceAudioOutOutput(int32_t port, const void *ptr);
int sceAudioOutClose(int32_t port);

enum { PORT_VIBRATION = 10, FMT_S16_STEREO = 1, GRAIN = 256, RATE = 48000, MODE_ADVANCED = 1, MODE_COMPATIBLE = 2 };
#define STALE_NS 250000000ull
#define TWO_PI 6.28318530718f

typedef struct { float al, fl, ah, fh; uint64_t at; } Side;
static PlatMutex lock = PLAT_MUTEX_INIT;   // want[] and the start
static Side want[2];
static int state;                          // 0 not started, 1 playing, -1 off or failed
static int32_t pad = -1, port = -1;
static int probe;
// MKW_PS5_HAPTICS_GAIN (0.5-4, default 2): the bands' sum is scaled by it and soft-clipped (tanh), so one band reaches
// near full drive and two loud ones round off instead of clipping. Halving the sum to keep two full bands in range
// left the rumble soft on the hand (first race, 29/11/2026: probe pulses felt, the game's rumble "soft").
static float gain = 2.0f;
static float cur_l[2], cur_h[2], ph_l[2], ph_h[2];

static float freq(float f) { return f < 20 ? 20 : f > 1300 ? 1300 : f; }

// One grain of both actuators from the sides' values; a stale side's target is silence.
static void synth(int16_t *out, const Side *w, uint64_t now) {
    for (int s = 0; s < 2; s++) {
        int live = w[s].at && now - w[s].at <= STALE_NS;
        float tl = live ? w[s].al : 0, th = live ? w[s].ah : 0;
        float dl = TWO_PI * freq(w[s].fl) / RATE, dh = TWO_PI * freq(w[s].fh) / RATE;
        for (int i = 0; i < GRAIN; i++) {
            float t = (float)(i + 1) / GRAIN;
            float a = cur_l[s] + (tl - cur_l[s]) * t, b = cur_h[s] + (th - cur_h[s]) * t;
            float v = tanhf(gain * (a * sinf(ph_l[s]) + b * sinf(ph_h[s])));
            ph_l[s] += dl, ph_h[s] += dh;
            if (ph_l[s] >= TWO_PI) ph_l[s] -= TWO_PI;
            if (ph_h[s] >= TWO_PI) ph_h[s] -= TWO_PI;
            out[2 * i + s] = (int16_t)(v * 32767);
        }
        cur_l[s] = tl, cur_h[s] = th;
    }
}

static void give_back(const char *why, int rc) {
    rt_log("hid: PS5 haptics off (%s, 0x%08x): back to the two-motor rumble", why, (unsigned)rc);
    if (pad >= 0) scePadSetVibrationMode(pad, MODE_COMPATIBLE);
    if (port >= 0) sceAudioOutClose(port);
    port = -1;
    __atomic_store_n(&state, -1, __ATOMIC_RELEASE);
}

// probe: 1 s at 160 Hz and 30 % on one actuator, then the other, with each output's result and the grain's time.
static int probe_pulses(int16_t *buf) {
    for (int s = 0; s < 2; s++) {
        Side w[2] = {{0}};
        uint64_t t0 = plat_now_ns(), worst = 0;
        int first_rc = 0;
        for (int g = 0; g < RATE / GRAIN; g++) {
            w[s] = (Side){0.3f, 160, 0, 320, plat_now_ns()};
            synth(buf, w, plat_now_ns());
            uint64_t a = plat_now_ns();
            int rc = sceAudioOutOutput(port, buf);
            uint64_t d = plat_now_ns() - a;
            if (d > worst) worst = d;
            if (!g) first_rc = rc;
            if (rc < 0) { give_back("probe output failed", rc); return 0; }
        }
        double ms = (double)(plat_now_ns() - t0) / 1e6;
        rt_log("hid: PS5 haptics probe: %s actuator 1 s at 160 Hz 30 %%: first output 0x%08x, %d grains in %.1f ms "
               "(%.2f ms each, longest %.2f ms)", s ? "right" : "left", (unsigned)first_rc, RATE / GRAIN, ms,
               ms / (RATE / GRAIN), (double)worst / 1e6);
        Side z[2] = {{0}};
        for (int g = 0; g < 60; g++) synth(buf, z, plat_now_ns()), sceAudioOutOutput(port, buf);   // 0.3 s quiet
    }
    return 1;
}

static void feeder(void *arg) {
    (void)arg;
    static int16_t buf[GRAIN * 2];
    if (probe && !probe_pulses(buf)) return;
    uint64_t moded = plat_now_ns();
    int errors = 0;
    for (;;) {
        Side w[2];
        plat_mutex_lock(&lock);
        memcpy(w, want, sizeof w);
        plat_mutex_unlock(&lock);
        uint64_t now = plat_now_ns();
        if (now - moded > 2000000000ull) {   // the template sets compatible mode again when the pad reopens
            scePadSetVibrationMode(pad, MODE_ADVANCED);
            moded = now;
        }
        synth(buf, w, now);
        int rc = sceAudioOutOutput(port, buf);   // blocks for the grain: paces the thread
        if (rc >= 0) { errors = 0; continue; }
        if (++errors == 1) rt_log("hid: PS5 haptics: output failed 0x%08x", (unsigned)rc);
        if (errors >= 50) { give_back("output keeps failing", rc); return; }
        plat_sleep_ms(5);
    }
}

static int start(void) {
    const char *e = cfg_get("MKW_PS5_HAPTICS");
    if (e && !strcmp(e, "0")) return 0;
    if (e && *e && strcmp(e, "1") && strcmp(e, "probe"))
        rt_log("hid: MKW_PS5_HAPTICS=%s is not 0, 1 or probe: 1", e);
    probe = e && !strcmp(e, "probe");
    const char *g = cfg_get("MKW_PS5_HAPTICS_GAIN");
    if (g && *g) {
        float v = strtof(g, NULL);
        if (v >= 0.5f && v <= 4.0f) gain = v;
        else rt_log("hid: MKW_PS5_HAPTICS_GAIN=%s is not 0.5-4: %.1f", g, (double)gain);
    }
    int32_t user = -1;
    int rc = sceUserServiceGetInitialUser(&user);
    if (rc < 0) { rt_log("hid: PS5 haptics: no user (0x%08x)", (unsigned)rc); return 0; }
    pad = scePadGetHandle(user, 0, 0);   // player 1 is always the initial user's pad (the template's pad_open)
    if (pad < 0) { rt_log("hid: PS5 haptics: no pad handle (0x%08x)", (unsigned)pad); return 0; }
    rc = sceAudioOutInit();   // ps5_audio.c's does it too, but not when the sound is off (MKW_AUDIO=none)
    if (rc < 0 && rc != (int)0x8026000e) { rt_log("hid: PS5 haptics: sceAudioOutInit 0x%08x", (unsigned)rc); return 0; }
    port = sceAudioOutOpen(user, PORT_VIBRATION, 0, GRAIN, RATE, FMT_S16_STEREO);
    if (port < 0) { rt_log("hid: PS5 haptics: vibration port refused (0x%08x)", (unsigned)port); port = -1; return 0; }
    rc = scePadSetVibrationMode(pad, MODE_ADVANCED);
    rt_log("hid: PS5 haptics: vibration port %d (user %d, pad %d), advanced mode 0x%08x, gain %.1f%s", port, user, pad,
           (unsigned)rc, (double)gain, probe ? ", probe first" : "");
    if (rc < 0 || !plat_thread_spawn(feeder, NULL, "pad haptics", 0)) {
        give_back(rc < 0 ? "advanced mode refused" : "no thread", rc);
        return 0;
    }
    return 1;
}

int ps5_haptics_active(void) {
    int s = __atomic_load_n(&state, __ATOMIC_ACQUIRE);
    if (s) return s > 0;
    plat_mutex_lock(&lock);
    if (!state) __atomic_store_n(&state, start() ? 1 : -1, __ATOMIC_RELEASE);
    plat_mutex_unlock(&lock);
    return __atomic_load_n(&state, __ATOMIC_ACQUIRE) > 0;
}

void ps5_haptics_set(int side, float amp_low, float freq_low, float amp_high, float freq_high) {
    if (side < 0 || side > 1) return;
    plat_mutex_lock(&lock);
    want[side] = (Side){amp_low, freq_low, amp_high, freq_high, plat_now_ns()};
    plat_mutex_unlock(&lock);
}
#endif
