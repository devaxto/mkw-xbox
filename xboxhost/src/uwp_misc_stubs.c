// Stubs for menu/i18n/plugin/gfx-present helpers left out of the null-GPU UWP build.
#include <stddef.h>
#include <stdint.h>
#include <string.h>

int menu_is_open(void) { return 0; }
void menu_toggle(void) {}
void menu_notice(const char *msg) { (void)msg; }
void menu_perf_cycle(void) {}
void menu_look_font_data(const void **data, int *size) {
    if (data) *data = NULL;
    if (size) *size = 0;
}

int ov_movie_playing(void) { return 0; }
void gfx_aspect_set(float a) { (void)a; }
void gfx_pace_nudge_take(void) {}
uint64_t gfx_vsync_tick_ns(void) { return 0; }

void lat_mark(int what) { (void)what; }
void lat_input_read(void) {}
void lat_game_present(void) {}

int ikb_captured(void) { return 0; }
void ikb_cursor_update(void) {}
int ikb_down(int key) {
    (void)key;
    return 0;
}
int ikb_escape(void) { return 0; }
void ikb_foreground(int on) { (void)on; }
void ikb_menu_closed(void) {}
int ikb_mouse_take(int *x, int *y, int *buttons) {
    (void)x;
    (void)y;
    (void)buttons;
    return 0;
}

int input_flight_key(void) { return 0; }
int input_hack_key(void) { return 0; }
int input_key_char(void) { return 0; }

void plugins_exit(void) {}
int plugins_input_filter(void) { return 0; }

int cap_busy(void) { return 0; }
void cap_request(void) {}

int plat_tz_west(void) { return 0; }

// Empty i18n catalogs (tools/i18n normally emit these).
const char *const text_en[] = {0};
const char *const text_de[] = {0};
const char *const text_es[] = {0};
const char *const text_es_419[] = {0};
const char *const text_fr[] = {0};
const char *const text_it[] = {0};
const char *const text_ja[] = {0};
const char *const text_ko[] = {0};
const char *const text_nl[] = {0};
const char *const text_pt[] = {0};
const char *const text_pt_BR[] = {0};
const char *const text_ru[] = {0};
const char *const text_zh_Hans[] = {0};
const char *const text_zh_Hant[] = {0};
const char *const text_ca[] = {0};
const char *const text_eu[] = {0};
const char *const text_gl[] = {0};
const char *const text_pl[] = {0};
const char *const text_pt_br[] = {0};
const char *const text_th[] = {0};
const char *const text_tr[] = {0};
const char *const text_uk[] = {0};
const char *const text_zh_hans[] = {0};
const char *const text_zh_hant[] = {0};
const char *const text_entry_keypad[] = {0};

typedef struct SwkbdRequest SwkbdRequest;
int text_entry_run(const SwkbdRequest *req, uint16_t *out, size_t cap, size_t *n) {
    (void)req;
    (void)out;
    (void)cap;
    if (n) *n = 0;
    return 0;
}

const void *const rt_ext_linked[] = {0};
int rt_ext_linked_count(void) { return 0; }
const char *const *rt_ext_linked_names(void) { return NULL; }

// CPU feature bits some translation units reference under clang.
int __cpu_model;
int __cpu_features2;
