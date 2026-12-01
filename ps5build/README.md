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

Why memory: a PS5 title writes its disk at about 1.5 MiB/s, and the code half passes ~0.9 GB of C, ~360 MB of
objects and two ~330 MB link outputs between its steps. Not done yet: the null-import check after the final link
and `mkw.sym`, which `prepare_ps5.py` makes; the title around it.

```bash
uv run ps5build/kit.py --bundle build/ps5-game --out build/ps5build/kit
uv run ps5build/check.py --bundle build/ps5-game --exefs game/exefs
```

| File | Contents |
| --- | --- |
| `build.c`, `build.h` | `ps5build_run`: the four steps above, with progress lines and timings |
| `compile.cpp`, `compile.h` | `cc1_compile`: one C file to one object in memory, by cc1 in this process (thread-safe) |
| `link.cpp`, `link.h` | `lld_link` and the in-memory file registry around lld's ELF driver |
| `main.c` | `ps5build KIT EXEFS OUT`: the same code as a command on the PC |
| `kit.py` | Makes the kit from a builder layout: cc1 and lld argument templates (`{kit}` = the kit's folder), the headers, link inputs, SDK stubs and patch tables they name |
| `build_host.py` | Builds `build/ps5build/ps5build` for the PC against the system's clang 21 libraries and lld's (`--lld` builds those from the patched source) |
| `check.py` | Builds `eboot.bin` both ways, the console build's and the PC builder's, and compares them |
