# sm86

Translator of the game's shaders (Ampere SM86 SASS) to SPIR-V, offline.

| Folder | Contents |
|---|---|
| [native/](native/README.md) | C11 decoder and thread-safe SM86 → GLSL/reflection library, folder CLI and PC verification binding; no NVIDIA specification needed |
| [decode/](decode/README.md) | Specification-driven reference decoder for local comparison (`SM86_DECODER=spec`) |
| [spec/](spec/README.md) | Builds that specification on this machine from NVIDIA's `nvdisasm` (never versioned nor shipped) |
| [translate/](translate/README.md) | SM86 → GLSL → SPIR-V translator |
