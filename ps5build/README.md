# ps5build

The code half of a PS5 game build in one process, as the "Build on this PS5" button will run it in a title: ExeFS
in, `eboot.bin` out, with nothing written in between. It does what `tools/ps5/prepare_ps5.py`'s `generate`,
`compile` and `link` steps do on the PC, from a kit made out of the same PS5 builder bundle, so the two `eboot.bin`
files can be compared byte for byte. The plan and the measurements are in
[docs/ps5/on-console-build.md](../docs/ps5/on-console-build.md).

1. **Lift.** `rlift gen` ([rlift/](../rlift/README.md)) with a sink (`rlift/gen.h`): each chunk goes to the
   compile queue as soon as it is made, so lifting and compiling overlap.
2. **Compile.** clang's cc1 in this process on N threads, memory to memory: the source is a remapped file and the
   object comes back through `CompilerInstance::setOutputStream`. No clang change. `modules.c` (the game tables) is
   written by `rlift/glue.c` and compiled the same way, with `layout.h` and `patches.h` served from memory.
3. **Link.** lld in this process, relocatable then final, with inputs and outputs in memory
   (`tools/ps5/ps5_llvm-lld-memory-files.patch`).
4. **PS5 module and SELF** with [ps5link/](../ps5link/README.md), written as `OUT/eboot.bin`.
5. **Shaders** (`ps5build_shaders`): every program out of the RomFS and ExeFS, translated by `sm86/native/` and
   compiled by shaderc in memory, packed as `spirv.nup`.

Why memory: the code half passes ~0.9 GB of C, ~360 MB of objects and two ~330 MB link outputs between its steps,
and a PS5 title's disk writes are slow for many files. `ps5build_game` (install.c) wraps both halves into the whole
build from a dump on the console, used in place. Not done yet: a `.nup` dump (the runtime would have to merge its
update over the base to play it in place), and the button in the placeholder.

```bash
uv run ps5build/kit.py --bundle build/ps5-game --out build/ps5build/kit
uv run ps5build/check.py --bundle build/ps5-game --exefs game/exefs
```

| File | Contents |
| --- | --- |
| `build.c`, `build.h` | `ps5build_run`: the four steps above, with progress lines and timings |
| `compile.cpp`, `compile.h` | `cc1_compile`: one C file to one object in memory, by cc1 in this process (thread-safe) |
| `link.cpp`, `link.h` | `lld_link` and the in-memory file registry around lld's ELF driver |
| `shaders.c` | `ps5build_shaders`: the shader half, RomFS + ExeFS to `spirv.nup` as `prepare_ps5.py`'s `shaders` step makes it: extraction, the native translator (`sm86/native/`, driver mode), shaderc (Vulkan 1.3, `-O`) on N threads, then one package of `<key>.spv`, `<key>.cs.spv` and `<key>.res.json` |
| `extract.c`, `extract.h` | `tools/shaders/extract.py` in C: every program of `romfs/Shader/*.zs`, `Effect/`, `Layout/`, `Lib/` and the ExeFS's NSO images (zstd, SARC, BNSH, BAHS, NDSR), from a folder or a `.nup` |
| `hooks.c` | Weak hooks of lld (`llvm::parallel::threadIndex`'s TLS init) and zstd (tracing) that no console module defines, kept through `--gc-sections`, so no null import is left |
| `placeholder.py` | Builds the placeholder title with the builder in it (`engine.c`, the toolchain) and its kit in `builder/kit`: what a player without a PC installs; `--version` and `--release` are how `tools/ps5/release_ps5.py` makes the release's |
| `engine.c` | Registers the build with the placeholder's "Build on this PS5" screen (`ps5_build_engine`, set before main): linked into the placeholder title only, so the game's eboot carries no compiler |
| `install.c` | `ps5build_game`: a whole build from a dump on the console into a title folder: finds the game as the runtime does (`updates/<version>/` first), checks the RomFS, runs both halves, writes `mkw.sym`, `pitstop-game.id`, `pitstop-runtime.json`, `seq_nodes*.tsv` and `pitstop-game-dirs.txt` (the dump is used in place), then renames `spirv.nup` and last `eboot.bin` into place |
| `nup.c`, `nup.h` | NUP v1: the reader of `tools/ps5/nup_reader.py` (base package and updates, raw or zstd, SHA-256 checked) and the flat writer of `nup_writer.py` (`spirv.nup`) |
| `main.c` | `ps5build KIT EXEFS OUT` (the code half), `ps5build shaders ROMFS EXEFS OUT.nup` (the shader half) and `ps5build game KIT DUMP TITLE_DIR` (both, installed): the same code as a command on the PC |
| `kit.py` | Makes the kit from a builder layout: cc1 and lld argument templates (`{kit}` = the kit's folder), the headers, link inputs, SDK stubs and patch tables they name (`--release`: without the checkout's `build/seq_nodes*.tsv`) |
| `build_host.py` | Builds `build/ps5build/ps5build` for the PC against the system's clang 21 libraries and lld's (`--lld` builds those from the patched source) |
| `check.py` | Builds `eboot.bin` both ways, the console build's and the PC builder's, and compares them |
