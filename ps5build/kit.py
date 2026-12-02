"""Make the kit a console build (ps5build/build.c) runs from: everything of a PS5 game build that is the same for
every player, taken from the PC builder's own layout so the console builds exactly what tools/ps5/prepare_ps5.py
builds.

Why: the console has no Python and no SDK. The kit holds the compile and link command lines as argument templates
(one argument per line; {kit} is the kit's folder on the machine that runs the build) and every file they name:
the headers the lifted C and modules.c include, the runtime object, CRT, libraries, linker script and maps, the SDK
stubs, and the patch tables per game version. No game code: the game's own C is lifted and compiled on the console.

How: uv run ps5build/kit.py --bundle DIR --out KIT [--port-version V] [--release]
  DIR: a PS5 builder bundle (ps5-bundle/) or a developer build/ps5-game, as prepare_ps5.py --bundle takes it.
  The cc1 lines come from the SDK's prospero-clang (clang 21.1.8, the console's clang) with prepare_ps5.py's flags.
"""

import argparse
import shlex
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / "tools/ps5"), str(ROOT / "tools/build"), str(ROOT / "recomp")]

import prepare_ps5 as prep  # noqa: E402
from versions import VERSIONS  # noqa: E402

GEN = "/mem/gen"   # build.c's virtual folder for rlift's output


def sdk_of(layout: dict) -> Path:
    """The payload SDK whose prospero-clang gives the cc1 lines: the developer layout's, or the stack next to ROOT."""
    if layout.get("sdk"):
        return layout["sdk"]
    for p in (ROOT / "build/ps5-game/title/.deps/native/ps5-payload-sdk",
              ROOT / "build/ps5-stack/PS5_Vulkan/.deps/native/ps5-payload-sdk"):
        if (p / "bin/prospero-clang").is_file():
            return p
    raise SystemExit("no payload SDK with bin/prospero-clang found (build_smoke.py makes build/ps5-stack)")


def cc1_line(sdk: Path, flags: list[str], name: str) -> list[str]:
    """The cc1 arguments prospero-clang makes for compiling NAME with FLAGS (driver path and -cc1 dropped)."""
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / name
        src.write_text("int x;\n")
        out = subprocess.run([str(sdk / "bin/prospero-clang"), "-std=gnu11", *flags, "-c", str(src), "-o",
                              str(src.with_suffix(".o")), "-###"], capture_output=True, text=True, check=True).stderr
        line = next(ln for ln in out.splitlines() if '"-cc1"' in ln)
        args = shlex.split(line)[2:]
        args = [a.replace(str(src.with_suffix(".o")), "{obj}").replace(str(src), "{src}").replace(tmp, GEN)
                for a in args]
        args[args.index("-main-file-name") + 1] = "{name}"
        return args


