"""Build the game-free "Pit Stop Clang Bench" title (PPSA99194) and its job list, for phase 2 of the on-console build.

Why: a payload started by elfldr/shsrv only gets the system's five CPUs, so it cannot tell whether a "Build on this
PS5" button would be fast enough. A title gets CPUs 0-12. This links clang's frontend (from build_clang_ps5.py's
build tree) into a title that runs the compiles in-process on 1..N threads (tools/ps5/clang_bench.cpp) and writes
the timings to /data/clangprobe/bench/result.txt. The game's own title id is not touched.

How:
    uv run tools/ps5/build_clang_bench.py              title in build/ps5-clang/bench-title/dist/PPSA99194
    uv run tools/ps5/build_clang_bench.py --jobs-only  only bench/jobs.txt
    uv run tools/ps5/build_clang_bench.py --program rlift   the same title running rlift (tools/ps5/rlift_title.c) on the
                                                        console's ExeFS, args in bench-title/rlift/args.txt
    uv run tools/ps5/build_clang_bench.py --program ps5build   the same title running the console build
                                                        (ps5build/build.c via tools/ps5/ps5build_title.c), clang and
                                                        lld linked in; the kit comes from ps5build/kit.py
    uv run tools/ps5/build_clang_bench.py --program shaderc --list LIST
                                                        the same title compiling GLSL with shaderc
                                                        (tools/ps5/shaderc_check.c, build_shaderc_ps5.py's library); LIST is
                                                        "STAGE GLSL_PATH" lines, packed into bench-title/shaderc/pack.bin
Needs build/ps5-stack (build_smoke.py's checkouts), build/ps5-clang (build_clang_ps5.py) and the probe sources in
build/ps5-clang/probe (docs/ps5/on-console-build.md). The job list holds file names only, never game code.
"""

import argparse
import importlib.util
import json
import re
import shlex
import shutil
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
STACK = ROOT / "build/ps5-stack"
VULKAN = STACK / "PS5_Vulkan"
SDK = VULKAN / ".deps/native/ps5-payload-sdk"   # the SDK titles link with (libps5platform, libc.prx)
TEMPLATE = STACK / "PS5_VulkanTemplate"
CLANG = ROOT / "build/ps5-clang"
WORK = CLANG / "bench-title"
PROBE = CLANG / "probe"
TITLE_ID = "PPSA99194"
TITLE_NAME = "Pit Stop Clang Bench"
CONSOLE_W = "/data/clangprobe/w"
# The kernel caps flexible memory at 1 GiB ("kernel.flexibleMemorySize ... max: 1073741824", klog 01/12/2026: 6 GiB
# refused at launch). It is not the title's heap: link-title.sh wraps malloc to the platform layer's direct-memory heap
# (ps5platform/heap.h), and flexible memory serves libc's own heap and the system libraries.
FLEXIBLE_MIB = 1024
FILES8 = ["main_0127", "main_0128", "main_0129", "main_0147", "main_0148", "main_0151", "main_0155", "main_0156"]


def cc1_args(name: str) -> list[str]:
    """The cc1 command line the PC's clang 21.1.8 driver makes for one probe file, with console paths."""
    flags = (PROBE / "flags.txt").read_text().split()
    work = PROBE / "w"
    out = subprocess.run(["/opt/ps5-payload-sdk/bin/clang", "-###", *flags, "-c", f"{name}.c", "-o", f"{name}.title.o"],
                         cwd=work, capture_output=True, text=True, check=True).stderr
    line = next(ln for ln in out.splitlines() if '"-cc1"' in ln)
    args = shlex.split(line)[2:]          # drop the driver path and "-cc1"
    # -disable-free makes cc1 leak its whole CompilerInstance on purpose (fine for one process per file).
    args = [a for a in args if a != "-disable-free"]
    args = [a.replace(str(work), CONSOLE_W) for a in args]
    # A title cannot chdir: cc1 resolves the relative inputs and include paths against -working-directory (the file
    # names, and so the objects, stay as on the PC); the output just needs an absolute path.
    out = args.index("-o") + 1
    args[out] = f"{CONSOLE_W}/{args[out]}"
    return ["-working-directory", CONSOLE_W, *args]


