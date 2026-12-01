"""Build the game-free "Pit Stop Clang Bench" title (PPSA99194) and its job list, for phase 2 of the on-console build.

Why: a payload started by elfldr/shsrv only gets the system's five CPUs, so it cannot tell whether a "Build on this
PS5" button would be fast enough. A title gets CPUs 0-12. This links clang's frontend (from build_clang_ps5.py's
build tree) into a title that runs the compiles in-process on 1..N threads (tools/ps5/clang_bench.cpp) and writes
the timings to /data/clangprobe/bench/result.txt. The game's own title id is not touched.

How:
    uv run tools/ps5/build_clang_bench.py              title in build/ps5-clang/bench-title/dist/PPSA99194
    uv run tools/ps5/build_clang_bench.py --jobs-only  only bench/jobs.txt
Needs build/ps5-stack (build_smoke.py's checkouts), build/ps5-clang (build_clang_ps5.py) and the probe sources in
build/ps5-clang/probe (docs/ps5/on-console-build.md). The job list holds file names only, never game code.
"""

import argparse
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
# A title's C heap is its flexible memory, and the kernel caps that at 1 GiB ("kernel.flexibleMemorySize ... max:
# 1073741824", klog 01/12/2026: 6 GiB refused at launch). Compiles take ~300 MiB each (436 MiB for main_table.c), so
# more than ~3 at once need an allocator backed by direct memory; the runs go from 1 to 8 threads to find the limit.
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


def link(build: Path, objs: list[Path]) -> Path:
    libs = sorted(str(p) for p in (CLANG / "ps5/lib").glob("lib*.a")
                  if p.name.startswith(("libclang", "libLLVM")))
    # The stubs' libc names also exist in the SDK's .so stubs, so lld would export them; ps5-native-tool refuses a
    # title that exports anything.
    names = re.findall(r"^\S[^(]*?\b(\w+)\(", (ROOT / "tools/ps5/clang_bench_stubs.c").read_text(), re.M)
    local = build / "stubs-local.map"
    local.write_text("{\n    local:\n" + "".join(f"        {n};\n" for n in names) + "};\n")
    subprocess.run(["bash", str(WORK / "ps5/tools/link-title.sh"), str(build), str(VULKAN), str(SDK),
                    *map(str, objs), "--version-script", str(local), "--start-group", *libs, "--end-group"],
                   check=True)
    return WORK / "dist" / TITLE_ID


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--jobs-only", action="store_true")
    args = parser.parse_args()
    print(write_jobs())
    if args.jobs_only:
        return
    build = title_files()
    folder = link(build, compile_bench(build))
    eboot = folder / "eboot.bin"
    print(f"{eboot}: {eboot.stat().st_size / 2**20:.1f} MiB")


if __name__ == "__main__":
    main()
