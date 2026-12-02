// The mods' pages in Pit Stop (pit_mods.h): what their plugins registered through the "ui" extension, drawn with Pit
// Stop's rows. Upstream mkw-recomp draws the same registry with its own shell (ui/shell/view/shell_modpage.cpp); this
// is that renderer's job done in Pit Stop's look and navigation, written for it.
//
// The model: a stack of screens. A page with a sidebar shows its entries as rows that open them; a page or an entry
// with content is built into descriptors every frame it shows (ui_reg_build) and each descriptor becomes rows:
// sections are headings the cursor passes over, paragraphs are rows whose whole text is in the description pane,
// toggles, choices and ranges change with left / right, actions, buttons, cards and list items open with A, a list
// item with actions opens a screen of them, a text row opens the on-screen keyboard. What the player did goes back
// to the plugin by the descriptor's id (ui_reg_event) and its next build shows the result.
//
// A question a mod asks (ui_reg_ask) takes the mod screen over until it is answered; a page a mod asks to show
// (ui_reg_nav_take) opens the menu on it. Toasts and the notice of a mod whose page faulted are the menu's notices.
// Images and canvases are left out: this runtime gives plugins no textures yet (plugin.h).
#include "ui/menu/pit_mods.h"

#include "imgui.h"

extern "C" {
#include "platform/platform.h"
#include "ui/menu/menu.h"
#include "ui_ext.h"
#include "ui_text.h"
void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
}

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace {

enum { STACK = 8, ROWS_MAX = 240, TEXT_MAX = UI_TEXT_MAX, DOC_LINES = 120 };

enum class Kind { Sidebar, Content, Actions };

struct Screen {
    Kind kind;
    uint32_t owner;
    char page[UI_ID_MAX];      // the page
    char entry[UI_ID_MAX];     // Content of a sidebar entry: its id; "" the page's own content
    char item[UI_ID_MAX];      // Actions: the list item's id, and the content's serial it came from
    uint32_t content;
    char title[UI_TITLE_MAX];
    OptPitPage rows;
    bool opened;               // the content was built once on screen (UiBuildInfo.opened goes with the first)
};

struct Keyboard {
    bool up, shift;
    uint32_t serial;
    char item[UI_ID_MAX];
    char label[UI_TITLE_MAX];
    char text[TEXT_MAX];
    int max_bytes, max_chars;
    uint32_t rules;            // MKW_INPUT_*
    int row, col;
};

struct State {
    Screen stack[STACK];
    int depth;
    UiPass *pass;
    Keyboard kb;
    bool wanted;
    UiAsk ask;                 // the question on screen (token 0: none)
    OptPitPage ask_rows;
    // a list item's actions, copied when its screen opened (the pass is rebuilt every frame)
    char actions[UI_CHOICES][UI_TITLE_MAX];
    int n_actions;
} S;

uint32_t find_serial(uint32_t owner, uint32_t kind, const char *id, UiReg *out) {
    UiReg r;
    if (!ui_reg_find(owner, kind, id, &r)) return 0;
    if (out) *out = r;
    return r.serial;
}

// A sidebar entry, among its own page's (ui_reg_find matches an entry's id under any page: MKWMP has a "voice" entry
// on two pages).
uint32_t entry_serial(uint32_t owner, const char *page, const char *entry, UiReg *out) {
    static UiReg navs[UI_OWNER_NAVS];
    int n = ui_reg_list(MKW_UI_NAV_ITEM, owner, page, navs, UI_OWNER_NAVS);
    for (int i = 0; i < n; i++)
        if (!strcmp(navs[i].id, entry)) {
            if (out) *out = navs[i];
            return navs[i].serial;
        }
    return 0;
}

void push(const Screen &s) {
    if (S.depth == STACK) memmove(S.stack, S.stack + 1, sizeof(Screen) * (STACK - 1)), S.depth--;
    S.stack[S.depth++] = s;
}

Screen *top() { return S.depth ? &S.stack[S.depth - 1] : nullptr; }

void owner_name(uint32_t owner, char *out, size_t cap) {
    if (!ui_reg_owner_name(owner, out, cap)) snprintf(out, cap, "?");
}

// ---- building a content and turning its descriptors into rows
UiBuildInfo build_info(Screen &s, float scale) {
    char player[UI_TITLE_MAX];
    ui_ext_profile_name(player, sizeof player);
    static char player_kept[UI_TITLE_MAX];   // the pass copies it; kept for the call
    snprintf(player_kept, sizeof player_kept, "%s", player);
    UiBuildInfo info = {MKW_UI_HOST_GAME, scale, !s.opened, menu_lang(), player_kept};
    s.opened = true;
    return info;
}

const char *on_off(int v) { return menu_text(v ? UI_MENU_ON : UI_MENU_OFF); }

// A range's value shown with its format: the plugin's printf format with one double, checked to hold exactly one
// conversion of a double (a format from a plugin must not read what is not there).
void range_text(const UiItem &it, char *out, size_t cap) {
    const char *f = it.fmt;
    int convs = 0;
    bool ok = f && *f;
    for (const char *p = f; ok && *p; p++) {
        if (*p != '%') continue;
        if (p[1] == '%') { p++; continue; }
        const char *q = p + 1;
        while (*q && strchr("-+ #0123456789.", *q)) q++;
        if (!strchr("fgeFGE", *q)) ok = false;
        convs++;
        p = q;
    }
    if (ok && convs == 1) snprintf(out, cap, f, it.num);
    else snprintf(out, cap, "%g", it.num);
}

// The value a text row shows: its text, dots for a password.
void field_text(const UiItem &it, char *out, size_t cap) {
    if (it.style & MKW_INPUT_PASSWORD) {
        size_t n = 0;
        for (const char *p = it.value; *p && n + 4 < cap; p++)
            if ((*p & 0xc0) != 0x80) out[n++] = '*';
        out[n] = 0;
    } else {
        snprintf(out, cap, "%s", it.value);
    }
}

void open_keyboard(uint32_t serial, const UiItem &it) {
    Keyboard &k = S.kb;
    k = {};
    k.up = true;
    k.serial = serial;
    snprintf(k.item, sizeof k.item, "%s", it.id);
    snprintf(k.label, sizeof k.label, "%s", it.label);
    snprintf(k.text, sizeof k.text, "%s", it.value);
    k.max_bytes = it.ivalue > 0 && it.ivalue < TEXT_MAX ? it.ivalue : TEXT_MAX - 1;
    k.max_chars = it.hi > 0 ? (int)it.hi : 0;
    k.rules = it.style;
}

// A paragraph: cut to one line in its row, whole in the description pane under title (its section, or the page).
void text_row(const char *text, const char *title) {
    opt_pit_row({text, text, "", nullptr, nullptr, OptPitKind::Text, false, false, false, title && *title ? title : nullptr});
}

// One frame of a content's rows. Returns false when the content is gone (its page or entry was removed).
bool content_rows(Screen &s, float scale) {
    UiBuildInfo info = build_info(s, scale);
    int b = ui_reg_build(S.pass, s.content, &info);
    if (b != UI_BUILD_OK) return false;
    int n = 0;
    const UiItem *items = ui_pass_items(S.pass, &n);
    int rows = 0;
    const char *section = s.title;   // a paragraph's pane title: the section it is under, else the page
    for (int i = 0; i < n && rows < ROWS_MAX; i++) {
        const UiItem &it = items[i];
        bool locked = (it.flags & UI_ITEMF_DISABLED) != 0;
        char value[TEXT_MAX];
        int r = 0;
        switch (it.kind) {
        case UI_ITEM_SECTION:
            opt_pit_row({it.label, "", "", nullptr, nullptr, OptPitKind::Heading});
            if (it.label[0]) section = it.label;
            break;
        case UI_ITEM_TEXT:
        case UI_ITEM_BUSY:
            text_row(it.label, section);
            break;
        case UI_ITEM_TOGGLE:
            r = opt_pit_row({it.label, it.desc, on_off(it.ivalue), nullptr, nullptr, OptPitKind::Toggle, locked});
            if (r) ui_reg_event(s.content, it.id, UI_EV_VALUE, !it.ivalue, 0, nullptr);
            break;
        case UI_ITEM_CHOICE: {
            int cur = it.ivalue, last = it.n_names - 1;
            const char *name = cur >= 0 && cur <= last ? it.names[cur] : "";
            r = opt_pit_row({it.label, it.desc, name, nullptr, nullptr, OptPitKind::Stepper, locked || last < 0,
                             cur <= 0, cur >= last});
            if (r == 1 || r == -1) {
                int next = cur < 0 ? 0 : cur + r;
                if (next >= 0 && next <= last && next != cur) ui_reg_event(s.content, it.id, UI_EV_VALUE, next, 0, nullptr);
            }
            break;
        }
        case UI_ITEM_RANGE: {
            range_text(it, value, sizeof value);
            double step = it.step > 0 ? it.step : (it.hi - it.lo) / 20;
            r = opt_pit_row({it.label, it.desc, value, nullptr, nullptr, OptPitKind::Stepper, locked,
                             it.num <= it.lo, it.num >= it.hi});
            if (r == 1 || r == -1) {
                double next = fmin(it.hi, fmax(it.lo, it.num + r * step));
                if (next != it.num) ui_reg_event(s.content, it.id, UI_EV_VALUE, 0, next, nullptr);
            }
            break;
        }
        case UI_ITEM_TEXT_FIELD: {
            field_text(it, value, sizeof value);
            char desc[UI_TEXT_MAX * 2];
            snprintf(desc, sizeof desc, "%s%s%s%s%s", it.desc, it.desc[0] ? "\n\n" : "", it.fmt,
                     it.fmt[0] ? "\n\n" : "", menu_text(UI_PIT_MOD_EDIT_DESC));
            if (opt_pit_row({it.label, desc, value[0] ? value : it.desc, nullptr, nullptr, OptPitKind::Link, locked}) == 2)
                open_keyboard(s.content, it);
            break;
        }
        case UI_ITEM_ACTION:
            if (opt_pit_row({it.label, it.desc, it.value, nullptr, nullptr, OptPitKind::Link, locked}) == 2)
                ui_reg_event(s.content, it.id, UI_EV_ACTIVATE, 0, 0, nullptr);
            break;
        case UI_ITEM_BUTTON:
            if (opt_pit_row({it.label, it.desc, "", nullptr, nullptr, OptPitKind::Action, locked}) == 2)
                ui_reg_event(s.content, it.id, UI_EV_ACTIVATE, 0, 0, nullptr);
            break;
        case UI_ITEM_CARD:
            if (it.id[0]) {
                r = opt_pit_row({it.label, it.value, "", nullptr, nullptr, OptPitKind::Action, locked});
                if (r == 2) ui_reg_event(s.content, it.id, UI_EV_ACTIVATE, 0, 0, nullptr);
            } else {
                opt_pit_row({it.label, it.value, "", nullptr, nullptr, OptPitKind::Text, false, false, false, it.label});
            }
            break;
        case UI_ITEM_LIST_BEGIN:
            if (it.ivalue == 0 && it.value[0]) text_row(it.value, section);
            break;
        case UI_ITEM_LIST_ITEM: {
            char desc[UI_TEXT_MAX * 2];
            snprintf(desc, sizeof desc, "%s%s%s", it.desc, it.desc[0] && it.value[0] ? "\n\n" : "", it.value);
            const char *badge = nullptr;
            char badge_text[16];
            if (it.ivalue > 0) snprintf(badge_text, sizeof badge_text, "%d", it.ivalue), badge = badge_text;
            bool busy = (it.flags & UI_ITEMF_BUSY) != 0;
            r = opt_pit_row({it.label, desc, it.value, badge, nullptr,
                             it.n_names ? OptPitKind::Link : OptPitKind::Action, locked || busy});
            if (r == 2) {
                if (!it.n_names) {
                    ui_reg_event(s.content, it.id, UI_EV_ACTIVATE, 0, 0, nullptr);
                } else {   // its actions on a screen of their own
                    Screen a = {};
                    a.kind = Kind::Actions;
                    a.owner = s.owner;
                    a.content = s.content;
                    snprintf(a.item, sizeof a.item, "%s", it.id);
                    snprintf(a.title, sizeof a.title, "%s", it.label);
                    S.n_actions = it.n_names < UI_CHOICES ? it.n_names : UI_CHOICES;
                    for (int j = 0; j < S.n_actions; j++) snprintf(S.actions[j], sizeof S.actions[j], "%s", it.names[j]);
                    push(a);
                }
            }
            break;
        }
        case UI_ITEM_PROGRESS: {
            if (it.value[0]) snprintf(value, sizeof value, "%s", it.value);
            else if (it.num >= 0) snprintf(value, sizeof value, "%d %%", (int)lround(it.num * 100));
            else snprintf(value, sizeof value, "...");
            opt_pit_row({it.label, it.label, value, nullptr, nullptr, OptPitKind::Action, true});
            break;
        }
        case UI_ITEM_ASK: {   // a question inside the page: its text, then one row per answer
            opt_pit_row({it.label, it.value, "", nullptr, nullptr, OptPitKind::Heading});
            if (it.value[0]) text_row(it.value, it.label);
            for (int j = 0; j < it.n_names; j++)
                if (opt_pit_row({it.names[j], it.value, "", nullptr, nullptr, OptPitKind::Action}) == 2)
                    ui_reg_event(s.content, it.id, UI_EV_ACTIVATE, j, 0, nullptr);
            break;
        }
        case UI_ITEM_DOCUMENT: {   // a long text: one row per paragraph, each whole in the description pane
            uint32_t rev = 0;
            char *doc = ui_reg_doc_copy(ui_pass_owner(S.pass), it.id, &rev);
            int lines = 0;
            for (char *p = doc; p && *p && lines < DOC_LINES; lines++) {
                char *nl = strchr(p, '\n');
                if (nl) *nl = 0;
                if (*p) text_row(p, section);
                p = nl ? nl + 1 : p + strlen(p);
            }
            free(doc);
            break;
        }
        default:   // spacers, list ends, images and canvases (no textures here)
            continue;
        }
        rows++;
    }
    if (!rows) text_row(menu_text(UI_PIT_MOD_EMPTY), s.title);
    return true;
}

bool sidebar_rows(Screen &s) {
    UiReg page;
    if (!find_serial(s.owner, MKW_UI_PAGE, s.page, &page)) return false;
    static UiReg navs[UI_OWNER_NAVS];
    int n = ui_reg_list(MKW_UI_NAV_ITEM, s.owner, s.page, navs, UI_OWNER_NAVS);
    int shown = 0;
    for (int i = 0; i < n; i++) {
        if (navs[i].flags & MKW_UI_HIDDEN) continue;
        shown++;
        char badge[16];
        if (navs[i].badge > 0) snprintf(badge, sizeof badge, "%d", navs[i].badge);
        if (opt_pit_row({navs[i].title, "", "", navs[i].badge > 0 ? badge : nullptr, nullptr, OptPitKind::Link}) == 2) {
            Screen c = {};
            c.kind = Kind::Content;
            c.owner = s.owner;
            c.content = navs[i].serial;
            snprintf(c.page, sizeof c.page, "%s", s.page);
            snprintf(c.entry, sizeof c.entry, "%s", navs[i].id);
            snprintf(c.title, sizeof c.title, "%s", navs[i].title);
            push(c);
        }
    }
    if (page.build) {   // a sidebar page may also have content of its own: after its entries
        Screen own = s;
        own.kind = Kind::Content;
        own.content = page.serial;
        if (!content_rows(own, 1.0f)) return shown > 0;
        s.opened = own.opened;
    } else if (!shown) {
        text_row(menu_text(UI_PIT_MOD_EMPTY), s.title);
    }
    return true;
}

bool actions_rows(Screen &s) {
    if (!ui_reg_get(s.content, nullptr)) return false;
    if (opt_pit_row({menu_text(UI_PIT_MOD_OPEN), menu_text(UI_PIT_MOD_ACTIONS_DESC), "", nullptr, nullptr,
                     OptPitKind::Action}) == 2) {
        ui_reg_event(s.content, s.item, UI_EV_ACTIVATE, 0, 0, nullptr);
        pit_mods_back();
        return true;
    }
    for (int j = 0; j < S.n_actions; j++)
        if (opt_pit_row({S.actions[j], menu_text(UI_PIT_MOD_ACTIONS_DESC), "", nullptr, nullptr,
                         OptPitKind::Action}) == 2) {
            ui_reg_event(s.content, s.item, UI_EV_ACTIVATE, 1 + j, 0, nullptr);
            pit_mods_back();
            return true;
        }
    return true;
}

bool ask_rows(void) {
    UiAsk &a = S.ask;
    if (a.kind == UI_ASK_URL) {
        text_row(menu_text(UI_PIT_MOD_URL), a.title);
        text_row(a.text, menu_text(UI_PIT_MOD_URL));
        if (opt_pit_row({menu_text(UI_PIT_CLOSE), "", "", nullptr, nullptr, OptPitKind::Action}) == 2) {
            ui_reg_ask_answer(a.token, -1);
            a.token = 0;
        }
        return true;
    }
    if (a.text[0]) text_row(a.text, a.title);
    for (int j = 0; j < a.n_answers && j < UI_ANSWERS; j++)
        if (opt_pit_row({a.answers[j], a.text, "", nullptr, nullptr, OptPitKind::Action}) == 2) {
            ui_reg_ask_answer(a.token, j);
            a.token = 0;
            break;
        }
    return true;
}

// ---- the on-screen keyboard: four rows of keys, then Shift, Space, Delete and Done
const char *const KEYS[2][4] = {
    {"1234567890", "qwertyuiop", "asdfghjkl-", "zxcvbnm_.@"},
    {"!?#$%&*()+", "QWERTYUIOP", "ASDFGHJKL:", "ZXCVBNM,/="},
};
enum { KB_COLS = 10, KB_ROWS = 5, KB_SHIFT = 0, KB_SPACE = 1, KB_DELETE = 2, KB_DONE = 3 };

// A character the text row's rules let in (mkw_ui.h MKW_INPUT_*), as it is to be typed: a code's letters capitals.
int allowed(const Keyboard &k, char c) {
    if ((k.rules & MKW_INPUT_DIGITS) && !(c >= '0' && c <= '9')) return 0;
    if (k.rules & MKW_INPUT_NAME) {
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) return 0;
    }
    if (k.rules & MKW_INPUT_CODE) {
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) return 0;
    }
    return (unsigned char)c;
}

