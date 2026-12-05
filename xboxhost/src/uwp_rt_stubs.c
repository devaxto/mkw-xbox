// Stubs for the Xbox UWP null-GPU bring-up: symbols the desktop/Vulkan paths
// export that we deliberately leave out of the first APPX (no Vulkan loader,
// no SDL, no ImGui boot overlay). Real D3D12 present replaces these later.
#include <stdint.h>
#include <string.h>

#include "gfx/nvn/host/gfx.h"
#include "platform/platform.h"
#include "ui/menu/boot_screen.h"

void gfx_window_start(void) {}
void gfx_window_early(void) {}
void gfx_window_placeholder_present(void) {}
int gfx_window_boot_present(void) { return 0; }
void gfx_vsync_bind(uint64_t system_event) { (void)system_event; }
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
