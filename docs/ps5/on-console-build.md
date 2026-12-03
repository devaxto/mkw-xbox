# Building on the console

Goal: a homebrew app that turns the player's **own** game dump into a playable PS5 title on the console itself, for
any static recompilation that targets the PS5. No PC needed. The builder knows nothing about any one game: each
recomp project ships a *recipe* and its own game-free pieces (runtime, generator), and the builder runs them.

Status (01/12/2026): the toolchain works. clang 21.1.8 built for the PS5 (`tools/ps5/build_clang_ps5.py`)
compiles a 3.5 MB lifted file (`main_0149.c`, `-O1`) on a base PS5 in 25.6 s, against 8.2 s on the PC (WSL,
same flags). Apart from the `.comment` version string, the object is byte-identical to the PC's. lld links
on the console too (see *Measurements*). Everything else here is a plan. The PC builder (`tools/ps5/prepare_ps5.py`) is the
reference for the steps. The builder is kept free of anything specific to this game, so other recomps can reuse it.

## Why recomps need it

A recomp's build output is derived from the game, so it cannot be distributed: every player builds their own. Today
that means a PC. The PC build is mostly compilation: this project's lift is 358 C files, 864 MB, and one 3.5 MB file
takes 8.2 s at `-O1` on a desktop. The PS5's 8-core Zen 2 is a mid-range PC for this work, so with a native
compiler the console can do the job itself.

## Pipeline

Each step is cached by the hash of its inputs, so a build that is interrupted (rest mode, crash, power) resumes
where it stopped.

1. **Find and check the input.** Look for the dump folder (internal storage or USB) and match it against the
   recipe's accepted versions (build ids or file hashes). Decrypted dumps only: no keys and no decryption, ever.
2. **Generate.** Run the project's generator steps: lift code to C, translate shaders, prepare assets. These are
   project programs (see *Open questions: generators*).
3. **Compile.** Run clang over the generated C with the recipe's flags. Run as many jobs as memory allows, not
   just one per core: one 3.5 MB file peaks at ~300 MB on the PC.
4. **Link and sign.** Link with ld.lld against the project's prebuilt, game-free runtime archive, then make the
   ELF into a loadable `eboot.bin`.
5. **Stage and install.** Write the title folder (`eboot.bin`, `sce_sys/`, data files) and register it so it shows
   on the home screen.
6. **Report.** Show progress on screen with step, file count, time left and errors, plus a log file to share when
   something breaks.

## What a recomp project provides

- `recipe.json`:
  - name, title id and accepted game versions
  - generator commands
  - compile flags per file group
  - link inputs
  - title layout (paths the runtime expects)
  - minimum free space and memory per job
- a **game-free runtime** as a prebuilt static library plus headers, built on the PC from source and shipped in the
  project's release
- **generators** that run on the console
- title assets (`param.json`, icon)

## Shape of the app

- **The Pit Stop placeholder title, with a "Build on this PS5" button.** Players already install it, it has an
  ImGui screen and the receiver, and it runs as a title, so it gets CPUs 0-12. Payloads get only five
  (*Measurements*). The PC send keeps working; the button is the optional other way. The placeholder is GPL-3.0
  already (`release_ps5.py`), so it may link GPL parts such as PS5_Vulkan's `ps5-native-tool` code for linking and
  signing.
- **Running the tools: in-process.** A title cannot start an unsigned ELF, so clang and lld are linked into the
  placeholder as libraries. Each compile runs cc1 on a worker thread with its own `CompilerInstance`, the way clangd
  runs parallel parses, and the link calls `lld::lldMain`. One crash ends the build, but the build resumes from
  its cache on the next press.
- **The toolchain ships inside the app.** ~140 MB, plus clang's resource headers and the SDK headers the
  generated code includes.

## Open questions

- **Generators: native, in C.** The lifter (`recomp/`, ~5,800 lines of Python using numpy) and the shader
  translator (`sm86/`, ~5,700 lines) have to run on the console too. Cross-building CPython and numpy for the PS5
  would work but is slow at run time. PS5_Longshot replaced its Python lifter with a Rust one (28/11/2026, GPL:
  ideas only), and with ~500 files to lift that time adds up on the console.
  - Rust has no `x86_64-sie-ps5` target, while C builds with the same clang and SDK as the runtime. So the port
    is to C, compiled into both the PC builder and the placeholder.
  - The Python stays the reference. The C port must write byte-identical `.c` files on the PC before it ships, so
    the tests run on the PC, not the console.
