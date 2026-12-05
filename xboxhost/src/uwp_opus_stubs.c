// Null Opus hardware decoder for UWP (ov_media.c needs libopus; skip movies / silence is enough for boot).
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "host.h"
#include "platform/platform.h"

#define CODEC_R_INVALID 0x1fcd1u
#define OPUS_WORK_SIZE 0x9000u

typedef struct Dec {
    uint64_t guest;
    int rate, channels;
    struct Dec *next;
} Dec;

static Dec *g_dec;
static PlatMutex g_lock = PLAT_MUTEX_INIT;

static int valid_format(int rate, int channels) {
    return (rate == 48000 || rate == 24000 || rate == 16000 || rate == 12000 || rate == 8000) &&
           (channels == 1 || channels == 2);
}

static void ov_work_size(Cpu *c) {
    int rate = (int)arg_x(c, 0), channels = (int)arg_x(c, 1);
    ret_x(c, valid_format(rate, channels) ? OPUS_WORK_SIZE : 0);
}

static void ov_initialize(Cpu *c) {
    uint64_t guest = arg_x(c, 0), size = arg_x(c, 4);
    int rate = (int)arg_x(c, 1), channels = (int)arg_x(c, 2);
    if (!guest || !valid_format(rate, channels) || size < OPUS_WORK_SIZE) {
        ret_x(c, CODEC_R_INVALID);
        return;
    }
    plat_mutex_lock(&g_lock);
    Dec *d = g_dec;
    while (d && d->guest != guest) d = d->next;
    if (!d) {
        d = calloc(1, sizeof *d);
        if (!d) rt_fatal("uwp opus: alloc");
        d->guest = guest;
        d->next = g_dec;
        g_dec = d;
    }
    d->rate = rate;
    d->channels = channels;
    plat_mutex_unlock(&g_lock);
    ret_x(c, 0);
}

static Dec *find(uint64_t guest) {
    plat_mutex_lock(&g_lock);
    Dec *d = g_dec;
    while (d && d->guest != guest) d = d->next;
    plat_mutex_unlock(&g_lock);
    return d;
}

static void ov_finalize(Cpu *c) {
    uint64_t guest = arg_x(c, 0);
    plat_mutex_lock(&g_lock);
    Dec **p = &g_dec;
    while (*p && (*p)->guest != guest) p = &(*p)->next;
    if (*p) {
        Dec *d = *p;
        *p = d->next;
        free(d);
    }
    plat_mutex_unlock(&g_lock);
}

static void ov_sample_rate(Cpu *c) {
    Dec *d = find(arg_x(c, 0));
    ret_x(c, d ? (uint64_t)d->rate : 0);
}

static void ov_channel_count(Cpu *c) {
    Dec *d = find(arg_x(c, 0));
    ret_x(c, d ? (uint64_t)d->channels : 0);
}

static void ov_reset(Cpu *c) {
    (void)c;
    ret_x(c, find(arg_x(c, 0)) ? 0 : CODEC_R_INVALID);
}

static void ov_decode(Cpu *c) {
    size_t *consumed = arg_p(c, 1);
    int *samples = arg_p(c, 2);
    int16_t *out = arg_p(c, 3);
    uint64_t out_size = arg_x(c, 4);
    const uint8_t *in = arg_p(c, 5);
    uint64_t in_size = arg_x(c, 6);
    Dec *d = find(arg_x(c, 0));
    if (!d || !consumed || !samples || !out || !in || in_size < 8) {
        ret_x(c, CODEC_R_INVALID);
        return;
    }
    uint32_t n = ((uint32_t)in[0] << 24) | ((uint32_t)in[1] << 16) | ((uint32_t)in[2] << 8) | in[3];
    if (n > in_size - 8) {
        ret_x(c, CODEC_R_INVALID);
        return;
    }
    size_t capacity = out_size / (sizeof(int16_t) * (size_t)d->channels);
    memset(out, 0, capacity * sizeof(int16_t) * (size_t)d->channels);
    *consumed = 8 + n;
    *samples = capacity > 960 ? 960 : (int)capacity;
    ret_x(c, 0);
}

HOST_OVERRIDE("_ZN2nn5codec36GetHardwareOpusDecoderWorkBufferSizeEiii", ov_work_size);
HOST_OVERRIDE("_ZN2nn5codec29InitializeHardwareOpusDecoderEPNS0_23HardwareOpusDecoderTypeEiiPvmi", ov_initialize);
HOST_OVERRIDE("_ZN2nn5codec27FinalizeHardwareOpusDecoderEPNS0_23HardwareOpusDecoderTypeE", ov_finalize);
HOST_OVERRIDE("_ZN2nn5codec32GetHardwareOpusDecoderSampleRateEPKNS0_23HardwareOpusDecoderTypeE", ov_sample_rate);
HOST_OVERRIDE("_ZN2nn5codec34GetHardwareOpusDecoderChannelCountEPKNS0_23HardwareOpusDecoderTypeE", ov_channel_count);
HOST_OVERRIDE("_ZN2nn5codec24ResetHardwareOpusDecoderEPNS0_23HardwareOpusDecoderTypeE", ov_reset);
HOST_OVERRIDE("_ZN2nn5codec33DecodeOpusInterleavedWithHardwareEPNS0_23HardwareOpusDecoderTypeEPmPiPsmPKvm", ov_decode);
