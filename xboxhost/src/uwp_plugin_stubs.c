// Plugin / mod-page stubs when SDL-backed plugin.c is left out of the UWP null build.
#include <stdint.h>

void plugins_load(void) {}
void plugins_game_loaded(void) {}
void plugins_started(void) {}
void plugins_overlay_draw(float width, float height, float scale) {
    (void)width;
    (void)height;
    (void)scale;
}
uint32_t plugin_texture_create(int w, int h, const uint8_t *rgba, int row_bytes, int flags) {
    (void)w;
    (void)h;
    (void)rgba;
    (void)row_bytes;
    (void)flags;
    return 0;
}
int plugin_texture_update(uint32_t handle, const uint8_t *rgba, int row_bytes) {
    (void)handle;
    (void)rgba;
    (void)row_bytes;
    return 0;
}
void plugin_texture_destroy(uint32_t handle) { (void)handle; }
