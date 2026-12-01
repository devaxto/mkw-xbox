// Registers the console build with the placeholder's "Build on this PS5" screen (build.h Ps5BuildEngine): linked into
// the placeholder title only, with the rest of ps5build/ and its toolchain (tools/ps5/build_game.py --builder).
#include "build.h"

static const Ps5BuildEngine engine = {ps5build_game, ps5build_find_game};

__attribute__((constructor)) static void register_engine(void) { ps5_build_engine = &engine; }
