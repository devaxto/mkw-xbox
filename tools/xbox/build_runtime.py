"""Compile the MKW runtime for the Xbox UWP host (MKW_GPU=null first).

Selects UWP platform files, skips SDL/Vulkan/launcher/probes, and writes
objects into build/xbox-rt-obj. Link them with the game objects from
compile_game.py into xboxhost via xboxhost/src/build.ps1 -WithRuntime.

  py -3 tools/xbox/build_runtime.py --jobs 2
"""

from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor, as_completed
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
RUNTIME = ROOT / "runtime"
OUT = ROOT / "build" / "xbox-rt-obj"
GEN = ROOT / "build" / "generated-180"
EXEFS = ROOT / "build" / "xbox-game" / "exefs"
CLANG_CL = Path(os.environ.get("CLANG_CL", r"C:\Program Files\LLVM\bin\clang-cl.exe"))
VULKAN_INC = ROOT / "build" / "xbox-deps" / "Vulkan-Headers" / "include"
VMA_INC = ROOT / "build" / "xbox-deps" / "vma"
ZSTD_INC = ROOT / "build" / "xbox-deps" / "zstd" / "include"

sys.path.insert(0, str(ROOT / "tools" / "build"))
sys.path.insert(0, str(ROOT / "recomp"))
from build import game_id, module_glue, port_version  # noqa: E402
from layout import DEFAULT, placement_defines  # noqa: E402
import hud_layouts  # noqa: E402

PLATFORM_KEEP = {
    "common",
    "prot_watch",
    "uwp_mem",
    "uwp_sync",
    "uwp_fs",
    "uwp_sys",
    "win32_fiber",
    "win32_mem_scan",
    # win32_jmp is desktop CET asm; UWP uses setjmp via plat_jmp.h (MKW_UWP_NATIVE)
}
SDL_EXCLUDE = {
    "gfx_window_sdl.c",
    "input_sdl.c",
    "menu_sdl.cpp",
    "imgui_impl_sdl3.cpp",
    "imgui_impl_sdlrenderer3.cpp",
    "imgui_impl_vulkan.cpp",
    # Desktop-only until SDL3/UWP or dedicated stubs exist:
    "input_power.c",
    "switch2.c",
    "wheel.c",
    "plugin.c",
    "mod_page_ui.cpp",
    # Codecs: no opus/vpx in the first APPX (movies stay skipped via MKW_SKIP_MOVIES).
    "ov_codec.c",
    "ov_media.c",
    "swkbd_sdl.c",
}
DIR_EXCLUDE = {
    ("runtime", "ui", "launcher"),
    ("runtime", "gfx", "vk"),
    ("runtime", "gfx", "cap"),
    ("runtime", "probes"),
}


def keep_source(path: Path) -> bool:
    if path.suffix not in {".c", ".cpp"}:
        return False
    rel = path.relative_to(ROOT)
    parts = rel.parts
    if parts[:3] in DIR_EXCLUDE or parts[:2] in {("runtime", "probes")}:
        return False
    # uwp_fb: soft-present OOM'd on console (4K deswizzle); keep sources, skip link until D3D12 backend.
    if path.name in SDL_EXCLUDE or path.name == "uwp_fb.c":
        return False
    if path.stem.startswith(("ps5_", "linux")) or path.stem.endswith("_win"):
        return False
    if parts[:2] == ("runtime", "platform") and path.stem not in PLATFORM_KEEP:
        if path.stem.startswith("uwp_"):
            return True
        return False
    if path.name in {
        "gfx_present.c",
        "gfx_hdr.c",
        "gfx_rdx.c",
        "ps5_window.c",
        "main.c",
        "plugin_overlay.cpp",  # ImGui overlay; UWP null GPU has no ImGui
        "pad_icons.cpp",       # ImGui pad glyphs
    }:
        return False  # main.c: UWP entry is wWinMain + uwp_rt_run.c
    # ImGui / menu overlay not used with MKW_GPU=null boot screen off
    if "imgui" in path.name.lower():
        return False
    if parts[:3] == ("runtime", "ui", "menu"):
        return False
    return True


def sources() -> list[Path]:
    return sorted(p for p in RUNTIME.rglob("*") if keep_source(p))