int chars_of(const char *t) {
    int n = 0;
    for (; *t; t++) n += (*t & 0xc0) != 0x80;
    return n;
}

void kb_type(Keyboard &k, char c) {
    int ch = allowed(k, c);
    if (!ch) return;
    if (k.rules & MKW_INPUT_CODE && ch >= 'a' && ch <= 'z') ch -= 'a' - 'A';
    size_t n = strlen(k.text);
    if ((int)n + 1 > k.max_bytes || (k.max_chars && chars_of(k.text) >= k.max_chars)) return;
    k.text[n] = (char)ch, k.text[n + 1] = 0;
}

void kb_delete(Keyboard &k) {
    size_t n = strlen(k.text);
    while (n && (k.text[n - 1] & 0xc0) == 0x80) n--;   // a whole UTF-8 character
    if (n) n--;
    k.text[n] = 0;
}

void kb_done(Keyboard &k) {
    ui_reg_event(k.serial, k.item, UI_EV_VALUE, 0, 0, k.text);
    k.up = false;
}

}  // namespace

// ---- pit_mods.h
int pit_mods_entries(PitModEntry *out, int max) {
    static UiReg regs[UI_REGS];
    int count = 0;
    int n = ui_reg_list(MKW_UI_TAB, UI_OWNER_ANY, nullptr, regs, UI_REGS);
    for (int i = 0; i < n && count < max; i++) {
        const UiReg &r = regs[i];
        if ((r.flags & MKW_UI_HIDDEN) || !r.page[0] || !find_serial(r.owner, MKW_UI_PAGE, r.page, nullptr)) continue;
        PitModEntry &e = out[count++];
        e.owner = r.owner;
        snprintf(e.page, sizeof e.page, "%s", r.page);
        snprintf(e.title, sizeof e.title, "%s", r.title);
        char mod[UI_ID_MAX];
        owner_name(r.owner, mod, sizeof mod);
        snprintf(e.description, sizeof e.description, menu_text(UI_PIT_MOD_TAB_DESC), r.title, mod);
    }
    n = ui_reg_list(MKW_UI_PAGE, UI_OWNER_ANY, nullptr, regs, UI_REGS);
    for (int i = 0; i < n && count < max; i++) {
        const UiReg &r = regs[i];
        if ((r.flags & MKW_UI_HIDDEN) || strcmp(r.id, "options")) continue;   // the mod's Options page (mkw_ui.h)
        PitModEntry &e = out[count++];
        e.owner = r.owner;
        snprintf(e.page, sizeof e.page, "%s", r.id);
        snprintf(e.title, sizeof e.title, "%s", r.title);
        char mod[UI_ID_MAX];
        owner_name(r.owner, mod, sizeof mod);
        snprintf(e.description, sizeof e.description, menu_text(UI_PIT_MOD_PAGE_DESC), mod);
    }
    return count;
}

