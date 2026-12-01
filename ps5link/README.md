# ps5link

The last two steps of a PS5 build, in C so the console can run them itself: `ps5link link` turns lld's `-pie`
output into a PS5 module ELF (ELF type `0xfe10`: import tables with NIDs, the PS5 dynamic table, process
parameters), and `ps5link self` wraps that in the fake-signed SELF a jailbroken console loads as `eboot.bin`. It is
part of the "Build on this PS5" plan in [docs/ps5/on-console-build.md](../docs/ps5/on-console-build.md).

Our own code, MIT. Until now both steps were done by PS5_Vulkan's `ps5-native-tool` (GPL-3.0), which cannot be
linked into our MIT tree. Its output and source were read for the format facts only (field offsets, constants, what
is hashed); no code was copied. The tool stays the oracle: `check.py` runs both on the same input and compares
bytes.

Status (01/12/2026): **byte-identical to `ps5-native-tool`** for both steps on the Pit Stop clang bench title and on
three MKW game builds (245-250 MB modules). The signed game eboot hashes to `894a31c5…`, the eboot raced on the
console on 27/11/2026. Not done: modules that export symbols (a game exports none) and the null-import check
`link-title.sh` makes after linking.

```bash
uv run ps5link/check.py build/ps5-game/link build/ps5-clang/bench-title/build
build/ps5link/ps5link link --in llvm-pie.elf --out eboot.elf --stub-dir <sdk>/target/lib --stub libSceAgc.so \
    --module-sdk 0x02000009 --companion-sdk 0x08050001 --file-name eboot.elf
build/ps5link/ps5link self eboot.elf eboot.bin
```

| File | Contents |
| --- | --- |
| `module.c`, `module.h` | The module writer: reads lld's sections and the SDK stubs (`stub_read`), names each import `NID#library#module`, rebuilds the dynamic segment (strings, symbols, relocations, SysV hash, build-ID note, PS5 dynamic tags), adds the process parameters and parameter blocks to RELRO, writes the 14 fixed program headers |
| `self.c`, `self.h` | The fake-SELF writer: header, two segments per stored program header (zeroed block-digest table, data), the ELF headers, extended info with the SHA-256 of the ELF the SELF rebuilds, meta, version records |
| `sha1.c`, `sha1.h` | SHA-1 from FIPS 180-4 (import NIDs and the build ID) |
| `sha256.c`, `sha256.h` | SHA-256 from FIPS 180-4 (the SELF's digest) |
| `zalloc.h` | `zcalloc`, a calloc that surely zeroes: a PS5 title's heap handed back large recycled blocks with old data in them |
| `main.c` | The `ps5link` command: `link` (the tool's options) and `self` |
| `build.py` | Builds `build/ps5link/ps5link` for the PC |
| `check.py` | Runs `ps5link` and `ps5-native-tool` on the same link folders and compares both outputs byte for byte |