def write_jobs() -> Path:
    # Smallest first: if memory runs out, the earlier runs' results are already in result.txt.
    runs = [("single", 1, ["main_0149"]), ("t2", 2, FILES8), ("t3", 3, FILES8), ("t4", 4, FILES8),
            ("t8", 8, FILES8)]
    lines = []
    for label, threads, names in runs:
        lines.append(f"run {label} {threads}")
        lines += ["job " + "\t".join(cc1_args(n)) for n in names]
    path = WORK / "bench/jobs.txt"
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text("\n".join(lines) + "\n")
    return path


def title_files() -> Path:
    ps5 = WORK / "ps5"
    (ps5 / "tools").mkdir(parents=True, exist_ok=True)
    (ps5 / "sce_sys").mkdir(parents=True, exist_ok=True)
    shutil.copy(TEMPLATE / "ps5/tools/link-title.sh", ps5 / "tools/link-title.sh")
    # link-title.sh ends by staging licence notices from the title's own git checkout, which a template-made title
    # is. This private test title is never distributed, so its notice step stages nothing.
    (ps5 / "tools/stage-notices.py").write_text("# Private test title: no licence notices to stage.\n")
    param = json.loads((ROOT / "build/ps5-smoke/title/ps5/sce_sys/param.json").read_text())
    param.update(titleId=TITLE_ID, conceptId=TITLE_ID[4:], contentId=f"UP9000-{TITLE_ID}_00-PITSTOPCLANGBNCH")
    param["localizedParameters"]["en-US"]["titleName"] = TITLE_NAME
    param.setdefault("kernel", {})["flexibleMemorySize"] = FLEXIBLE_MIB << 20
    (ps5 / "sce_sys/param.json").write_text(json.dumps(param, indent=2) + "\n")
    shutil.copy(ROOT / "docs/images/icon0.png", ps5 / "sce_sys/icon0.png")
    build = WORK / "build"
    build.mkdir(exist_ok=True)
    (build / "samples.txt").write_text("base")
    return build


def compile_bench(build: Path) -> list[Path]:
    obj = build / "clang_bench.o"
    includes = [CLANG / "src/llvm/include", CLANG / "ps5/include", CLANG / "src/clang/include",
                CLANG / "ps5/tools/clang/include"]
    env = {"PS5_PAYLOAD_SDK": str(SDK), "PATH": "/usr/bin:/bin", "PS5_CLANG": shutil.which("clang") or "clang"}
    subprocess.run(["sh", str(VULKAN / "tooling/prospero-clang18"), "-std=c++17", "-O2", "-fno-rtti",
                    "-fno-exceptions", "-fPIC", *(f"-I{p}" for p in includes),
                    "-c", str(ROOT / "tools/ps5/clang_bench.cpp"), "-o", str(obj)], env=env, check=True)
    stubs = build / "clang_bench_stubs.o"
    subprocess.run(["sh", str(VULKAN / "tooling/prospero-clang18"), "-std=c11", "-O2", "-fPIC",
                    "-c", str(ROOT / "tools/ps5/clang_bench_stubs.c"), "-o", str(stubs)], env=env, check=True)
    return [obj, stubs]


# --program rlift: the native generator (rlift/) on the console's own ExeFS, the same test title (tools/ps5/rlift_title.c)
RLIFT_ARGS = ["--exefs", "/data/homebrew/PPSA99193/exefs", "--out", "/data/clangprobe/rlift/out", "--guest-layout",
              "ps5-high144", "--patches", "/data/clangprobe/rlift/patches.txt", "--jobs", "12", "--stack-mb", "16"]


def compile_rlift(build: Path) -> list[Path]:
    env = {"PS5_PAYLOAD_SDK": str(SDK), "PATH": "/usr/bin:/bin", "PS5_CLANG": shutil.which("clang") or "clang"}
    sources = [p for p in sorted((ROOT / "rlift").glob("*.c")) if p.name not in ("main.c", "replay.c")]
    sources += [ROOT / "tools/ps5/rlift_title.c", ROOT / "tools/ps5/clang_bench_stubs.c"]
    objs = []
    for src in sources:
        obj = build / f"rlift_{src.stem}.o"
        subprocess.run(["sh", str(VULKAN / "tooling/prospero-clang18"), "-std=gnu11", "-O2", "-fPIC",
                        f"-I{ROOT / 'rlift'}", "-c", str(src), "-o", str(obj)], env=env, check=True)
        objs.append(obj)
    args = WORK / "rlift/args.txt"
    args.parent.mkdir(parents=True, exist_ok=True)
    args.write_text("\n".join(RLIFT_ARGS) + "\n")
    return objs