def compile_one(src: Path, out: Path, flags: list[str]) -> str:
    stamp = out.with_suffix(out.suffix + ".ok")
    if out.is_file() and stamp.is_file() and stamp.stat().st_mtime >= src.stat().st_mtime:
        return ""
    out.parent.mkdir(parents=True, exist_ok=True)
    stamp.unlink(missing_ok=True)
    cmd = [str(CLANG_CL), *flags, f"/Fo{out}", str(src)]
    r = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if r.returncode:
        return f"{src}: exit {r.returncode}\n{(r.stderr or r.stdout or '')[-2500:]}"
    stamp.write_text("ok\n", encoding="utf-8")
    return ""


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--jobs", type=int, default=2)
    ap.add_argument("--gen", type=Path, default=GEN)
    ap.add_argument("--exefs", type=Path, default=EXEFS)
    ap.add_argument("--list", action="store_true")
    args = ap.parse_args()
    srcs = sources()
    if args.list:
        for s in srcs:
            print(s.relative_to(ROOT))
        print(f"total {len(srcs)}", file=sys.stderr)
        return 0
    if not CLANG_CL.is_file():
        sys.exit(f"missing {CLANG_CL}")
    if not VULKAN_INC.is_dir():
        sys.exit(f"missing Vulkan headers at {VULKAN_INC}")
    if not ZSTD_INC.is_dir():
        sys.exit(f"missing zstd headers at {ZSTD_INC}")
    sdk = os.environ.get("WindowsSdkDir", "")
    sdk_version = os.environ.get("WindowsSDKVersion", "").rstrip("\\/")
    cppwinrt = Path(sdk) / "Include" / sdk_version / "cppwinrt"
    if not sdk or not sdk_version or not (cppwinrt / "winrt" / "Windows.Gaming.Input.h").is_file():
        sys.exit("Open a Visual Studio x64 Developer PowerShell with a Windows SDK containing C++/WinRT.")
    OUT.mkdir(parents=True, exist_ok=True)
    (OUT / "guest_layout.h").write_text("#pragma once\n" + placement_defines(DEFAULT), encoding="utf-8")
    (OUT / "hud_layouts.h").write_text(hud_layouts.header_text(), encoding="utf-8")
    # defaults + modules tables
    defaults = OUT / "defaults.c"
    defaults.write_text(
        '#include "gamelib.h"\n'
        'const char rt_default_exefs[] = "D:/DevelopmentFiles/mkw/exefs";\n'
        'const char rt_default_romfs[] = "D:/DevelopmentFiles/mkw/mkw.nup";\n'
        'const char rt_default_profile[] = "LocalState/profile";\n'
        f"const char rt_port_version[] = {json.dumps(port_version())};\n"
        "const RtGame *rt_game_builtin(void);\n",
        encoding="utf-8",
    )
    if args.gen.is_dir() and args.exefs.is_dir():
        (OUT / "modules.c").write_text(module_glue(args.gen, args.exefs, False), encoding="utf-8")
        srcs = srcs + [OUT / "modules.c"]
    srcs = srcs + [defaults]

    inc_dirs = sorted(
        {RUNTIME, *(p.parent for p in RUNTIME.rglob("*.h")), OUT, args.gen, VULKAN_INC, VMA_INC, ZSTD_INC}
    )
    gid = game_id()
    flags = [
        "/nologo",
        "/c",
        "/W0",
        "/O2",
        "/GS-",
        "/DUNICODE",
        "/D_UNICODE",
        "/DWINAPI_FAMILY=WINAPI_FAMILY_APP",
        "/DMKW_UWP_NATIVE=1",
        "/DIMGUI_DISABLE_DEFAULT_SHELL_FUNCTIONS",
        "/Dstrcasecmp=_stricmp",
        "/Dstrncasecmp=_strnicmp",
        "/Dstrtok_r=strtok_s",
        "/D_USE_MATH_DEFINES",
        f'/DRT_GAME_ID="{gid}"',
        "/clang:-march=x86-64-v3",
        "/clang:-fno-strict-aliasing",
        "/FIzstd_errors.h",
        *[f"/I{d}" for d in inc_dirs],
    ]
    print(f"build_runtime: {len(srcs)} sources -> {OUT} jobs={args.jobs}", flush=True)
    t0 = time.monotonic()
    done = failed = 0
    errors: list[str] = []
    with ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
        futs = {}
        for src in srcs:
            rel = src.relative_to(ROOT if src.is_relative_to(ROOT) else OUT.parent)
            out = OUT / (str(rel).replace("\\", "/").replace("/", "_") + ".obj")
            # GNU dialect (asm / typeof): clang-cl's MSVC mode rejects these.
            if src.name in {"kernel_preempt.c", "nvn2.c"}:
                clang = Path(os.environ.get("CLANG", r"C:\Program Files\LLVM\bin\clang.exe"))
                gnu = [
                    str(clang),
                    "-target",
                    "x86_64-pc-windows-msvc",
                    "-std=gnu17",
                    "-O2",
                    "-fno-strict-aliasing",
                    "-DUNICODE",
                    "-D_UNICODE",
                    "-DWINAPI_FAMILY=WINAPI_FAMILY_APP",
                    "-DMKW_UWP_NATIVE=1",
                    "-Dstrcasecmp=_stricmp",
                    "-Dstrncasecmp=_strnicmp",
                    f'-DRT_GAME_ID="{gid}"',
                    *[f"-I{d}" for d in inc_dirs],
                    "-c",
                    str(src),
                    "-o",
                    str(out),
                ]

                def compile_gnu(cmd: list[str] = gnu, source: Path = src, object_path: Path = out) -> str:
                    stamp = object_path.with_suffix(object_path.suffix + ".ok")
                    if (
                        object_path.is_file()
                        and stamp.is_file()
                        and stamp.stat().st_mtime >= source.stat().st_mtime
                    ):
                        return ""
                    object_path.parent.mkdir(parents=True, exist_ok=True)
                    r = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
                    if r.returncode:
                        return f"{source}: exit {r.returncode}\n{(r.stderr or r.stdout or '')[-2500:]}"
                    stamp.write_text("ok\n", encoding="utf-8")
                    return ""

                futs[pool.submit(compile_gnu)] = src
                continue
            lang = ["/std:c++20", "/EHsc", f"/I{cppwinrt}"] if src.suffix == ".cpp" else ["/std:c17"]
            futs[pool.submit(compile_one, src, out, flags + lang)] = src
        for fut in as_completed(futs):
            err = fut.result()
            if err:
                failed += 1
                errors.append(err)
                print(f"FAIL {futs[fut].name}", flush=True)
                if failed >= 25:
                    pool.shutdown(wait=False, cancel_futures=True)
                    break
            else:
                done += 1
                if done % 25 == 0:
                    print(f"  {done}/{len(srcs)} ({time.monotonic() - t0:.0f}s)", flush=True)
    print(f"build_runtime: done={done} failed={failed} in {time.monotonic() - t0:.1f}s", flush=True)
    if errors:
        print(errors[0], file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
