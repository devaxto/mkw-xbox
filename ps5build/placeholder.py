"""Build the Pit Stop placeholder title with "Build on this PS5" in it: the game-free eboot.bin with the console build
linked in (ps5build/, clang, lld, shaderc) and its kit in builder/kit, into a title folder.

Why: the placeholder is what a player without a PC installs; with the builder in it, they pick their dump on the
console and the title builds the game itself (runtime/ui/menu/ps5_build_ui.cpp). ps5build/engine.c registers the
build, so only this eboot carries the compiler: the game's eboot links the same runtime object without it.
How: uv run ps5build/placeholder.py --out DIR [--bundle build/ps5-game] [--version V --release]
  DIR gets eboot.bin, sce_sys/, sce_module/ and builder/kit/ (prepare_ps5.py's link_ps5_eboot stages the title files).
  --version and --release are how tools/ps5/release_ps5.py makes a release's placeholder: its version in the title
  and in the kit, and no build/seq_nodes*.tsv in the kit. The runtime object comes from tools/ps5/build_game.py --inventory, run first in this tree.
Needs build/ps5-clang (build_clang_ps5.py, with the lld patch) and build/ps5-shaderc (build_shaderc_ps5.py).
"""

import argparse
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
sys.path[:0] = [str(ROOT / "tools/ps5"), str(ROOT / "tools/build"), str(ROOT / "recomp")]

import build_clang_bench as bench  # noqa: E402
import prepare_ps5 as prep  # noqa: E402


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument("--bundle", type=Path, default=ROOT / "build/ps5-game")
    ap.add_argument("--version", help="the port version the title and its kit carry (default: the bundle's, or dev)")
    ap.add_argument("--release", action="store_true", help="a release's kit: no build/seq_nodes*.tsv in it")
    args = ap.parse_args()
    out = args.out.resolve()
    layout = prep.resolve_bundle_layout(prep.find_bundle(args.bundle))
    layout["port_version"] = args.version or layout.get("port_version") or "dev"
    tmp_root = ROOT / "build/ps5build/tmp"   # not /tmp: often a small RAM disk, and the links need ~2 GB
    tmp_root.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=tmp_root, delete="PS5BUILD_KEEP" not in os.environ) as tmp:
        work = Path(tmp)
        objs = bench.compile_ps5build(work, HERE / "engine.c")
        # the placeholder's rt_game_builtin: no game code (release_ps5.py build_placeholder_title)
        stub = work / "builtin_null.c"
        stub.write_text("const void *rt_game_builtin(void) { return 0; }\n")
        env = {"PS5_PAYLOAD_SDK": str(bench.SDK), "PATH": "/usr/bin:/bin", "PS5_CLANG": shutil.which("clang") or "clang"}
        subprocess.run(["sh", str(bench.VULKAN / "tooling/prospero-clang18"), "-std=gnu11", "-O2", "-fPIC", "-c",
                        str(stub), "-o", str(work / "builtin_null.o")], env=env, check=True)
        archives = sorted(p for p in (bench.CLANG / "ps5/lib").glob("lib*.a")
                          if p.name.startswith(("libclang", "libLLVM", "liblld")))
        archives += [bench.SHADERC / "ps5/libshaderc/libshaderc_combined.a"]
        # the archives go into the relocatable link: lld takes from them what the builder needs and --gc-sections
        # drops the rest
        prep.link_ps5_eboot(layout, layout["rt_obj"], [work / "builtin_null.o", *objs, *archives], work, out)
    for name in ("mkw.sym", "seq_nodes.tsv", "seq_nodes-180.tsv", "pitstop-game.id"):   # a placeholder has no game
        (out / name).unlink(missing_ok=True)
    subprocess.run(["uv", "run", str(HERE / "kit.py"), "--bundle", str(args.bundle), "--out", str(out / "builder/kit"),
                    "--port-version", layout["port_version"], *(["--release"] if args.release else [])], check=True)
    eboot = out / "eboot.bin"
    print(f"{eboot}: {eboot.stat().st_size / 2**20:.1f} MiB; kit in {out / 'builder/kit'}")


if __name__ == "__main__":
    main()
