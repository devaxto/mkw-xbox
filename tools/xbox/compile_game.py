"""Compile recomp/gen.py output into COFF objects for the Xbox UWP host.

Why: zig cc on this machine cannot find the MSVC libc; clang-cl with the VS
Build Tools environment can. Objects land in build/xbox-game-obj for linking
into xboxhost (MKW_GPU=null first, then D3D12).

Run (from a shell that has VsDevCmd / INCLUDE set, or after sourcing
build/xboxhost/vsdev.env.ps1):

  py -3.14 tools/xbox/compile_game.py
  py -3.14 tools/xbox/compile_game.py --jobs 2 --gen build/generated-180
"""

from __future__ import annotations

import argparse
import os
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor, as_completed
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DEFAULT_GEN = ROOT / "build" / "generated-180"
DEFAULT_OBJ = ROOT / "build" / "xbox-game-obj"
CPU_INC = ROOT / "runtime" / "cpu"
CLANG_CL = Path(os.environ.get("CLANG_CL", r"C:\Program Files\LLVM\bin\clang-cl.exe"))


def find_sources(gen: Path) -> list[Path]:
    mods = []
    layout = gen / "layout.json"
    if layout.is_file():
        import json

        mods = [m["name"] for m in json.loads(layout.read_text(encoding="utf-8"))]
    else:
        mods = [p.name for p in sorted(gen.iterdir()) if p.is_dir()]
    srcs: list[Path] = []
    for mod in mods:
        srcs.extend(sorted((gen / mod).glob("*.c")))
    return srcs


def object_path(obj: Path, src: Path) -> Path:
    return obj / f"{src.parent.name}_{src.stem}.obj"


def compile_one(src: Path, out: Path, flags: list[str]) -> str:
    stamp = out.with_suffix(out.suffix + ".ok")
    if out.is_file() and stamp.is_file() and stamp.stat().st_mtime >= src.stat().st_mtime:
        return ""
    out.parent.mkdir(parents=True, exist_ok=True)
    stamp.unlink(missing_ok=True)
    cmd = [str(CLANG_CL), *flags, f"/Fo{out}", str(src)]
    r = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if r.returncode:
        err = (r.stderr or r.stdout or "").strip()
        return f"{src.name}: exit {r.returncode}\n{err[-2000:]}"
    stamp.write_text("ok\n", encoding="utf-8")
    return ""


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--gen", type=Path, default=DEFAULT_GEN)
    ap.add_argument("--obj", type=Path, default=DEFAULT_OBJ)
    ap.add_argument("--jobs", type=int, default=2, help="parallel clang-cl jobs (RAM-bound)")
    args = ap.parse_args()
    if not CLANG_CL.is_file():
        sys.exit(f"clang-cl not found at {CLANG_CL}; set CLANG_CL")
    if not (args.gen / "layout.h").is_file():
        sys.exit(f"missing {args.gen}/layout.h — run recomp/gen.py first")
    srcs = find_sources(args.gen)
    if not srcs:
        sys.exit(f"no .c under {args.gen}")
    flags = [
        "/nologo",
        "/c",
        "/std:c17",
        "/O1",
        "/W0",
        "/GS-",
        "/clang:-march=x86-64-v3",
        "/clang:-fno-strict-aliasing",
        "/clang:-fomit-frame-pointer",
        f"/I{CPU_INC}",
    ]
    args.obj.mkdir(parents=True, exist_ok=True)
    print(f"compile_game: {len(srcs)} sources -> {args.obj} jobs={args.jobs}", flush=True)
    t0 = time.monotonic()
    done = reused = failed = 0
    errors: list[str] = []
    with ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
        futs = {pool.submit(compile_one, src, object_path(args.obj, src), flags): src for src in srcs}
        for fut in as_completed(futs):
            err = fut.result()
            if err:
                failed += 1
                errors.append(err)
                print(f"FAIL {futs[fut].name}", flush=True)
                if failed >= 3:
                    pool.shutdown(wait=False, cancel_futures=True)
                    break
            else:
                # stamp reuse vs new: approximate via whether we just wrote — count all as done
                done += 1
                if done % 20 == 0 or done == len(srcs):
                    print(f"  {done}/{len(srcs)} ({time.monotonic() - t0:.0f}s)", flush=True)
    # recount reused
    for src in srcs:
        out = object_path(args.obj, src)
        stamp = out.with_suffix(out.suffix + ".ok")
        if out.is_file() and stamp.is_file() and stamp.stat().st_mtime >= src.stat().st_mtime:
            reused += 1
    print(
        f"compile_game: done={done} failed={failed} objects_ok={reused} "
        f"in {time.monotonic() - t0:.1f}s",
        flush=True,
    )
    if errors:
        print(errors[0], file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
