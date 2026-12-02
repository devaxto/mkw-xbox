// modules.c, the game code's tables (tools/build/build.py's module_glue for the PS5 build), in C. See glue.c.
#pragma once
#include <stddef.h>

// mods: the module names in layout order (layout.json); version: RtGame.version (100: 1.0.0, 180: 1.8.0).
// Returns malloc'd text, or NULL with a message in err.
char *module_glue(const char *const *mods, int nmods, const char *exefs, int version, char *err, size_t errn);
