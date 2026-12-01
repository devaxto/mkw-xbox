"""Check that ps5link writes the same bytes as PS5_Vulkan's ps5-native-tool, for each title link folder given.

Why: ps5link replaces that tool (GPL) in the builds, and on the console where it cannot run. Its format was learned
from the tool's output, so the tool is the oracle: the module ELF (`link`) and the fake SELF (`self --sign`) must be
byte-identical.
How: uv run ps5link/check.py LINK_DIR...
  LINK_DIR is the work folder link-title.sh was given (holds link/llvm-pie.elf and link/stubs/*.so), e.g.
  build/ps5-game/link or build/ps5-clang/bench-title/build.
Needs build/ps5-stack (tools/ps5/build_smoke.py's checkouts) for the tool and the SDK stubs.
"""

import argparse
import hashlib
import subprocess
import sys
import tempfile
from pathlib import Path

from build import build

ROOT = Path(__file__).resolve().parents[1]
VULKAN = ROOT / "build/ps5-stack/PS5_Vulkan"
TOOL = VULKAN / "build/host/ps5-native-tool"
SDK_LIB = VULKAN / ".deps/native/ps5-payload-sdk/target/lib"
# link-title.sh's options (the PC builder's)
LINK = ["--stub-dir", str(SDK_LIB), "--module-sdk", "0x02000009", "--companion-sdk", "0x08050001",
        "--file-name", "eboot.elf"]


def digest(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()[:16]


def check(exe: Path, work: Path, tmp: Path) -> bool:
    pie = work / "link/llvm-pie.elf"
    stubs = [a for s in sorted((work / "link/stubs").glob("*.so")) for a in ("--stub", str(s))]
    ok = True
    mine, ref = tmp / "mine.elf", tmp / "ref.elf"
    subprocess.run([exe, "link", "--in", pie, "--out", mine, *stubs, *LINK], check=True)
    subprocess.run([TOOL, "link", "--in", pie, "--out", ref, *stubs, *LINK], check=True, stdout=subprocess.DEVNULL)
    same = mine.read_bytes() == ref.read_bytes()
    ok &= same
    print(f"{work}: link {'same' if same else 'DIFFERENT'} ({ref.stat().st_size} bytes, {digest(ref)})")
    smine, sref = tmp / "mine.bin", tmp / "ref.bin"
    subprocess.run([exe, "self", ref, smine], check=True)
    subprocess.run([TOOL, "self", "--sign", "--in", ref, "--out", sref, "--magic", "0x1D3D154F"], check=True,
                   stdout=subprocess.DEVNULL)
    same = smine.read_bytes() == sref.read_bytes()
    ok &= same
    print(f"{work}: self {'same' if same else 'DIFFERENT'} ({sref.stat().st_size} bytes, {digest(sref)})")
    return ok


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("work", nargs="+", type=Path)
    args = ap.parse_args()
    exe = build()
    (ROOT / "build/ps5link").mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=ROOT / "build/ps5link") as tmp:   # not /tmp: the eboots are ~250 MB each
        results = [check(exe, w, Path(tmp)) for w in args.work]
    return 0 if all(results) else 1


if __name__ == "__main__":
    sys.exit(main())