void pit_mods_open(uint32_t owner, const char *page) {
    if (!page || !*page) return;
    char id[UI_ID_MAX];
    snprintf(id, sizeof id, "%s", page);
    char *entry = strchr(id, '/');
    if (entry) *entry++ = 0;
    UiReg r;
    if (!find_serial(owner, MKW_UI_PAGE, id, &r)) {
        rt_log("pit: a mod's page %s is not registered", page);
        return;
    }
    Screen s = {};
    s.owner = owner;
    snprintf(s.page, sizeof s.page, "%s", id);
    snprintf(s.title, sizeof s.title, "%s", r.title);
    if (r.variant == MKW_UI_LAYOUT_SIDEBAR_CONTENT) {
        s.kind = Kind::Sidebar;
        push(s);
        UiReg nav;
        if (entry && *entry && entry_serial(owner, id, entry, &nav)) {   // straight to the entry, over its sidebar
            Screen c = s;
            c.kind = Kind::Content;
            c.content = nav.serial;
            c.rows = {};
            snprintf(c.entry, sizeof c.entry, "%s", nav.id);
            snprintf(c.title, sizeof c.title, "%s", nav.title);
            push(c);
        }
    } else {
        s.kind = Kind::Content;
        s.content = r.serial;
        push(s);
    }
}

