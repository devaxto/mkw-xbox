"""Build `ps5build` for the PC (build/ps5build/ps5build): the console build's code as a command, for checking it.

Why: the console build (build.c: rlift, clang and lld in one process, memory to memory) is proven on the PC first,
against tools/ps5/prepare_ps5.py's own steps (check.py), before it runs in a title.
How: uv run ps5build/build_host.py   (prints the binary's path)
Needs the system's clang 21 development libraries (/usr/lib/llvm-21: libclang*.a, libLLVM-21.so) and lld's libraries
built against them with tools/ps5/ps5_llvm-lld-memory-files.patch (build/ps5-clang/host-lld, made by --lld).
"""

import argparse
import importlib.util
import subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
OUT = ROOT / "build/ps5build"
LLVM = Path("/usr/lib/llvm-21")
CLANG = ROOT / "build/ps5-clang"
HOST_LLD = CLANG / "host-lld"
SHADERC = ROOT / "build/ps5-shaderc"   # tools/ps5/build_shaderc_ps5.py --target host
# The translator library's files, from sm86/native/build.py loaded under its own name: check.py imports
# tools/ps5/prepare_ps5.py first, which leaves tools/build/build.py in sys.modules as "build".
_spec = importlib.util.spec_from_file_location("sm86_native_build", ROOT / "sm86/native/build.py")
_sm86 = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(_sm86)
SM86 = _sm86.SOURCES


def build_lld() -> None:
    """lld's ELF libraries for the PC from build_clang_ps5.py's patched source tree, against the system's LLVM."""
    subprocess.run(["cmake", "-S", CLANG / "src/lld", "-B", HOST_LLD, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
                    f"-DLLVM_DIR={LLVM}/lib/cmake/llvm", "-DLLVM_INCLUDE_TESTS=OFF", "-DLLD_BUILD_TOOLS=OFF",
                    "-DCMAKE_C_COMPILER=clang", "-DCMAKE_CXX_COMPILER=clang++"], check=True)
    subprocess.run(["ninja", "-C", HOST_LLD, "lldELF", "lldCommon"], check=True)


def build() -> Path:
    OUT.mkdir(parents=True, exist_ok=True)
    exe = OUT / "ps5build"
    c = [*sorted(p for p in (ROOT / "rlift").glob("*.c") if p.name not in ("main.c", "replay.c")),
         *sorted(p for p in (ROOT / "ps5link").glob("*.c") if p.name != "main.c"),
         *(HERE / f for f in ("build.c", "main.c", "shaders.c", "extract.c", "nup.c", "install.c")),
         *(ROOT / "sm86/native" / s for s in SM86)]
    cpp = [HERE / "compile.cpp", HERE / "link.cpp"]
    objs = []
    for src in [*c, *cpp]:
        obj = OUT / f"{src.parent.parent.name if src.parent.name == 'native' else src.parent.name}_{src.stem}.o"
        objs.append(obj)
        if obj.is_file() and obj.stat().st_mtime > max(src.stat().st_mtime, *(h.stat().st_mtime for h in src.parent.glob("*.h"))):
            continue
        if src.parent.name == "native":   # the translator, with its own flags (sm86/native/build.py)
            cmd = ["clang", "-std=c11", "-O2", "-g", "-Wall", "-Wextra"]
        elif src.suffix == ".c":
            cmd = ["clang", "-std=gnu11", "-O2", "-g", "-Wall", "-Wextra", "-D_DEFAULT_SOURCE",
                   f"-I{SHADERC / 'src/libshaderc/include'}"]
        else:
            cmd = ["clang++", "-std=c++17", "-O2", "-g", f"-I{LLVM}/include", f"-I{CLANG}/src/lld/include"]
        subprocess.run([*cmd, "-c", str(src), "-o", str(obj)], check=True)
    libs = sorted(str(p) for p in (LLVM / "lib").glob("libclang*.a")
                  if not p.name.startswith(("libclangd", "libclang-cpp", "libclangTidy", "libclang_rt")))
    subprocess.run(["clang++", *map(str, objs), str(HOST_LLD / "lib/liblldELF.a"), str(HOST_LLD / "lib/liblldCommon.a"),
                    str(SHADERC / "host/libshaderc/libshaderc_combined.a"),
                    "-Wl,--start-group", *libs, "-Wl,--end-group", f"-L{LLVM}/lib", "-lLLVM-21", "-lpthread", "-lz",
                    "-lzstd", "-o", str(exe)], check=True)
    return exe


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--lld", action="store_true", help="(re)build lld's host libraries first")
    if ap.parse_args().lld:
        build_lld()
    print(build())


if __name__ == "__main__":
    main()