def resource_dir(args: list[str]) -> str:
    return args[args.index("-resource-dir") + 1]


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--bundle", type=Path, required=True)
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument("--port-version", help="the release's version for title/meta.txt (default: the bundle's)")
    ap.add_argument("--release", action="store_true",
                    help="leave out the source checkout's build/seq_nodes*.tsv, as a release's placeholder does")
    args = ap.parse_args()
    kit = args.out.resolve()
    if kit.exists():
        shutil.rmtree(kit)
    kit.mkdir(parents=True)
    layout = prep.resolve_bundle_layout(prep.find_bundle(args.bundle))
    if args.port_version:
        layout["port_version"] = args.port_version
    sdk = sdk_of(layout)

    # headers: the runtime's (every folder prepare_ps5.py passes with -I), the SDK's, clang's own
    runtime = ROOT / "runtime"
    for h in runtime.rglob("*.h"):
        dest = kit / "include/runtime" / h.relative_to(runtime)
        dest.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(h, dest)
    sdk_include = layout["sdk_include"] if layout["sdk_include"] and layout["sdk_include"].is_dir() else sdk / "target/include"

    # compile lines, with prepare_ps5.py's flags (the clang path, not zig's)
    gen_flags = ["-march=znver2", *prep.GEN_FLAGS, "-O1", "-isystem", str(sdk_include), f"-I{runtime / 'cpu'}"]
    inc = [f"-I{d}" for d in sorted({p.parent for p in runtime.rglob("*.h")})] + [f"-I{GEN}"]
    tab_flags = ["-march=znver2", *prep.TAB_FLAGS, f'-DRT_GAME_ID="{layout["rt_game_id"]}"', "-isystem",
                 str(sdk_include), *inc]
    lift = cc1_line(sdk, gen_flags, "chunk.c")
    tables = cc1_line(sdk, tab_flags, "modules.c")
    res = resource_dir(lift)
    # Each PC root becomes a kit folder; a path ends at a '/' or the argument's end, so the SDK's target/include
    # never swallows target/include_common.
    roots = [(str(sdk_include), "include/sdk"), (str(sdk), "sysroot"), (str(runtime), "include/runtime"),
             (res, "include/res")]
    roots.sort(key=lambda r: -len(r[0]))

    include_flags = {"-I", "-isystem", "-internal-isystem", "-internal-externc-isystem", "-iquote", "-idirafter"}

    def map_arg(a: str, copy: bool) -> str:
        for old, new in roots:
            i = a.find(old)
            if i >= 0 and (len(a) == i + len(old) or a[i + len(old)] == "/"):
                rest = a[i + len(old):]
                src = Path(old + rest)
                dest = kit / new / rest.lstrip("/")
                if copy and src.is_dir() and not dest.exists():
                    shutil.copytree(src, dest)
                dest.mkdir(parents=True, exist_ok=True)   # -isysroot, -resource-dir: must exist, need no files
                return a[:i] + "{kit}/" + new + rest
        return a.replace(str(Path.cwd()), "{kit}")

    for name, cc1 in (("cc1-lift.txt", lift), ("cc1-tables.txt", tables)):
        mapped = [map_arg(a, i > 0 and cc1[i - 1] in include_flags or a.startswith("-I")) for i, a in enumerate(cc1)]
        left = [a for a in mapped if str(ROOT) in a or "/usr/" in a or "/home/" in a]
        if left:
            raise SystemExit(f"cc1 arguments still name PC paths: {left[:5]}")
        # a title cannot chdir: cc1 resolves relative paths against this
        (kit / name).write_text("\n".join(["-working-directory", "{kit}", *mapped]) + "\n")

    # link lines, as prepare_ps5.py's link_ps5_eboot runs them
    link = kit / "link"
    link.mkdir()
    work = Path(tempfile.mkdtemp())
    if layout["kind"] == "dev":
        app_crt, agc_stubs = prep._ensure_dev_crt_and_stubs(layout, work)
    else:
        app_crt, agc_stubs = layout["app_crt"], layout["agc_stubs"]
    combined = work / "combined.o"
    flags, inputs, has_localeconv = prep.final_link_args(layout, work, app_crt, agc_stubs, combined)
    # the checks prepare_ps5.py makes on the final link besides the null imports
    (kit / "link-checks.txt").write_text("localeconv\n" if has_localeconv else "")
    copied: dict[str, str] = {}

    def kit_file(p: str, sub: str = "") -> str:
        src = Path(p)
        if p not in copied:
            dest = link / sub / src.name
            dest.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(src, dest)
            copied[p] = "{kit}/" + str(dest.relative_to(kit))
        return copied[p]

    final = []
    for i, a in enumerate([*flags, *inputs]):
        prev = ([*flags, *inputs][i - 1]) if i else ""
        if a == str(combined):
            final.append("{combined}")
        elif prev == "-L" and Path(a).is_dir():
            final.append("{kit}/link/" + ("sdk_lib" if Path(a) == layout["sdk_lib"] else "ld"))
            for f in Path(a).iterdir():
                if f.is_file() and f.suffix in (".so", ".a", ".ld", ".map", ".script"):   # dependent libraries (libc++ names pthread) too
                    kit_file(str(f), "sdk_lib" if Path(a) == layout["sdk_lib"] else "ld")
        elif a.startswith("/") and Path(a).is_file():
            final.append(kit_file(a, "sdk_lib" if Path(a).parent == layout["sdk_lib"] else ""))
        else:
            final.append(a)
    (kit / "link-final.txt").write_text("\n".join(final) + "\n")
    rt_obj = kit_file(str(layout["rt_obj"]))
    (kit / "link-r.txt").write_text("\n".join([*prep.RELOCATABLE_ARGS, rt_obj, "{objects}"]) + "\n")
    # ps5link's stubs, as prepare_ps5.py hands them to ps5-native-tool: --stub files first, then the SDK's *.so
    stubs = [kit_file(str(s)) for s in agc_stubs] + [kit_file(str(s), "sdk_lib")
                                                     for s in sorted(layout["sdk_lib"].glob("*.so"))]
    (kit / "stubs.txt").write_text("\n".join(s.removeprefix("{kit}/") for s in stubs) + "\n")
    shutil.rmtree(work, ignore_errors=True)

    # versions: build id -> RtGame.version, its patch table and its RomFS's file count
    (kit / "patches").mkdir()
    lines = []
    for v in VERSIONS:
        shutil.copy2(v.patches, kit / "patches" / v.patches.name)
        lines.append(f"{v.main_build_id} {v.number} patches/{v.patches.name} {v.romfs_files}")
    (kit / "versions.txt").write_text("\n".join(lines) + "\n")
    # what the install writes beside eboot.bin (prepare_ps5.py's link_ps5_eboot): the runtime's identity and the
    # sequence-node tables of each version (seqwatch.c)
    title = kit / "title"
    title.mkdir()
    (title / "meta.txt").write_text(f"title_id {prep.TITLE_ID}\nport_version {layout['port_version']}\n"
                                    f"rt_game_id {layout['rt_game_id']}\nprofile {prep.PROFILE}\n")
    for seq in [] if args.release else sorted(ROOT.glob("build/seq_nodes*.tsv")):
        shutil.copy2(seq, title / seq.name)
    size = sum(f.stat().st_size for f in kit.rglob("*") if f.is_file())
    print(f"{kit}: {size / 2**20:.0f} MiB, {sum(1 for f in kit.rglob('*') if f.is_file())} files")


if __name__ == "__main__":
    main()