# --program shaderc: GLSL -> SPIR-V on the console through build_shaderc_ps5.py's libshaderc (tools/ps5/shaderc_check.c)
SHADERC = ROOT / "build/ps5-shaderc"
ZSTD = STACK / "deps/zstd-1.5.7/lib"   # the game's zstd build (libzstd.a, zstd.h): extract.c opens the shader archives


def compile_shaderc(build: Path, glsl_list: Path) -> list[Path]:
    env = {"PS5_PAYLOAD_SDK": str(SDK), "PATH": "/usr/bin:/bin", "PS5_CLANG": shutil.which("clang") or "clang"}
    objs = []
    for src in (ROOT / "tools/ps5/shaderc_check.c", ROOT / "tools/ps5/clang_bench_stubs.c"):
        obj = build / f"shaderc_{src.stem}.o"
        subprocess.run(["sh", str(VULKAN / "tooling/prospero-clang18"), "-std=gnu11", "-O2", "-fPIC",
                        "-DSHADERC_CHECK_TITLE", f"-I{SHADERC / 'src/libshaderc/include'}", "-c", str(src),
                        "-o", str(obj)], env=env, check=True)
        objs.append(obj)
    # One file to send: FTP pays per file, and 1.0.0 has 11,587 programs.
    pack = WORK / "shaderc/pack.bin"
    pack.parent.mkdir(parents=True, exist_ok=True)
    with pack.open("wb") as out:
        out.write(b"shaderc-pack\n")
        for line in glsl_list.read_text().splitlines():
            stage, path = line.split(" ", 1)
            data = Path(path).read_bytes()
            out.write(f"{stage} {Path(path).name} {len(data)}\n".encode() + data)
    print(f"{pack}: {pack.stat().st_size / 2**20:.1f} MiB")
    return [*objs, SHADERC / "ps5/libshaderc/libshaderc_combined.a"]


def hide_definitions(obj: Path) -> None:
    """Every function obj defines made hidden: the SDK's .so stubs name these libc functions too, so lld would export
    them, and a title may export nothing (ps5-native-tool, ps5link). An attribute in the source does not win over the
    SDK headers' own visibility; the bench title's version script does the same for its link alone."""
    nm = shutil.which("llvm-nm-21") or "llvm-nm"
    objcopy = shutil.which("llvm-objcopy-21") or "llvm-objcopy"
    defined = subprocess.run([nm, "--defined-only", "--extern-only", "--format=just-symbols", str(obj)],
                             capture_output=True, text=True, check=True).stdout.split()
    subprocess.run([objcopy, *(f"--set-symbol-visibility={n}=hidden" for n in defined), str(obj)], check=True)