bool pit_mods_back(void) {
    if (S.kb.up) {
        S.kb.up = false;
        return true;
    }
    if (S.ask.token) {   // a question goes away unanswered (dismissed)
        ui_reg_ask_answer(S.ask.token, -1);
        S.ask.token = 0;
        return S.depth > 0;
    }
    if (S.depth) {
        Screen &t = S.stack[S.depth - 1];
        if (t.kind == Kind::Content) ui_reg_events_drop(t.content);
        S.depth--;
    }
    return S.depth > 0;
}

const char *pit_mods_title(void) {
    if (S.ask.token) return S.ask.title[0] ? S.ask.title : "";
    if (S.kb.up) return S.kb.label;
    Screen *t = top();
    return t ? t->title : "";
}

const char *pit_mods_parent(void) {
    static char name[UI_TITLE_MAX];
    if (S.depth >= 2) return S.stack[S.depth - 2].title;
    Screen *t = top();
    if (!t) return "";
    UiReg options;   // the mod as the player knows it: its Options page's title ("MKWMP"), else its folder's name
    if (strcmp(t->page, "options") && find_serial(t->owner, MKW_UI_PAGE, "options", &options) && options.title[0]) {
        snprintf(name, sizeof name, "%s", options.title);
        return name;
    }
    if (!ui_reg_owner_name(t->owner, name, sizeof name)) return "";
    return name;
}

