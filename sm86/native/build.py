"""Build the native translator explicitly ahead of time, without game input or NVIDIA files.

The C API never runs this tool. Usage: uv run sm86/native/build.py [--cc clang] [--sanitize address,undefined]
"""

import argparse
import os
import shlex
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SOURCES = [
    "support.c",
    "program.c",
    "flow.c",
    "flow_sim.c",
    "stage.c",
    "decode.c",
    "builder.c",
    "alu.c",
    "constants.c",
    "memory.c",
    "thread.c",
    "texture.c",
    "head.c",
    "subroutines.c",
    "analysis.c",
    "translate.c",
    "hash.c",
]


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--cc", default=os.environ.get("CC", "cc"))
    ap.add_argument("--sanitize", default="")
    ap.add_argument("--out", type=Path, default=ROOT / "build/sm86-translator/libsm86.so")
    args = ap.parse_args()
    args.out.parent.mkdir(parents=True, exist_ok=True)
    flags = ["-std=c11", "-O2", "-g", "-Wall", "-Wextra", "-Werror", "-fPIC", "-shared"]
    if args.sanitize:
        flags += [f"-fsanitize={args.sanitize}", "-fno-omit-frame-pointer"]
    fd, tmp = tempfile.mkstemp(dir=args.out.parent, suffix=args.out.suffix)
    os.close(fd)
    try:
        subprocess.run(
            [*shlex.split(args.cc), *flags, *(str(ROOT / "sm86/native" / s) for s in SOURCES), "-o", tmp], check=True
        )
        os.replace(tmp, args.out)
    finally:
        Path(tmp).unlink(missing_ok=True)
    cli = args.out.with_name("sm86-translate" + ("-" + args.sanitize.replace(",", "-") if args.sanitize else ""))
    cli_flags = [x for x in flags if x != "-shared"] + ["-pthread"]
    fd, tmp = tempfile.mkstemp(dir=cli.parent)
    os.close(fd)
    try:
        subprocess.run(
            [
                *shlex.split(args.cc),
                *cli_flags,
                *(str(ROOT / "sm86/native" / s) for s in [*SOURCES, "main.c"]),
                "-o",
                tmp,
            ],
            check=True,
        )
        os.chmod(tmp, 0o755)
        os.replace(tmp, cli)
    finally:
        Path(tmp).unlink(missing_ok=True)
    print(args.out)
    print(cli)


if __name__ == "__main__":
    main()
