# runtime/ui/shell

What the plugins' `ui` extension (`runtime/plugin/mkw_ui.h`, `ui_ext.c`) registers, from upstream mkw-recomp's native UI
(27dd4f0f). Upstream draws it with its own shell (start screen, home, overlay); in this fork Pit Stop's menu draws it
(`ui/menu`), so only the registry is here.

| Folder | Contents |
|---|---|
| [registry/](registry/README.md) | The registry and its build pass, plain C without any UI library: pages, tabs, home items, toasts, questions and documents by owner, a page built into descriptors on request, the player's input fed back by id, every plugin callback run under `plat_guard_run` |