- **Linking and signing.** `prepare_ps5.py` uses `ps5-native-tool` from PS5_Vulkan (GPL) to link and fake-sign. Either
  write an MIT equivalent, or ship the GPL tool as a separate program (aggregation, not linking).
- **CPUs.** Payloads get only the system's five CPUs; a title gets 0-12 and compiles as fast as the PC
  (*Measurements*). The builder's compile jobs must run inside a title.
- **Disk writes.** The PS5 limits a *title* process's writes to ~2 MiB/s after a ~2 GB burst (measured
  23/11/2026). A builder writing gigabytes of objects must check whether that applies to it, or write
  from a helper process.
- **Licences.** The source here is MIT. Binaries link ps5-payload-sdk's libc, libc++ and start-up files, whose
  terms decide how the built app can be distributed.

## Phases

1. **Toolchain.** clang and lld run on the console and match the PC's output (01/12/2026, see *Measurements*).
2. **Compile speed on title CPUs.** Done 01/12/2026 with a separate test title (`PPSA99194`): as fast as the PC.
3. **Native lifter.** Done for the builder's path (01/12/2026): `rlift`'s `rlift gen` writes output
   byte-identical to `recomp/gen.py`'s for 1.0.0 and 1.8.0, in 11-14 s instead of 56-66 s on the PC. Left: mods,
   spans, non-default options, and building `rlift` for the PS5.
4. **Native shader translator.** Done on the PC (01/12/2026): the hand-written SM86 decoder (`sm86/native/decode.c`,
   our own code, checked against the spec decoder) and the C11 translator in `sm86/native/` turn code, control and
   optional `.c1` buffers into GLSL and reflection in memory, with per-call state and no Python, NVIDIA files or
   compiler at run time. Program, flow, instruction-area and final output checks match the Python reference on all
   11,561 programs of 1.0.0 and 11,604 of 1.8.0 (`tools/shaders/native_check.py`, `glsl_hash.py --native`);
   1.0.0 translates in 14 s on 8 threads against Python's 161 s. GLSL to SPIR-V is done too: shaderc runs in a title
   and matches the PC (see *shaderc on the console*). Still to port: `.nup` reading, `romfs.nup` and `spirv.nup`
   writing (`nup_reader.py`, `nup_writer.py`). The link and sign after lld are done: `ps5link/` (our own C, MIT)
   writes the module and the fake SELF byte-identical to PS5_Vulkan's GPL `ps5-native-tool` (01/12/2026).
5. **The button.** "Build on this PS5" in the placeholder: pick the dump, then run check, lift, compile, link,
   shaders and install, with progress, cancel and resume (cached by input hash).
6. **Generic recipes.** Write down what another recomp would provide (`recipe.json`, runtime archive, generators),
   once ours works end to end.

### The code half in one title (01/12/2026, `ps5build/`)

The console does what `tools/ps5/prepare_ps5.py`'s `generate`, `compile` and `link` steps do on the PC, with the
same inputs, so the two `eboot.bin` files can be compared byte for byte. Everything that is the same for every
player comes from the PS5 builder bundle the PC builder already uses (`ps5-bundle/`: `loader-inventory.o` with the
runtime, `lib/app_crt.o`, the AGC stubs, RADV, libc++, `libps5platform.a`, `sdk_lib/*.so`, `ld/` with the linker
script and symbol map), sent to the console once. Only the game's own code is built there:

1. **Lift** with `rlift gen`, into memory. `gen.c` writes everything through one function, so a hook hands each
   chunk to the compile queue as soon as it is made: lifting and compiling overlap.