OptPitPage *pit_mods_page(void) {
    static OptPitPage none;
    if (S.ask.token) return &S.ask_rows;
    Screen *t = top();
    return t ? &t->rows : &none;
}

bool pit_mods_rows(const OptPitInput &in, bool next, float scale) {
    (void)in, (void)next;
    if (!S.pass && !(S.pass = ui_pass_new())) return false;
    if (S.ask.token) return ask_rows();
    for (int guard = 0; guard < STACK; guard++) {
        Screen *t = top();
        if (!t) return false;
        bool ok = t->kind == Kind::Sidebar ? sidebar_rows(*t)
                : t->kind == Kind::Actions ? actions_rows(*t)
                                           : content_rows(*t, scale);
        if (ok) return S.depth > 0;
        S.depth--;   // its page or entry went away: the one below shows
    }
    return false;
}

bool pit_mods_keyboard_up(void) { return S.kb.up; }

void pit_mods_keyboard_draw(float x, float y, float width, float scale, const OptPitInput &in, bool next) {
    Keyboard &k = S.kb;
    if (!k.up) return;
    // what the physical keyboard typed (the PC): printable characters, Backspace, Enter
    ImGuiIO &io = ImGui::GetIO();
    for (int i = 0; i < io.InputQueueCharacters.Size; i++) {
        ImWchar c = io.InputQueueCharacters[i];
        if (c >= 32 && c < 127) kb_type(k, (char)c);
    }
    io.InputQueueCharacters.resize(0);
    if (ImGui::IsKeyPressed(ImGuiKey_Backspace)) kb_delete(k);
    if (ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false) || next) {
        kb_done(k);
        return;
    }
    // the cursor: up / down rows, left / right keys (in.adjust carries left and right on Pit Stop's rows)
    k.row = (k.row + in.move + KB_ROWS) % KB_ROWS;
    int cols = k.row == KB_ROWS - 1 ? 4 : KB_COLS;
    if (k.col >= cols) k.col = cols - 1;
    k.col = (k.col + in.adjust + cols) % cols;
    if (in.clear) kb_delete(k);

    ImDrawList *dl = ImGui::GetWindowDrawList();
    float s = scale, gap = 8 * s, key_h = 62 * s, fs = 30 * s;
    float key_w = (width - gap * (KB_COLS - 1)) / KB_COLS;
    // the text so far, in the box of a selected row
    ImVec2 p(x, y), end(x + width, y + key_h);
    dl->AddRectFilled(p, end, kPitNavy, 7 * s);
    dl->AddRect(p, end, kPitFocus, 7 * s, 0, 2 * s);
    char shown[TEXT_MAX + 2];
    if (k.rules & MKW_INPUT_PASSWORD) {
        int n = chars_of(k.text);
        for (int i = 0; i < n && i < TEXT_MAX; i++) shown[i] = '*';
        shown[n < TEXT_MAX ? n : TEXT_MAX] = 0;
    } else {
        snprintf(shown, sizeof shown, "%s", k.text);
    }
    size_t len = strlen(shown);
    if (len + 1 < sizeof shown) shown[len] = '_', shown[len + 1] = 0;   // where the next character goes
    dl->AddText(ImGui::GetFont(), fs, ImVec2(p.x + 20 * s, p.y + (key_h - fs) * 0.5f), kPitWhite, shown);
    y += key_h + gap * 2;
    int pressed_row = -1, pressed_col = -1;
    for (int row = 0; row < KB_ROWS; row++) {
        int ncols = row == KB_ROWS - 1 ? 4 : KB_COLS;
        float w = row == KB_ROWS - 1 ? (width - gap * 3) / 4 : key_w;
        for (int col = 0; col < ncols; col++) {
            ImVec2 a(x + col * (w + gap), y + row * (key_h + gap)), b(a.x + w, a.y + key_h);
            bool focus = row == k.row && col == k.col;
            ImGui::SetCursorScreenPos(a);
            ImGui::PushID(row * 16 + col);
            bool clicked = ImGui::InvisibleButton("##key", ImVec2(w, key_h));
            bool hover = ImGui::IsItemHovered();
            ImGui::PopID();
            if (clicked) k.row = row, k.col = col, pressed_row = row, pressed_col = col;
            dl->AddRectFilled(a, b, focus ? kPitFocus : hover ? IM_COL32(34, 67, 120, 255) : kPitNavy, 7 * s);
            dl->AddRect(a, b, focus ? kPitFocus : kPitLine, 7 * s);
            char label[64];
            if (row < KB_ROWS - 1) {
                char c = KEYS[k.shift][row][col];
                label[0] = c, label[1] = 0;
                if (!allowed(k, c)) {   // a key the row's rules leave out: shown dim
                    ImVec2 t = ImGui::GetFont()->CalcTextSizeA(fs, FLT_MAX, 0, label);
                    dl->AddText(ImGui::GetFont(), fs, ImVec2(a.x + (w - t.x) * 0.5f, a.y + (key_h - t.y) * 0.5f),
                                kPitLine, label);
                    continue;
                }
            } else {
                static const UiTextId names[4] = {UI_PIT_KB_SHIFT, UI_PIT_KB_SPACE, UI_PIT_KB_DELETE, UI_PIT_KB_DONE};
                snprintf(label, sizeof label, "%s", menu_text(names[col]));
            }
            ImVec2 t = ImGui::GetFont()->CalcTextSizeA(fs, FLT_MAX, 0, label);
            dl->AddText(ImGui::GetFont(), fs, ImVec2(a.x + (w - t.x) * 0.5f, a.y + (key_h - t.y) * 0.5f),
                        focus ? kPitInk : kPitWhite, label);
        }
    }
    float hint_y = y + KB_ROWS * (key_h + gap) + gap;
    dl->AddText(ImGui::GetFont(), 20 * s, ImVec2(x, hint_y), kPitIce, menu_text(UI_PIT_KB_HINT), nullptr);
    if (in.select) pressed_row = k.row, pressed_col = k.col;
    if (pressed_row < 0) return;
    if (pressed_row < KB_ROWS - 1) {
        kb_type(k, KEYS[k.shift][pressed_row][pressed_col]);
    } else {
        switch (pressed_col) {
        case KB_SHIFT: k.shift = !k.shift; break;
        case KB_SPACE: if (!(k.rules & (MKW_INPUT_NAME | MKW_INPUT_CODE | MKW_INPUT_DIGITS))) kb_type(k, ' '); break;
        case KB_DELETE: kb_delete(k); break;
        case KB_DONE: kb_done(k); break;
        }
    }
}

