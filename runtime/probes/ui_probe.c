// --probe-ui: what the mods' plugins register through the "ui" extension (plugin/ui_ext.c, ui/shell/registry), as Pit
// Stop's menu will find it. Loads the enabled mods as rt_boot does (plugins_load, before the game code), lists every
// registration by kind (pages with their sidebar entries, overlay tabs, home items, toasts, welcome steps) and builds
// each page and tab with content once, printing its descriptors. Needs no game files beyond the ExeFS the plugins may
// look at; runs no guest code. Exit code 1 when a build faulted. Usage: MKW_MODS=<mod> build/mkw --probe-ui
#include <stdio.h>
#include <string.h>

#include "host.h"
#include "plugin.h"
#include "registry.h"
#include "ui_text.h"

static const char *kind_name(uint32_t k) {
    switch (k) {
    case MKW_UI_PAGE: return "page";
    case MKW_UI_NAV_ITEM: return "sidebar entry";
    case MKW_UI_TAB: return "tab";
    case MKW_UI_HOME_ITEM: return "home item";
    case MKW_UI_TOAST: return "toast";
    case MKW_UI_WELCOME: return "welcome step";
    default: return "?";
    }
}

static const char *item_name(uint16_t k) {
    static const char *const names[] = {"?", "section", "text", "busy", "spacer", "image", "toggle", "choice", "range",
                                        "text field", "action", "button", "card", "list", "list item", "list end",
                                        "canvas", "progress", "question", "document"};
    return k < sizeof names / sizeof *names ? names[k] : "?";
}

static int faults;

static void build_once(UiPass *pass, const UiReg *r) {
    UiBuildInfo info = {MKW_UI_HOST_GAME, 1.0f, 1, menu_lang(), ""};
    int b = ui_reg_build(pass, r->serial, &info);
    if (b != UI_BUILD_OK) {
        printf("    build: %s\n", b == UI_BUILD_FAULT ? "FAULTED" : "nothing to build");
        faults += b == UI_BUILD_FAULT;
        return;
    }
    int n = 0;
    const UiItem *it = ui_pass_items(pass, &n);
    printf("    %d descriptor(s)%s\n", n, ui_pass_dropped(pass) ? " (some dropped: a limit or a bad id)" : "");
    for (int i = 0; i < n; i++)
        printf("      %-10s %-24s %s%s%s\n", item_name(it[i].kind), it[i].id, it[i].label,
               it[i].value[0] ? " = " : "", it[i].value);
}

int probe_ui(void) {
    plugins_load();
    static const uint32_t kinds[] = {MKW_UI_PAGE, MKW_UI_TAB, MKW_UI_HOME_ITEM, MKW_UI_TOAST, MKW_UI_WELCOME};
    static UiReg regs[UI_REGS], navs[UI_NAVS * 8];
    UiPass *pass = ui_pass_new();
    int total = 0;
    for (size_t k = 0; k < sizeof kinds / sizeof *kinds; k++) {
        int n = ui_reg_list(kinds[k], UI_OWNER_ANY, NULL, regs, UI_REGS);
        for (int i = 0; i < n; i++, total++) {
            const UiReg *r = &regs[i];
            char owner[64];
            ui_reg_owner_name(r->owner, owner, sizeof owner);
            printf("%s %s/%s \"%s\"%s%s\n", kind_name(r->kind), owner, r->id, r->title, r->page[0] ? " -> " : "",
                   r->page);
            if (r->kind == MKW_UI_PAGE) {
                int m = ui_reg_list(MKW_UI_NAV_ITEM, r->owner, r->id, navs, sizeof navs / sizeof *navs);
                for (int j = 0; j < m; j++) printf("  sidebar %s \"%s\"\n", navs[j].id, navs[j].title);
            }
            if (pass && r->build && (r->kind == MKW_UI_PAGE || r->kind == MKW_UI_TAB)) build_once(pass, r);
        }
    }
    ui_pass_free(pass);
    printf("probe-ui: %d registration(s), %s\n", total, faults ? "a build FAULTED" : "ok");
    plugins_exit();
    return faults != 0;
}
