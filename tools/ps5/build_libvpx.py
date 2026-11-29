"""Cross-build libvpx for the PS5 title with its x86 SIMD code (SSE2 to AVX2, chosen at run time).

Why: the movies (the course fly-bys and the cup openings, 2560x1440 VP9) are decoded on the host by libvpx
(runtime/sdk/ov/ov_codec.c), and the game keeps their music in step with the picture. A plain C build of libvpx 1.14.1
took 23 ms a frame (54 ms at worst) on the PS5, so the player paused the music voice about 18 times every 5 s of a
fly-by. This build takes 4.6-5.8 ms a frame (12-17 ms at worst) and the fly-by music plays through (PS5, 29/11/2026).

Run after build_game.py has set up the title (it provides the payload SDK with its clang):
  uv run tools/ps5/build_libvpx.py [--sdk DIR] [--src DIR] [--out DIR] [--jobs N]
The archive lands in --out/lib (default build/ps5-stack/deps/libvpx, where prepare_ps5.py and release_ps5.py look;
the runtime compiles against libvpx 1.14's headers). Needs git, nasm and GNU make on PATH, and llvm-ar, llvm-strip,
llvm-readelf and llvm-nm from LLVM_CONFIG's bin directory or PATH.
"""

import argparse
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
REPO = "https://chromium.googlesource.com/webm/libvpx"
TAG = "v1.14.1"   # release_notices.py lists this revision
# The VP9 encoder stays in: the runtime's probe table references vpx_codec_vp9_cx. AVX-512 is off: the PS5's Zen 2
# has none, and run-time detection would skip it anyway.
CONFIGURE = ["--target=x86_64-linux-gcc", "--as=nasm", "--enable-pic", "--enable-runtime-cpu-detect",
             "--disable-avx512", "--enable-multithread", "--disable-vp8", "--enable-vp9-encoder",
             "--enable-vp9-decoder", "--disable-examples", "--disable-tools", "--disable-docs",
             "--disable-unit-tests"]
CFLAGS = "-march=znver2 -O2 -ffunction-sections -fdata-sections"


def llvm_tool(name: str) -> str:
    config = os.environ.get("LLVM_CONFIG") or shutil.which("llvm-config")
    if config:
        bindir = subprocess.run([config, "--bindir"], capture_output=True, text=True, check=False).stdout.strip()
        if bindir and (Path(bindir) / name).is_file():
            return str(Path(bindir) / name)
    found = shutil.which(name)
    if not found:
        sys.exit(f"build_libvpx: {name} not found (set LLVM_CONFIG or put it on PATH)")
    return found


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--sdk", type=Path, default=ROOT / "build/ps5-game/title/.deps/native/ps5-payload-sdk",
                    help="payload SDK set up by build_game.py (bin/prospero-clang with clang beside it)")
    ap.add_argument("--src", type=Path, default=ROOT / "build/ps5-stack/deps/src/libvpx",
                    help=f"libvpx checkout; cloned at {TAG} when missing")
    ap.add_argument("--out", type=Path, default=ROOT / "build/ps5-stack/deps/libvpx")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 4)
    args = ap.parse_args()

    cc = args.sdk / "bin/prospero-clang"
    if not cc.is_file() or not (args.sdk / "bin/clang").exists():
        sys.exit(f"build_libvpx: no payload SDK at {args.sdk} (run build_game.py first, or pass --sdk)")
    for tool in ("git", "nasm"):
        if not shutil.which(tool):
            sys.exit(f"build_libvpx: {tool} not found on PATH")
    make = shutil.which("gmake") or shutil.which("make")
    if not make:
        sys.exit("build_libvpx: GNU make not found on PATH")
    if not (args.src / "configure").is_file():
        args.src.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run(["git", "clone", "--depth", "1", "--branch", TAG, REPO, str(args.src)], check=True)

    build = args.out.parent / "build-libvpx"
    if build.exists():
        shutil.rmtree(build)
    build.mkdir(parents=True)
    with tempfile.TemporaryDirectory() as shim:
        # libvpx's configure reads its nasm objects back with readelf; macOS has none.
        os.symlink(llvm_tool("llvm-readelf"), Path(shim) / "readelf")
        env = dict(os.environ, PATH=f"{shim}{os.pathsep}{os.environ.get('PATH', '')}",
                   CC=str(cc), CXX=str(args.sdk / "bin/prospero-clang++"), LD=str(cc), AS="nasm",
                   AR=llvm_tool("llvm-ar"), STRIP=llvm_tool("llvm-strip"))
        subprocess.run([str(args.src / "configure"), *CONFIGURE, f"--extra-cflags={CFLAGS}"],
                       cwd=build, env=env, check=True)
        subprocess.run([make, f"-j{args.jobs}", "libvpx.a"], cwd=build, env=env, check=True)

    nm = subprocess.run([llvm_tool("llvm-nm"), str(build / "libvpx.a")], capture_output=True, text=True, check=True)
    simd = sum(1 for line in nm.stdout.splitlines() if line.endswith("_avx2") and " T " in line)
    if not simd:
        sys.exit("build_libvpx: the archive has no AVX2 functions: the SIMD code was not built")
    (args.out / "lib").mkdir(parents=True, exist_ok=True)
    shutil.copy2(build / "libvpx.a", args.out / "lib/libvpx.a")
    print(f"build_libvpx: {args.out / 'lib/libvpx.a'} ({simd} AVX2 functions)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