bool pit_mods_tick(void) {
    // a page a mod asked to show: "" goes back, "core:" pages are the runtime's (not routed here yet)
    uint32_t owner = 0;
    char id[UI_ID_MAX];
    while (ui_reg_nav_take(&owner, id)) {
        if (!id[0]) {
            pit_mods_back();
        } else if (!strncmp(id, UI_CORE_PREFIX, strlen(UI_CORE_PREFIX))) {
            rt_log("pit: a mod asked for the runtime's page %s: not routed in Pit Stop", id);
        } else {
            pit_mods_open(owner, id);
            S.wanted = true;
        }
    }
    // toasts: the menu's notice line, once each
    static UiReg toasts[UI_OWNERS * UI_OWNER_TOASTS];
    int n = ui_reg_list(MKW_UI_TOAST, UI_OWNER_ANY, nullptr, toasts, (int)(sizeof toasts / sizeof *toasts));
    for (int i = 0; i < n; i++) {
        if (toasts[i].flags & MKW_UI_HIDDEN) continue;
        menu_notice(toasts[i].text[0] ? toasts[i].text : toasts[i].title,
                    toasts[i].seconds > 0 ? (int)ceilf(toasts[i].seconds) : 5);
        ui_reg_remove_serial(toasts[i].serial);
    }
    UiNotice notice;
    while (ui_reg_notice_take(&notice)) {
        char line[256];
        snprintf(line, sizeof line, menu_text(UI_PIT_MOD_STOPPED), notice.mod);
        menu_notice(line, 8);
        rt_log("pit: mod %s: %s", notice.mod, notice.detail);
    }
    // the oldest question takes the mod screen until it is answered
    if (!S.ask.token) {
        UiAsk a;
        if (ui_reg_ask_peek(&a)) {
            S.ask = a;
            S.ask_rows = {};
            S.wanted = true;
        }
    }
    return S.wanted;
}

bool pit_mods_wanted(void) {
    bool w = S.wanted;
    S.wanted = false;
    return w;
}

bool pit_mods_test_open(const char *spec) {
    char mod[UI_ID_MAX], page[UI_ID_MAX * 2];
    const char *colon = spec ? strchr(spec, ':') : nullptr;
    if (!colon || colon == spec || (size_t)(colon - spec) >= sizeof mod) return false;
    snprintf(mod, sizeof mod, "%.*s", (int)(colon - spec), spec);
    snprintf(page, sizeof page, "%s", colon + 1);
    for (uint32_t owner = 1; owner < UI_OWNERS; owner++) {
        char name[UI_ID_MAX];
        if (!ui_reg_owner_name(owner, name, sizeof name) || strcmp(name, mod)) continue;
        S.depth = 0;
        S.kb.up = false;
        pit_mods_open(owner, page);
        S.wanted = S.depth > 0;
        return S.depth > 0;
    }
    rt_log("pit: test: no open mod named %s", mod);
    return false;
}
