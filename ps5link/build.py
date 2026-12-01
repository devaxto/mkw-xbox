"""Build `ps5link` (ps5link/*.c), the PS5 module writer and fake-SELF signer, for the PC: build/ps5link/ps5link.

Why: ps5link/check.py compares it with PS5_Vulkan's ps5-native-tool, and the PC builder can use it in place of that
tool. The console build links the same C into its title.
How: uv run ps5link/build.py [--cc clang]   (prints the binary's path)
"""

import argparse
import shutil
import subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent
OUT = HERE.parent / "build/ps5link"


def build(cc: str | None = None) -> Path:
    cc = cc or shutil.which("clang") or "cc"
    OUT.mkdir(parents=True, exist_ok=True)
    exe = OUT / "ps5link"
    sources = sorted(HERE.glob("*.c"))
    newest = max(p.stat().st_mtime for p in [*sources, *HERE.glob("*.h")])
    if exe.is_file() and exe.stat().st_mtime > newest:
        return exe
    subprocess.run([cc, "-std=c11", "-O2", "-g", "-Wall", "-Wextra", "-Werror", "-D_DEFAULT_SOURCE",
                    *map(str, sources), "-o", str(exe)], check=True)
    return exe


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--cc")
    print(build(ap.parse_args().cc))


if __name__ == "__main__":
    main()
