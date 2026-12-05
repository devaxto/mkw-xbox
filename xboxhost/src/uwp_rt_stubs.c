// Stubs for the Xbox UWP null-GPU bring-up: symbols the desktop/Vulkan paths
// export that we deliberately leave out of the first APPX (no Vulkan loader,
// no SDL, no ImGui boot overlay). Real D3D12 present replaces these later.
#include <stdint.h>
#include <string.h>

#include "gfx/nvn/host/gfx.h"
#include "hangwatch.h"
#include "host.h"
#include "platform/platform.h"
#include "ui/menu/boot_screen.h"

enum { VS_EV_MAX = 16, VS_CTR_MAX = 4 };
static PlatMutex g_vs_lock = PLAT_MUTEX_INIT;
static uint64_t g_vs_ev[VS_EV_MAX];
static volatile int32_t *g_vs_ctr[VS_CTR_MAX];
static int g_vs_nev, g_vs_nctr, g_vs_started;

static void vsync_main(void *arg) {
    (void)arg;
    uint64_t period = 16666666ull;  // ~60 Hz, same as the desktop present pacer
    uint64_t next = plat_now_ns() + period;
    for (;;) {
        uint64_t now = plat_now_ns();
        if (next > now) plat_wait_ns(next - now);
        next += period;
        uint64_t ev[VS_EV_MAX];
        volatile int32_t *ctr[VS_CTR_MAX];
        int ne, nc;
        plat_mutex_lock(&g_vs_lock);
        ne = g_vs_nev;
        nc = g_vs_nctr;
        memcpy(ev, g_vs_ev, sizeof ev);
        memcpy(ctr, g_vs_ctr, sizeof ctr);
        plat_mutex_unlock(&g_vs_lock);
        for (int i = 0; i < nc; i++) plat_inc32(ctr[i]);
        for (int i = 0; i < ne; i++) kern_signal_system_event(ev[i]);
    }
}

static void vsync_ensure(void) {
    plat_mutex_lock(&g_vs_lock);
    int start = !g_vs_started;
    if (start) g_vs_started = 1;
    plat_mutex_unlock(&g_vs_lock);
    if (start && !plat_thread_spawn(vsync_main, NULL, "vsync", 0))
        rt_fatal("uwp: cannot start the vsync thread");
}

void gfx_window_start(void) {}
void gfx_window_early(void) {
    // Start MKW_HANG_WATCH before any guest present so a pre-title stall still dumps checkpoints.
    hang_frame(0);
}
void gfx_window_placeholder_present(void) {}
int gfx_window_boot_present(void) { return 0; }
void gfx_vsync_bind(uint64_t system_event) {
    plat_mutex_lock(&g_vs_lock);
    int have = 0;
    for (int i = 0; i < g_vs_nev; i++) have |= g_vs_ev[i] == system_event;
    if (!have) {
        if (g_vs_nev == VS_EV_MAX) rt_fatal("uwp: more than 16 vsync events");
        g_vs_ev[g_vs_nev++] = system_event;
    }
    plat_mutex_unlock(&g_vs_lock);
    vsync_ensure();
}
void gfx_vsync_bind_counter(volatile int32_t *counter) {
    plat_mutex_lock(&g_vs_lock);
    if (g_vs_nctr == VS_CTR_MAX) rt_fatal("uwp: more than 4 vsync counters");
    g_vs_ctr[g_vs_nctr++] = counter;
    plat_mutex_unlock(&g_vs_lock);
    vsync_ensure();
}
float gfx_hdr_headroom(void) { return 0; }
int gfx_rdx_patch(uint32_t *w, uint64_t n, uint32_t id, float v) {
    (void)w;
    (void)n;
    (void)id;
    (void)v;
    return 0;
}
int gfx_hdr_output(uint16_t *peak, uint16_t *white) {
    (void)peak;
    (void)white;
    return 0;
}
void gfx_hdr_to_srgb8(const uint8_t *in, uint8_t *out, size_t px, int a2r) {
    (void)in;
    (void)out;
    (void)px;
    (void)a2r;
}
int gfx_window_focused(void) { return 1; }
void gfx_swapchain_lock(void) {}
void gfx_swapchain_unlock(void) {}
int gfx_window_focus_hold(int out, int suspend) {
    (void)out;
    (void)suspend;
    return 0;
}
int gfx_window_focus_held(void) { return 0; }
int gfx_window_lines(void) { return 720; }
int gfx_window_shape(int *w, int *h) {
    if (w) *w = 1280;
    if (h) *h = 720;
    return 1;
}
int gfx_window_monitor_size(int *w, int *h) { return gfx_window_shape(w, h); }
void gfx_window_apply_settings(void) {}
void gfx_window_request_close(void) {}
void gfx_window_resize(int w, int h) {
    (void)w;
    (void)h;
}
void gfx_window_set_refresh(int hz) { (void)hz; }
void gfx_window_mark_dirty(void) {}
void gfx_window_focus_changed(int in) { (void)in; }
void gfx_window_closed(void) {}
unsigned gfx_window_focus_messages(void) { return 0; }
const char *gfx_window_present_mode(void) { return "fifo"; }

void boot_screen_start(void) {}
void boot_screen_task(int task, int state) {
    (void)task;
    (void)state;
}
int boot_screen_active(void) { return 0; }
void boot_screen_game_presenting(void) {}

// Weak stand-ins so files that still mention the Vulkan backend can link; never selected under MKW_UWP_NATIVE.
const GfxBackend gfx_vulkan_backend = {
    .name = "vulkan-unavailable",
};
