// Vulkan-side symbols referenced outside runtime/gfx/vk but not linked in the UWP APPX.
#include <stdint.h>
#include <string.h>

#include "vk.h"
#include "core/diag/flight.h"
#include "gfx/vk/device/vk_reflex_frame.h"
#include "gfx/vk/exec/vk_exec.h"
#include "gfx/vk/exec/vk_temporal.h"

VkCtx *vk_ctx(void) { return NULL; }
void vk_pipeline_save(void) {}
void vram_log_now(void) {}
void vk_mem_pressure(VkMemPressure *p) {
    if (p) memset(p, 0, sizeof *p);
}
void vk_mem_relieve(uint64_t bytes, const char *what) {
    (void)bytes;
    (void)what;
}
void vk_mem_snap(VkMemSnap *s) {
    if (s) memset(s, 0, sizeof *s);
}
int vk_dump_rearm(const char *dir, int ubo, int luts, int log_n) {
    (void)dir;
    (void)ubo;
    (void)luts;
    (void)log_n;
    return 0;
}
void vk_present_screen_shot(const char *path) { (void)path; }
void vk_rfx_frame_start(uint64_t id) { (void)id; }
void vk_rfx_frame_end(void) {}
void vk_tex_astc_deferred(uint64_t *lookups, uint64_t *frames) {
    if (lookups) *lookups = 0;
    if (frames) *frames = 0;
}
void vk_tex_block_census(VkTexBlocks *out) {
    if (out) memset(out, 0, sizeof *out);
}
void vk_tex_churn(VkTexChurn *out) {
    if (out) memset(out, 0, sizeof *out);
}
void vk_texture_report(uint64_t addr) { (void)addr; }
void vk_thumbs_enable(int n) { (void)n; }
void vk_thumbs_frame(uint64_t frame) { (void)frame; }
int vk_thumbs_read(uint64_t frame, uint8_t *rgba) {
    (void)frame;
    (void)rgba;
    return 0;
}
int vk_tmp_engine_usable(void) { return 0; }
uint64_t vk_be_next_frame_id(void) { return 0; }

_Thread_local VkRecTls vk_rt;

const uint32_t VK_TB_IDLE[VK_TB_T] = {120, 450, 900, 6600};
const char *const vk_tc_names[VK_TC_N] = {
    "other", "gov", "oom", "rel", "overwritten", "pressure", "purge", "compact", "lod",
};

void VKAPI_CALL vkGetPhysicalDeviceProperties2(VkPhysicalDevice physicalDevice,
                                               VkPhysicalDeviceProperties2 *pProperties) {
    (void)physicalDevice;
    (void)pProperties;
}
