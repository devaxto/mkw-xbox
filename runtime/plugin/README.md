# runtime/plugin

Native plugins: shared libraries a mod ships in its `plugin/` folder (`mods/<mod>/plugin/*.so` on Linux, `*.dll` on
Windows), loaded at start when the player has the mod enabled on the Mods page (or with `--mod <name>`), before the
game code loads. The API is generic: overrides by symbol and by guest address, a callback once the game is loaded,
calls into guest code, notices and a drawing of its own over the picture; what a plugin does with them is its own
business, and nothing of it lives in this repo. The software keyboard's number pad is the runtime's
(`ui/menu/text_entry.h`), so a plugin needs no text entry of its own.

A plugin can also be linked into the executable instead: `build.py --plugin DIR` (Linux) or
`tools/ps5/build_game.py --plugin DIR`, the only way on PS5, which loads no libraries. The folder holds the plugin's
sources as its library build would compile them (or a `plugin.list` naming the mod, its sources and its own `cflags=` /
`cxxflags=`, for a plugin whose folder also holds another platform's files); `tools/build/plugin_glue.py` builds it into one object whose only
global name is its `mkw_plugin_init`, renamed per folder, so its own names never meet the runtime's. A linked plugin
stands for the mod of its folder's name (`mods/<name>`, created if missing, and its settings), gets the same table
and starts first, before the Mods page's libraries, whatever that page says: the build chose it. On PS5 it is told
by `MKW_PS5_NATIVE`; a plugin that declines is logged (there is no message box).

| File | What it is |
|---|---|
| `mkw_plugin.h` | The API, version 6, upstream mkw-recomp's header (27dd4f0f): versions 1 to 4 as before; 5 (textures, the overlay's own triangles, input capture, key state, faults, the game's picture) and 6 (the in-game menu's settings for a plugin's page, the menu's redirect, the hacks lock) have their entries in the table, NULL where this runtime does not offer them yet (a plugin checks each before use; only `extension` is filled); then `extension`, the named extensions (`mkw_ui.h`). The one header a plugin includes (it links against nothing of mkw-recomp) |
| `mkw_ui.h` | The `ui` extension, version 1 (upstream mkw-recomp's, 27dd4f0f): the header a plugin with pages includes (it brings `mkw_plugin.h`). `MkwUiApi`, got with `MkwPluginApi.extension("ui", 1)` in the game or through the optional export `mkw_ui_init`: a mod's pages (with a sidebar), its Options page, overlay tabs, home items, toasts, questions, documents and catalogs of its texts, registered by id and built as descriptors (sections, text, toggle / choice / range / text / action rows, buttons, cards, lists, images, a canvas); the runtime lays them out and draws them in its look, here Pit Stop's |
| `ui_ext.c`, `ui_ext.h` | That extension's runtime side (upstream's, 27dd4f0f): one `MkwUiApi` per plugin library, every struct read by its size and every id and string checked before it reaches the registry (`ui/shell/registry/registry.c`). The game's load point is `plugin.c` (`extension` and, after `mkw_plugin_init`, a library's `mkw_ui_init`); the start screen's is not wired in this fork yet. Also what the later entries reach of the system: the mod's data folder, an address handed to `plat_open_url` (the console's browser on the PS5), the clipboard, a welcome step's "shown once" per player, and the mod's catalogs (`mod_text.c`). Images and canvases have no textures yet (`plugin_texture_create` answers 0: plain colour). Test: `tests/runtime/test_ui_registry.py` |
| `mod_text.c`, `mod_text.h` | A mod's own texts (upstream's, 27dd4f0f): the catalogs it ships as `mods/<mod>/i18n/<lang>.json`, read the first time a text is asked for in a language and looked up along the chain menu language, base language, `en`; every file, entry and text bounded where it enters. Test: `tests/runtime/test_ui_registry.py` |
| `plugin_overlay.cpp` | The plugins' drawings over the picture (`overlay_set`, `overlay_show`): rectangles and text on ImGui's background list in the menu overlay's frame, under the menu, the number pad and the notices |
| `mod_page_ui.cpp`, `mod_page_ui.h` | A mod's page (`MkwPage`) drawn with ImGui: headings, text, notes, checkboxes, text fields, choices, sliders, buttons, lists with buttons per row, columns, greyed-out sections; bound to the mod's settings. Used by the start screen's options page (`ui/launcher/mod_page.cpp`) and the mods' tabs of the in-game menu's settings (`settings_tab`, `ui/menu/settings_tabs.cpp`) |
| `mod_settings.c`, `mod_settings.h` | A mod's settings per player: `<player folder>/mod-settings/<mod>.ini`, one `key=value` per line, written atomically. The store behind the API's `setting_get` / `setting_set` (version 2) and the options page's widgets (`ui/launcher/mod_page.cpp`); outside the mod's folder, so updating or importing the mod again keeps them. Test: `tests/runtime/test_mod_settings.py` |
| `plugin.c`, `plugin.h` | The loader: each enabled mod's `plugin/` libraries, their `mkw_plugin_init`, the API table, the game-loaded callbacks, and first the plugins linked in (`rt_plugins_linked`). A plugin that declines or fails to load is logged and shown to the player in a box (logged only on PS5) |

How the hooks reach the game: an override by symbol goes in as the loader binds the modules (`core/boot/loader.c`,
the game's own definition kept as its original); an override by address empties the function's slot of the dispatch
table (`cpu/dispatch.c` `rt_dispatch_override`), so every indirect call to it lands in the plugin, while direct calls
inside translated code stay direct. The test is `tools/plugin/probe.sh` (`build/mkw --probe-plugin`).
