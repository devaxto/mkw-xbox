// "Build on this PS5" in the Pit Stop placeholder (ps5_build_ui.cpp): a folder picker for the player's dump on the
// console, a confirmation, then the whole build (ps5build/install.c) on a thread with its progress. Only with
// ps5build/engine.c linked in (the placeholder with the builder) and its kit in the title; otherwise ps5_build_init says
// why not.
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Once, with the title folder (/app0): finds the kit (<root>/builder/kit). 1 if a build can be offered, else 0 with why.
int ps5_build_init(const char *root_dir, char *why, size_t why_cap);
// 1 while the builder's screens are up (picker, confirm, build, result): the placeholder then draws them instead.
int ps5_build_active(void);
// Opens the picker.
void ps5_build_open(void);
// Draws the builder's screens inside the placeholder's card (ImGui, width of the card's content).
void ps5_build_draw(float scale);
// One frame of input: pressed = buttons newly down (1 << PAD_*), held = buttons down, confirm/back the face buttons
// (east_confirm is ignored: the DualSense labels decide). Returns 1 when the player asked to leave the title (after a finished build).
int ps5_build_input(uint32_t pressed, uint32_t held, int32_t ly, int east_confirm);

#ifdef __cplusplus
}
#endif
