// What the mods' plugins register through the "ui" extension (plugin/ui_ext.c, ui/shell/registry), drawn in Pit Stop
// (pit_mods.cpp): their pages as Pit Stop screens of rows, their questions over them, their toasts and fault notices
// as the menu's notices. pit_stop.cpp lists the entries on its All Settings screen and hands one screen to this file.
#pragma once
#include <stdint.h>

#include "ui/menu/option_rows.h"

extern "C" {
#include "registry.h"
}

struct PitModEntry {
    uint32_t owner;
    char page[UI_ID_MAX];     // the page to open
    char title[UI_TITLE_MAX];
    char description[256];
};
// The mods' overlay tabs (their in-game pages: "Online") and Options pages, for All Settings. Returns how many.
int pit_mods_entries(PitModEntry *out, int max);

// The mod screen's stack: opens owner's page (or "page/entry" for one of its sidebar's entries) over what it shows.
void pit_mods_open(uint32_t owner, const char *page);
// One step back: the keyboard, a list item's actions, a sidebar entry, a page. false when the stack is empty: Pit Stop
// leaves the mod screen.
bool pit_mods_back(void);
const char *pit_mods_title(void);
// The breadcrumb under the title: the screen below on the stack ("MKWMP" over its Profile); "" at the bottom (Pit Stop
// says All Settings).
const char *pit_mods_parent(void);
// The page of rows the mod screen's top shows now (its own cursor and scroll, one per stack entry).
OptPitPage *pit_mods_page(void);
// The mod screen's rows, between Pit Stop's opt_pit_begin and opt_pit_end. in: this frame's navigation; next: the
// shoulder button that finishes the keyboard. scale: Pit Stop's (1 at 1080 lines). Returns false when the stack
// emptied (a page went away): Pit Stop leaves the mod screen.
bool pit_mods_rows(const OptPitInput &in, bool next, float scale);
// The on-screen keyboard, drawn over the rows while a text row is edited; true while it is up (it takes the input).
bool pit_mods_keyboard_up(void);
void pit_mods_keyboard_draw(float x, float y, float width, float scale, const OptPitInput &in, bool next);

// Every frame the overlay runs, menu open or not (menu.cpp): a page a mod asked to show, its toasts, the notice of a
// mod whose page faulted. Returns true when a mod asked for its page or a question is waiting: the menu opens on
// the mod screen (pit_mods_wanted says so once).
bool pit_mods_tick(void);
bool pit_mods_wanted(void);
// The menu's test hook (menu.cpp MKW_MENU_TEST_MODS): shows spec, "<mod>:<page>[/<entry>]" (the mod's folder name), on
// an empty stack. false when no open mod has that name or the page is not registered.
bool pit_mods_test_open(const char *spec);
