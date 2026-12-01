# rlift

`rlift`, a C port of the generator (`recomp/gen.py` and the modules it uses), so the PS5 can lift its own game
files without CPython or numpy. It is the lift step of the "Build on this PS5" plan in
[docs/ps5/on-console-build.md](../docs/ps5/on-console-build.md).

The Python stays the reference. Every stage is checked against it on a real ExeFS with `check.py`, and the finished
port must write byte-identical C, so nothing changes for the PC build or the objects. Same code, same licence
history: `recomp/` came from totk-pc-recomp and LAS Recomp, both MIT (see `recomp/README.md` and its `LICENSE.*`
files). It has a top-level folder of its own because `recomp/` holds files only.

Status (01/12/2026): **the port is complete for the PC/PS5 builder's lift**. `rlift gen` writes a tree
byte-identical to `recomp/gen.py`'s (every C file, `patches.h`, the layout files, and the manifests apart from their
timings) for MKW 1.0.0 (358 files, 891 MB) and 1.8.0 (395 files), with the builder's options
(`--guest-layout ps5-high144 --patches recomp/patches-mkw*.txt`).

| | Python (16 processes) | `rlift gen` (16 threads) |
| --- | --- | --- |
| 1.0.0 | 66 s wall, 650 CPU s | 10.9 s wall, 145 CPU s |
| 1.8.0 | 56 s wall, 668 CPU s | 13.8 s wall, 183 CPU s |

Not ported yet, and refused rather than silently ignored:
- mods (`mods/<mod>/mod.json` next to the ExeFS) and `--image`
- `span` lines in the patch table
- the non-default options (`--limit`, `--chunk-*`, `--reg-locals`, `--reg-loop-weight`, `--no-callee-saved-trust`,
  `--all-loop-barriers`)
- the manifest's `unsupported_census`, which is written empty (neither version has an unsupported instruction)

```bash
uv run rlift/check.py --exefs game/exefs
```

```bash
build/rlift/rlift gen --exefs game/exefs --out build/lift-native --guest-layout ps5-high144 --patches recomp/patches-mkw.txt
```

```bash
diff -rq build/lift-ref build/lift-native
```

The last two compare the whole output with a Python generation in `build/lift-ref`. The manifests differ only in
their timings and written counts.

| File | What it does |
| --- | --- |
| `nso.c`, `nso.h` | NSO loader (`recomp/nso.py`): LZ4 block segments, image, MOD0, dynamic section, symbols, RELA/JMPREL/RELR relocations |
| `module.c`, `module.h` | A module at its guest base (`recomp/module.py`): `.text` words, function seeds from `.eh_frame_hdr`, exported functions and RELATIVE relocations; the placements and module bases (`recomp/layout.py`) |
| `discover.c`, `discover.h` | Function discovery, size estimates and chunk partition (`discover()`, `estimate_sizes()`, `partition()` in `recomp/gen.py`) |
| `lifter.c`, `lifter.h` | One AArch64 instruction to C (`recomp/lifter.py`, `simd='c'`): integer, memory, branches, system; `lift()` turns an unsupported encoding into the `rt_udf` trap with lifter.py's message |
| `simd_c.c` | FP / AdvSIMD / crypto / CRC32 to C over `runtime/simd.h` (`recomp/simd_c.py`) |
| `lift_util.c`, `lift_util.h` | The per-instruction string arena, the "unsupported" escape and lifter.py's formatting helpers, shared by `lifter.c` and `simd_c.c` |
| `flags.c`, `flags.h` | Function-local NZCV (`recomp/flags.py`): each instruction's flag effect, the plan (which form a read uses, which definitions pack `F.nz`, what a tail exit publishes) and the rewrite of its C onto `Flags F` |
| `regs.c`, `regs.h` | Function-local registers (`recomp/regs.py`): the most used registers in locals, the dirty-register flow for spills, and the rewrite of the C onto them; register sets are bit masks (SP = bit 31) |
| `jumptables.c`, `jumptables.h` | Jump tables for computed `br` (`recomp/jumptables.py`): the symbolic path executor, function-wide facts, path conditions and candidate enumeration, landing pads from `.eh_frame` LSDAs, the per-function table/fact fixpoint. Expressions are nodes created where the Python creates tuples, so its identity checks (`is_not`) behave the same; equality is a separate deep compare |
| `loops.c`, `loops.h` | Which loop back edges keep the compiler barrier (`recomp/loops.py`): the instruction decoder, the call-free cycles and the must-forward analysis of addresses |
| `patches.c`, `patches.h` | The code patch table (`recomp/patches.py`): `set`, `site` and `spin` lines, the original-word checks, `patches.h`, the per-module views |
| `emitter.c`, `emitter.h` | One function's C (`gen.py` `Emitter.function`: scan, flow, flag plan, patched sites, spin gates, loop barriers, register plan), setjmp owners, `chunk_text`, `table_text` |
| `gen.c` | `rlift gen`: `gen.py`'s `generate()`: layout files, `patches.h`, discovery and partition per module, chunks emitted on threads (largest first), function tables, stale chunks removed, manifests |
| `graph.h` | A function's successor lists, as gen.py's `succ` |
| `strbuf.c`, `strbuf.h` | A growable string and `str.replace` |
| `replay.c` | `rlift replay`: reruns flag and register plans recorded from a Python emission and compares every result |
| `gen.h` | `gen_main` as a library, and `gen_set_sink`: every output file handed to a callback instead of written (the console build compiles the chunks from memory, [ps5build/](../ps5build/README.md)) |
| `glue.c`, `glue.h` | `module_glue`: `modules.c`, the game tables, as `tools/build/build.py`'s `module_glue` writes it for the PS5 (identical for 1.0.0 and 1.8.0; `rlift glue GENERATED EXEFS VERSION`), with [ps5link/](../ps5link/README.md)'s SHA-256 |
| `main.c` | The `rlift` command: for now, dump commands per stage (`nso`, `layout`, `seeds`, `discover`, `lift`) `replay` and `jt`; `gen`, the generator; `glue`, `modules.c` |
| `build.py` | Builds `build/rlift/rlift` with the host clang (`-Wall -Wextra -Werror`), with `ps5link/sha256.c` |
| `check.py` | Runs each stage in Python and in `rlift` on an ExeFS and reports the first difference (`--stages`, `--modules`); `lift` streams every `.text` word of both; `plans` emits every `--sample`-th function with gen.py's Emitter, records each flags.py/regs.py call (`build/rlift/plans-<module>.txt`) and has `rlift replay` it |