2. **Compile** each chunk with the in-process clang on 8-12 threads, flags as `prepare_ps5.py`'s (`-march=znver2
   -O1 ...`). The source goes in as a remapped memory buffer and the object comes out through
   `CompilerInstance::setOutputStream` into memory: clang needs no change for either. `modules.c` (the game tables,
   `tools/build/build.py`'s `module_glue`: layout, ExeFS SHA-256s, patch sets, version) is generated in C and
   compiled the same way.
3. **Link** with lld as a library, in the same two steps as the PC: `ld.lld -r --gc-sections` of
   `loader-inventory.o` and the game objects, then the final `-pie` link with the bundle's flags and inputs.
   lld reads and writes only files, so it needs a small patch for named in-memory inputs and outputs. Without it,
   ~300 MB of objects and a ~325 MB `llvm-pie.elf` would cross the title's write limit (about 1.5-2 MiB/s, see
   *rlift on the console*).
4. **PS5 link and sign** with `ps5link` (in memory), then the null-import check that `prepare_ps5.py` makes.
5. **Write** `eboot.bin` (~240 MB) and `mkw.sym`, the only large writes of the code half.

What this has to show: the total time, the peak memory, and an `eboot.bin` identical to the PC builder's for the
same dump. Memory should fit: the title's heap is direct memory (see *In a title*), a compile takes ~300 MiB, and
lld 21.1.8 on the PC peaks at 1.47 GB for the `-r` step of 1.8.0 (396 objects, 364 MB, 12.7 s; output identical to
the builder's `combined.o`) and 1.3 GB for the final link (2.0 s).

**Status (01/12/2026): a whole build runs on the console and matches the PC byte for byte.** In the test title
(`build_clang_bench.py --program ps5build`, mode `game`), from the console's own 1.8.0 copy (`exefs/` and the 23.5 GB
`romfs.nup`, read in place), `ps5build_game` lifted, compiled, linked, signed, translated and compiled every shader
and installed the result in **1,026 s**: `eboot.bin` (245,493,110 bytes) and `spirv.nup` (23,236 files, 368 MB;
16 random UUID bytes aside) identical to the PC builder's.

| Step (1.8.0, PS5 title, 4 lift / 12 compile / 8 shader threads) | Done at |
| --- | --- |
| Lift and 395 compiles (5,651 compile-seconds) | 682 s |
| Both links, `mkw.sym`, `ps5link`, `eboot.bin` written | ~705 s |
| Shaders: 11,604 programs read from `romfs.nup` | +6 s |
| Shaders translated and compiled | +290 s |
| `spirv.nup` written, install (renames, metadata) | 1,026 s |

- **A PS5 title's `calloc` is not to be trusted.** The first console-built `eboot.bin` had leftover bytes in every
  gap that should be zero: the platform layer's direct-memory heap (dlmalloc) hands back large recycled blocks
  without clearing them. `ps5link/zalloc.h` zeroes by hand, through a volatile `memset` pointer, because LLVM turns
  `malloc` + `memset(0)` back into `calloc`.

**From the button (01/12/2026).** The placeholder with the builder linked in (`ps5build/placeholder.py`, installed as
the test title `PPSA99194`) built the game from the console's own dump with **Build on this PS5**: picker, confirm,
progress, install. The first built `eboot.bin` would not start (CE-107750-0) because a title writes files `0666` and
the console wants `0777` (the receiver sets it too); with the mode set, the game started and raced at 1.00x.
`install.c` now sets it.

**From a `.nup` dump (01/12/2026).** The same button on a 23.6 GB `Mario-Kart-World-1.8.0.nup` (base game and the
1.8.0 update in one package, in `/data/homebrew/`) built 1.8.0 into `PPSA99194`, and the game started and played
from the package (`pitstop-romfs.txt`, the runtime's `nup.c` merging base and update). On the PC the same build from a
test package gave `eboot.bin`, `mkw.sym` and `spirv.nup` identical to the build from the dump folders. Free space was
not shown: a title may not open its own `/app0` with `open(O_RDONLY)` (EPERM); the screen now tries the folder as a
directory, a file in it, then the folder it is mounted from, and logs each answer.

The earlier PC proof: `ps5build/` does steps 1-5 in one
process. Run on the PC (WSL, 12 compile threads, 1.8.0) against `ps5build/check.py`'s reference, which is the PC
builder's own `compile_ps5_game` and `link_ps5_eboot` on the same layout, **the two `eboot.bin` files are identical**
(245,493,110 bytes):

| Step (1.8.0, PC) | Console build, in memory | PC builder, on disk |
| --- | --- | --- |
| Lift (`rlift gen`, 4 threads, overlapped with the compiles) | done at 66 s | — |
| Compile 395 chunks + `modules.c` | done at 457 s (5,408 compile-seconds) | — |
| Relocatable link (360 MB out) | 11.1 s | — |
| Final link (332 MB out), `ps5link`, write `eboot.bin` | 1.4 s | — |
| Total | 474 s | 449 s |

- Peak memory on the PC: ~5 GB with 12 compile threads (lld alone 1.8 GB). A title's heap is direct memory
  (see *In a title*), so this should fit; the console run will tell.
- The test title is built (`tools/ps5/build_clang_bench.py --program ps5build`: clang, lld, rlift and ps5link in
  one 116 MiB eboot) and waits for its first console run. It needed one more definition, the empty TLS init hook of
  lld's `llvm::parallel::threadIndex`.
- Gotchas: the kit and the runtime object must come from the same source tree (a stale `loader-inventory.o`
  against newer headers left `fnprof_thunk` undefined); the kit's cc1 lines need its absolute path (cc1 resolves
  relative include paths against `-working-directory`, which is the kit); libc++ names `pthread` as a dependent
  library, so the kit carries the SDK's `.a` files too; and the PC builder must compile with clang 21.1.8 for the
  objects to match the console's (a 17/11 builder run had used clang 22).

## Measurements (01/12/2026, base PS5, `-O1`, the PC builder's lift flags)

| Job | PS5 (payload) | PC (WSL, 16 threads) | PS5 peak memory |
| --- | --- | --- | --- |
| `main_0149.c` (3.5 MB) alone | 25.6 s | 8.2 s | ~290 MiB |
| `main_table.c` (10.6 MB, the largest) alone | 13.3 s | 4.9 s | 436 MiB (PC 418 MB) |
| 8 files of ~3.4 MB at once | 154.7 s wall (85-154 s each) | 11.2 s wall | 1,199 MiB summed, 200-238 MiB each |
| `ld.lld -r` of 9 objects (9.9 MB out) | 2.6 s | — | — |

- Every object (10 files) and the relocatable link are byte-identical to the PC's (Ubuntu clang/lld 21.1.8)
  apart from `.comment`.
- **One file is ~3x slower than on the PC; eight at once barely overlap** (1.35x over running them one by one).
  The cause is the CPU mask. A payload started by elfldr/shsrv runs on CPUs `0xea00` (9, 11, 13, 14 and 15, the
  system's), and `pthread_setaffinity_np(0x1fff)` is refused (EPERM). Eight busy threads on that mask run 3.6x
  faster than one. A title gets CPUs 0-12 (`0x1fff`), so the builder must run its jobs from a title (an app, or
  the "big app" slot that shsrv's `hbldr` uses), not as payloads.
- Memory is no limit: ~300 MiB per job at most (436 MiB for the table file), so 8 jobs need ~2.5-3.5 GiB.

### In a title (01/12/2026, `tools/ps5/build_clang_bench.py`, title `PPSA99194`)

clang's frontend is linked into a game-free title and runs each compile in-process on worker threads
(`tools/ps5/clang_bench.cpp`), which is how the build button would work. The title gets CPUs 0-12 (`mask=0x1fff`).

| Run (8 files of ~3.4 MB, `-O1`) | PS5 title | PS5 payload | PC (WSL) |
| --- | --- | --- | --- |
| 1 file alone (`main_0149.c`) | 8.6 s | 25.6 s | 8.2 s |
| 2 threads | 34.4 s | — | — |
| 3 threads | 25.8 s | — | — |
| 4 threads | 17.8 s | — | — |
| 8 threads | **11.0 s** | 154.7 s | 11.2 s |

- **A title compiles as fast as the PC.** The payload's slowness was its CPU mask and the clock of the system's
  cores, not the console. Speed scales almost linearly to 8 threads (one file per thread: 9.8-11.0 s each).
- All 9 objects are byte-identical to the PC's apart from `.comment`.
- **Memory.** `kernel.flexibleMemorySize` may be at most 1 GiB: 6 GiB was refused at launch ("not valid ...
  max: 1073741824"). That is not the title's heap: the title links PS5_Vulkan's recipe, which sends `malloc` and
  `operator new` to the platform layer's heap in direct memory (`ps5platform/heap.h`: dlmalloc over a 12 GiB
  pool), so flexible memory serves libc's own heap, the system libraries and, it seems, anonymous `mmap`s: the
  title's 640 MiB of it (`build_game.py` `FLEXIBLE_MIB`) is not there for big buffers. lld's in-memory output was
  first LLVM's own in-memory `FileOutputBuffer`, an `mmap` of the whole image, and 0.4.0's relocatable link failed
  on a player's console with "failed to open /mem/combined.o: Cannot allocate memory" (issue #69, 04/12/2026); the
  patch now gives it a `malloc`'d buffer, handed over without a copy. `-disable-free` is dropped from
  each job, otherwise cc1 leaks its whole compiler instance on purpose.
- **A title cannot `chdir`** (EPERM) but reads and writes `/data` fine. The jobs pass cc1 `-working-directory`
  and absolute outputs, which keeps file names, and so the objects, as on the PC.
- **libc gaps.** A title's `libc.prx` lacks a few functions LLVM links (`getpwnam_r`, `sbrk`, `strsignal`,
  `posix_madvise`, plus `isatty`, `mkstemp`, `umask`, ... that the SDK declares but no title module exports):
  `tools/ps5/clang_bench_stubs.c`, kept local by a version script because `ps5-native-tool` refuses a title
  that exports symbols.

### rlift on the console (01/12/2026, `build_clang_bench.py --program rlift`)

`rlift gen` ran in the test title on the console's own 1.8.0 ExeFS (12 threads). Every file it wrote is
byte-identical to the PC's `recomp/gen.py` output (399 files; the four manifests differ only in their timings).
It took 493 s, against 14 s on the PC, and almost all of it was waiting on disk:
- the title wrote at about 1.5 MiB/s from the start, the per-process write limit
- 12 workers spent 4,674 s for 490 s of wall time

**So the build must not write the generated C:** `rlift` hands each chunk to the in-process clang as a memory buffer,
and only the objects or the final `eboot.bin` reach the disk.

### shaderc on the console (01/12/2026, `build_clang_bench.py --program shaderc`)

`tools/ps5/build_shaderc_ps5.py` builds shaderc from the tags the builder's pinned glslc comes from (conda-forge
shaderc 2026.4 is built against glslang 16.6.0 and SPIRV-Tools 2026.4, so those, not shaderc's own DEPS commits).
`tools/ps5/shaderc_check.c` compiles every GLSL program of 1.0.0 (11,587, from `tools/shaders/translate.py`) with
Vulkan 1.3 and `-O` and hashes the SPIR-V.

| Run (11,587 programs, 456 MiB of GLSL) | Time | Same as the builder's glslc |
| --- | --- | --- |
| PC, 1 thread | ~17 min | 11,587 of 11,587 |
| PC, 8 threads | 235 s | 11,587 of 11,587 |
| PS5 title, 8 threads | 291 s | 11,587 of 11,587 |

- One shaderc compiler shared by 8 threads gives the same SPIR-V as one thread.
- The SPIR-V does not depend on the file name handed to shaderc (full PC paths on the PC, bare names on the
  console).
- The GLSL goes to the console as one pack file: 456 MiB over FTP took 52 s. The title reads one program at a time
  from it rather than holding it all.
- The title needed one more libc stub, `pathconf` (libc++ imports it).
- One early PC run of the check died once with glibc's "free(): invalid next size" after ~2 minutes. It never came
  back: every later run was clean, including one of shaderc built with AddressSanitizer (all 11,587 programs, 12
  threads on one compiler, no report, same SPIR-V). That early run used a first version of the check program, which
  is the likelier culprit than shaderc.

## Toolchain findings

What it took to get clang and lld 21.1.8 running as PS5 payloads, and the traps along the way. Dates are when each
was found (all on a base PS5 with elfldr, ftpsrv and shsrv, using ps5-payload-sdk with LLVM 21 on the host).

### Building the toolchain

- **No `libm` in the SDK.** The math functions are in `libSceLibcInternal`, which `prospero-clang` links by
  default. LLVM's CMake links `-lm`, and its atomics check fails on `unable to find library -lm`. An empty `libm.a`
  on the linker path is enough (`build_clang_ps5.py` makes one).
- **The PlayStation ABI ignores the alignment of empty base classes** (clang's `RecordLayoutBuilder`: "On PS4/PS5,
  don't update the alignment, to preserve compatibility"). With `struct alignas(8) E {}; struct D : E { int x; };`,
  `alignof(D)` is 4 for `x86_64-sie-ps5` but 8 for `x86_64-unknown-freebsd`. LLVM uses exactly this to align
  `TrailingObjects` users and `SmallVector<T, 0>`:
  - The first sign is a compile error: `SmallVector.cpp`'s `static_assert(alignof(SmallVector<Struct16B, 0>) >= ...)`
    fails. ps5-payload-dev's LLVM 14 package works around it with `static_assert(1 or ...)`.
  - Silencing the check is not enough. `TrailingObjects::totalSizeToAlloc()` assumes the class has the trailing
    types' alignment. An under-aligned object (`MachineInstr::ExtraInfo`, allocated with
    `alignof(ExtraInfo)` = 4) realigns its trailing array at run time, runs past its allocation, and corrupts the
    next object in the bump allocator.
  - On the console this crashed clang at `-O1` (exit 139) in `MachineInstr::hasOrderedMemoryRef()` during tail
    merging (BranchFolding). `-O0`, `-fsyntax-only`, `-emit-llvm` and `-mllvm -enable-tail-merge=false` all worked,
    which made it look like a code generation bug.
  - **Fix** (`tools/ps5/ps5_llvm-empty-base-align.patch`): under `__SCE__`, give both empty bases a zero-length
    member, `char PS5AlignAnchor[0];`. A non-empty base's alignment does count on PS, and a zero-length array adds no
    size. The layouts then match FreeBSD's exactly (checked with `alignof`/`sizeof`), and the original
    `static_assert`s pass unpatched.
  - The other `alignas` classes in LLVM, clang and lld have data members or a vtable, or are not used as bases.
- **Version string.** Without `-DLLVM_APPEND_VC_REV=OFF`, clang's version (and each object's `.comment`) names
  the git remote of whatever checkout the build folder is inside.

### Running it

- **Loading.** elfldr (port 9021) starts each payload as its own process. shsrv (telnet, port 2323) runs ELF files
  from `PATH` (`/mnt/usb0/homebrew/bin:/user/homebrew/bin`) or by absolute path, with arguments and `cd`.
- **FTP uploads lose the execute bit.** Run `chmod 755` in shsrv after uploading.
- **No symlinks over FTP.** clang and lld choose their mode from argv[0], so upload real files named `clang` and
  `ld.lld`. `build_clang_ps5.py` names them so in `build/ps5-clang/dist`.
- **shsrv crashes when a program gets 16 or more arguments** (12 worked, 16 closed the session, 01/12/2026). That
  was first misread as clang hanging. Pass arguments in a response file instead: `clang @args.rsp`
  (`tools/ps5/ps5run.py cc` does this).
- **`clang -c` is one process.** The driver runs cc1 in-process (`-fintegrated-cc1`, the default) and `-c` never
  starts the linker. Nothing depends on `fork`/`execve` working for unsigned ELF files.
- **Headers.** The console clang looks for its resource headers at `<bin>/../lib/clang/<major>/include` and for the
  SDK at `<bin>/../../target/include`. Simplest is to copy what you need and pass
  `-nostdinc -isystem <sdk-include> -isystem <clang-resource-include>` in that order, as `prospero-clang` orders
  them.
- **Stack.** `tools/ps5/ps5_llvm-clang-big-stack-thread.patch` runs clang's driver on a 64 MiB-stack thread. It
  was added while chasing the crash above, which turned out not to be a stack overflow. It is kept because a
  payload's main-thread stack size is not what `getrlimit` reports, and clang's own 8 MiB checks rely on that.
  It has not been shown to be necessary.

### Debugging a crash in a payload

- With `LLVM_ENABLE_BACKTRACES=OFF` there is no stack trace. A `SIGSEGV` handler (`SA_SIGINFO | SA_ONSTACK`, on a
  `sigaltstack`) that prints `si_addr` and the registers is enough. A temporary one lived in clang's `driver.cpp`
  during the hunt.
- **The PS5's `mcontext_t` does not match the SDK's FreeBSD header.** Reading `uc_mcontext.mc_rip` and `mc_rsp`
  gave nonsense. In the raw words the instruction pointer was word 26, then `cs` (0x43), `rflags`, `rsp`, `ss`
  (0x3b): six words later than FreeBSD's layout puts them. The fault address and error code (4 = user read, page not
  present) were words 23 and 25.
- **Symbolising.** Load base = the runtime address of any function minus its `nm` address (payloads loaded at
  `0x200004000` here). Then run `llvm-symbolizer --obj=<unstripped ELF> <rip - base>`.
- **Clang's crash recovery hides the signal.** In-process cc1 runs under a `CrashRecoveryContext`, so the driver
  only says `exit code 139`. Run the cc1 line from `clang -###` directly (`clang @cc1.rsp`, with `-cc1` as the
  first argument) to let your own handler see it.
