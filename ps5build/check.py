"""Check the console build (ps5build) against the PC builder: both build eboot.bin from the same ExeFS and layout,
and the files must be identical.

Why: build.c does prepare_ps5.py's generate, compile and link steps in one process, memory to memory (rlift's sink,
clang's cc1, lld with tools/ps5/ps5_llvm-lld-memory-files.patch, ps5link). The PC builder's own steps are the oracle.
How: uv run ps5build/check.py --bundle DIR --exefs EXEFS [--jobs N] [--skip-reference] [--skip-console]
     uv run ps5build/check.py --shaders --romfs ROMFS --exefs EXEFS --glslc GLSLC [--jobs N]
  DIR as prepare_ps5.py --bundle takes it (a developer build/ps5-game, or a builder bundle with clang). Work goes to
  build/ps5build/check/<version>: kit/, console/ (ps5build's output), reference/ (the PC builder's).
  --shaders compares the shader half: ps5build's spirv.nup against extract.py + translate.py (the Python translator,
  GLSLC the builder's pinned glslc) + nup_writer.py, which writes a random UUID (16 bytes at 0x50, not compared).
"""

import argparse
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
sys.path[:0] = [str(ROOT / "tools/ps5"), str(ROOT / "tools/build"), str(ROOT / "recomp"), str(HERE)]

import prepare_ps5 as prep  # noqa: E402
from build_host import build  # noqa: E402
from versions import detect  # noqa: E402


def reference(bundle: Path, exefs: Path, work: Path, jobs: int) -> Path:
    """eboot.bin as prepare_ps5.py makes it: rlift gen (byte-identical to recomp/gen.py) to disk, then the builder's
    compile_ps5_game and link_ps5_eboot."""
    version = detect(exefs)
    work.mkdir(parents=True, exist_ok=True)   # rlift gen makes only its own folder
    rlift = subprocess.run(["uv", "run", str(ROOT / "rlift/build.py")], capture_output=True, text=True,
                           check=True).stdout.strip().splitlines()[-1]
    subprocess.run([rlift, "gen", "--exefs", str(exefs), "--out", str(work / "generated"), "--guest-layout",
                    prep.PROFILE, "--patches", str(version.patches), "--jobs", str(jobs)], check=True)
    layout = prep.resolve_bundle_layout(prep.find_bundle(bundle))
    if layout["is_zig"]:
        raise SystemExit("this layout compiles with zig; the console's clang can only match a clang layout")
    objs = prep.compile_ps5_game(layout, exefs, work, jobs)
    out = work / "out"
    prep.link_ps5_eboot(layout, layout["rt_obj"], objs, work, out)
    return out / "eboot.bin"


def shaders(romfs: Path, exefs: Path, glslc: str, work: Path, jobs: int) -> int:
    from nup_writer import write_nup

    work.mkdir(parents=True, exist_ok=True)
    exe = build()
    t = time.monotonic()
    subprocess.run([str(exe), "shaders", str(romfs), str(exefs), str(work / "console-spirv.nup"), "--jobs", str(jobs)],
                   check=True)
    print(f"console shaders: {time.monotonic() - t:.0f} s")
    t = time.monotonic()
    ref = work / "reference-shaders"
    subprocess.run(["uv", "run", str(ROOT / "tools/shaders/extract.py"), "--romfs", str(romfs), "--exefs", str(exefs),
                    "--out", str(ref / "shaders")], check=True)
    subprocess.run(["uv", "run", str(ROOT / "tools/shaders/translate.py"), "--shaders", str(ref / "shaders"), "--out",
                    str(ref / "spirv"), "--glslc", glslc, "--no-validate", "--jobs", str(jobs)], check=True)
    write_nup(ref / "spirv", ref / "spirv.nup", keep=lambda name: name.endswith((".spv", ".res.json")))
    print(f"PC builder shaders: {time.monotonic() - t:.0f} s")
    a, b = (work / "console-spirv.nup").read_bytes(), (ref / "spirv.nup").read_bytes()
    same = len(a) == len(b) and a[:0x50] == b[:0x50] and a[0x60:] == b[0x60:]
    print(f"spirv.nup: {'identical apart from the UUID' if same else 'DIFFERENT'} ({len(b)} bytes)")
    return 0 if same else 1


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--bundle", type=Path)
    ap.add_argument("--exefs", type=Path, required=True)
    ap.add_argument("--shaders", action="store_true", help="check the shader half instead")
    ap.add_argument("--romfs", type=Path, help="--shaders: the RomFS (folder or .nup)")
    ap.add_argument("--glslc", help="--shaders: the PC builder's glslc (its libshaderc is used)")
    ap.add_argument("--jobs", type=int, default=12)
    ap.add_argument("--skip-reference", action="store_true", help="reuse the reference eboot.bin already made")
    ap.add_argument("--skip-console", action="store_true", help="reuse the console build's eboot.bin already made")
    args = ap.parse_args()
    version = detect(args.exefs)
    work = ROOT / "build/ps5build/check" / version.name
    if args.shaders:
        if not args.romfs or not args.glslc:
            ap.error("--shaders needs --romfs and --glslc")
        return shaders(args.romfs, args.exefs, args.glslc, work, args.jobs)
    if not args.bundle:
        ap.error("--bundle is needed for the code half")
    kit, console = work / "kit", work / "console"
    console.mkdir(parents=True, exist_ok=True)
    if not args.skip_console or not (console / "eboot.bin").is_file():
        exe = build()
        subprocess.run(["uv", "run", str(HERE / "kit.py"), "--bundle", str(args.bundle), "--out", str(kit)], check=True)
        t = time.monotonic()
        subprocess.run([str(exe), str(kit), str(args.exefs), str(console), "--compile-jobs", str(args.jobs), "--keep"],
                       check=True)
        print(f"console build: {time.monotonic() - t:.0f} s")
    ref = work / "reference/out/eboot.bin"
    if not args.skip_reference or not ref.is_file():
        t = time.monotonic()
        ref = reference(args.bundle, args.exefs, work / "reference", args.jobs)
        print(f"PC builder: {time.monotonic() - t:.0f} s")
    same = (console / "eboot.bin").read_bytes() == ref.read_bytes()
    print(f"eboot.bin: {'identical' if same else 'DIFFERENT'} ({ref.stat().st_size} bytes)")
    if not same:
        elf_same = (console / "eboot.elf").read_bytes() == (work / "reference/link/eboot.elf").read_bytes()
        print(f"eboot.elf (before signing): {'identical' if elf_same else 'different'}")
    return 0 if same else 1


if __name__ == "__main__":
    sys.exit(main())
