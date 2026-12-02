"""Build the native lifter `rlift` (rlift/*.c) for the PC, into build/rlift/rlift.

Why: rlift/check.py compares it with the Python lifter on every change, so the build is one quick step.
How: uv run rlift/build.py [--cc clang]   (prints the binary's path)
The PS5 build (linked into the Pit Stop title) will come with the build button; this is the host build for checking.
"""

import argparse
import shutil
import subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent
OUT = HERE.parent / "build/rlift"


def build(cc: str | None = None) -> Path:
    cc = cc or shutil.which("clang") or "cc"
    OUT.mkdir(parents=True, exist_ok=True)
    exe = OUT / "rlift"
    # ps5link's SHA-256 (glue.c hashes the ExeFS files for modules.c)
    sources = [*sorted(HERE.glob("*.c")), HERE.parent / "ps5link/sha256.c"]
    newest = max(p.stat().st_mtime for p in [*sources, *HERE.glob("*.h")])
    if exe.is_file() and exe.stat().st_mtime > newest:
        return exe
    subprocess.run([cc, "-std=c11", "-O2", "-g", "-Wall", "-Wextra", "-Werror", "-D_DEFAULT_SOURCE",
                    *map(str, sources), "-lpthread", "-o", str(exe)], check=True)
    return exe


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--cc")
    print(build(ap.parse_args().cc))


if __name__ == "__main__":
    main()