# --program ps5build: the whole code half of a build (ps5build/), with clang and lld linked in
def compile_ps5build(build: Path, program: Path | None = None) -> list[Path]:
    """The console build's objects for a title: program is its entry (default the test title's ps5build_title.c;
    ps5build/placeholder.py passes ps5build/engine.c)."""
    env = {"PS5_PAYLOAD_SDK": str(SDK), "PATH": "/usr/bin:/bin", "PS5_CLANG": shutil.which("clang") or "clang"}
    cc = ["sh", str(VULKAN / "tooling/prospero-clang18")]
    c = [*sorted(p for p in (ROOT / "rlift").glob("*.c") if p.name not in ("main.c", "replay.c")),
         *sorted(p for p in (ROOT / "ps5link").glob("*.c") if p.name != "main.c"),
         *(ROOT / "ps5build" / f for f in ("build.c", "shaders.c", "extract.c", "nup.c", "install.c", "hooks.c")),
         program or ROOT / "tools/ps5/ps5build_title.c", ROOT / "tools/ps5/clang_bench_stubs.c"]
    # the shader translator's files, from sm86/native/build.py by path ("build" is tools/build/build.py elsewhere)
    spec = importlib.util.spec_from_file_location("sm86_native_build", ROOT / "sm86/native/build.py")
    sm86 = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(sm86)
    c += [ROOT / "sm86/native" / s for s in sm86.SOURCES]
    extra_inc = [f"-I{SHADERC / 'src/libshaderc/include'}", f"-I{ZSTD}"]
    includes = [CLANG / "src/llvm/include", CLANG / "ps5/include", CLANG / "src/clang/include",
                CLANG / "ps5/tools/clang/include", CLANG / "src/lld/include"]
    objs = []
    for src in c:
        obj = build / f"ps5build_{src.parent.name}_{src.stem}.o"
        std = "-std=c11" if src.parent.name == "native" else "-std=gnu11"   # sm86/native/build.py's
        subprocess.run([*cc, std, "-O2", "-fPIC", *extra_inc, "-c", str(src), "-o", str(obj)], env=env, check=True)
        if src.name == "clang_bench_stubs.c":
            hide_definitions(obj)
        objs.append(obj)
    for src in (ROOT / "ps5build/compile.cpp", ROOT / "ps5build/link.cpp"):
        obj = build / f"ps5build_{src.stem}.o"
        subprocess.run([*cc, "-std=c++17", "-O2", "-fno-rtti", "-fno-exceptions", "-fPIC",
                        *(f"-I{p}" for p in includes), "-c", str(src), "-o", str(obj)], env=env, check=True)
        objs.append(obj)
    return objs


def link(build: Path, objs: list[Path], with_clang: bool = True, with_lld: bool = False) -> Path:
    prefixes = ("libclang", "libLLVM", *(("liblld",) if with_lld else ()))
    libs = sorted(str(p) for p in (CLANG / "ps5/lib").glob("lib*.a")
                  if p.name.startswith(prefixes)) if with_clang else []
    # The stubs' libc names also exist in the SDK's .so stubs, so lld would export them; ps5-native-tool refuses a
    # title that exports anything.
    names = re.findall(r"^\S[^(]*?\b(\w+)\(", (ROOT / "tools/ps5/clang_bench_stubs.c").read_text(), re.M)
    local = build / "stubs-local.map"
    local.write_text("{\n    local:\n" + "".join(f"        {n};\n" for n in names) + "};\n")
    subprocess.run(["bash", str(WORK / "ps5/tools/link-title.sh"), str(build), str(VULKAN), str(SDK),
                    *map(str, objs), "--version-script", str(local),
                    *(["--start-group", *libs, "--end-group"] if libs else [])],
                   check=True)
    return WORK / "dist" / TITLE_ID


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--jobs-only", action="store_true")
    parser.add_argument("--program", choices=("clang", "rlift", "shaderc", "ps5build"), default="clang",
                        help="clang: the compile bench; rlift: the native generator on the console's ExeFS; "
                             "shaderc: GLSL to SPIR-V")
    parser.add_argument("--list", type=Path, help="--program shaderc: the \"STAGE GLSL_PATH\" list to pack")
    args = parser.parse_args()
    if args.program == "rlift":
        build = title_files()
        folder = link(build, compile_rlift(build), with_clang=False)
        print(WORK / "rlift/args.txt")
    elif args.program == "ps5build":
        build = title_files()
        objs = [*compile_ps5build(build), SHADERC / "ps5/libshaderc/libshaderc_combined.a", ZSTD / "libzstd.a"]
        folder = link(build, objs, with_clang=True, with_lld=True)
    elif args.program == "shaderc":
        if not args.list:
            parser.error("--program shaderc needs --list")
        build = title_files()
        folder = link(build, compile_shaderc(build, args.list), with_clang=False)
    else:
        print(write_jobs())
        if args.jobs_only:
            return
        build = title_files()
        folder = link(build, compile_bench(build))
    eboot = folder / "eboot.bin"
    print(f"{eboot}: {eboot.stat().st_size / 2**20:.1f} MiB")


if __name__ == "__main__":
    main()
