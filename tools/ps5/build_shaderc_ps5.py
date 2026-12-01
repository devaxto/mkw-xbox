"""Build shaderc (GLSL -> SPIR-V, glslc's library) from the exact sources of the builder's pinned glslc, for the PC and for
a PS5 title, as one static library each: build/ps5-shaderc/{host,ps5}/libshaderc_combined.a.

Why: the shader step of a build on the console needs glslc's work (`glslc --target-env=vulkan1.3 -O`) inside a title,
and the SPIR-V must be byte-identical to what the PC builder makes (tools/build/dist.py pins conda-forge shaderc
2026.4, glslang 16.6.0 and SPIRV-Tools 2026.4; conda builds shaderc against those two packages, so those tags are
used here, not the commits shaderc's own DEPS names). The host build exists to prove that against the conda glslc;
docs/ps5/on-console-build.md has the results.

How: uv run tools/ps5/build_shaderc_ps5.py [--target host|ps5|both] [--jobs N]
Needs cmake, ninja, a host clang, and for ps5 the title SDK of build/ps5-stack (build_smoke.py's checkouts).
"""

import argparse
import hashlib
import shutil
import subprocess
import tarfile
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
WORK = ROOT / "build/ps5-shaderc"
SDK = ROOT / "build/ps5-stack/PS5_Vulkan/.deps/native/ps5-payload-sdk"   # the SDK titles link with
# (name, url, sha256, folder inside shaderc's tree). Hashes taken at the first download, 01/12/2026.
SOURCES = [
    ("shaderc", "https://github.com/google/shaderc/archive/refs/tags/v2026.4.tar.gz",
     "f06ce5bcca94e5df7f34e115743597d0ad2e13c5fe9213c67dc8c76031241947", ""),
    ("glslang", "https://github.com/KhronosGroup/glslang/archive/refs/tags/16.6.0.tar.gz",
     "9c09b901149c729df745057dafa815278aaa101b84d2b6e14f16a42de52f97f2", "third_party/glslang"),
    ("spirv-tools", "https://github.com/KhronosGroup/SPIRV-Tools/archive/refs/tags/v2026.4.tar.gz",
     "92df4c377603f086c3d2a1eb2bd9b8f883a73ca890fb939d78a0cecdcc01686c", "third_party/spirv-tools"),
    # the commit SPIRV-Tools v2026.4's DEPS names
    ("spirv-headers", "https://github.com/KhronosGroup/SPIRV-Headers/archive/496543121ce6419f23d6fa5d7194ba66c36212d2.tar.gz",
     "a9bb9c48713245eacf97cc539b6f1d45405a92d8813f8b82e635f0a085ee9898", "third_party/spirv-headers"),
]
# Not SHADERC_SKIP_INSTALL: shaderc 2026.4 then hands glslang a generator expression for GLSLANG_ENABLE_INSTALL (always
# true in if()) while dropping SPIRV-Tools' export set, and glslang's install(EXPORT) fails. Nothing is installed anyway.
FLAGS = [
    "-DCMAKE_BUILD_TYPE=Release", "-DSHADERC_SKIP_TESTS=ON", "-DSHADERC_SKIP_EXAMPLES=ON",
    "-DSHADERC_SKIP_COPYRIGHT_CHECK=ON", "-DSPIRV_SKIP_EXECUTABLES=ON",
    "-DSPIRV_SKIP_TESTS=ON", "-DENABLE_GLSLANG_BINARIES=OFF", "-DGLSLANG_TESTS=OFF", "-DSPIRV_WERROR=OFF",
    "-DSHADERC_ENABLE_WERROR_COMPILE=OFF", "-DBUILD_SHARED_LIBS=OFF", "-DSPIRV_TOOLS_BUILD_STATIC=ON",
]


def sha256(path: Path) -> str:
    with path.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def sources() -> Path:
    src = WORK / "src"
    stamp = WORK / "src.stamp"
    want = "\n".join(s[2] for s in SOURCES)
    if src.is_dir() and stamp.is_file() and stamp.read_text() == want:
        return src
    shutil.rmtree(src, ignore_errors=True)
    dl = WORK / "dl"
    dl.mkdir(parents=True, exist_ok=True)
    for name, url, digest, sub in SOURCES:
        tar = dl / f"{name}.tar.gz"
        if not tar.is_file() or sha256(tar) != digest:
            print(f"downloading {url}", flush=True)
            urllib.request.urlretrieve(url, tar)
        if sha256(tar) != digest:
            raise SystemExit(f"{tar}: SHA-256 does not match {digest}")
        dest = src / sub if sub else src
        tmp = WORK / f"x-{name}"
        shutil.rmtree(tmp, ignore_errors=True)
        with tarfile.open(tar) as t:
            t.extractall(tmp, filter="data")
        (top,) = tmp.iterdir()
        dest.parent.mkdir(parents=True, exist_ok=True)
        if dest.exists() and not sub:
            raise SystemExit(f"{dest} exists")
        top.rename(dest)
        tmp.rmdir()
    stamp.write_text(want)
    return src


def build(src: Path, target: str, jobs: int) -> Path:
    out = WORK / target
    extra = []
    if target == "ps5":
        extra = [f"-DCMAKE_TOOLCHAIN_FILE={SDK / 'toolchain/prospero.cmake'}", "-DCMAKE_VERBOSE_MAKEFILE=OFF"]
    else:
        extra = ["-DCMAKE_C_COMPILER=clang", "-DCMAKE_CXX_COMPILER=clang++"]
    subprocess.run(["cmake", "-S", src, "-B", out, "-G", "Ninja", *FLAGS, *extra], check=True)
    subprocess.run(["ninja", "-C", out, f"-j{jobs}", "shaderc_combined"], check=True)
    lib = next(out.rglob("libshaderc_combined.a"))
    print(f"{lib}: {lib.stat().st_size / 2**20:.1f} MiB")
    return lib


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--target", choices=("host", "ps5", "both"), default="both")
    ap.add_argument("--jobs", type=int, default=12)
    args = ap.parse_args()
    src = sources()
    for t in ("host", "ps5") if args.target == "both" else (args.target,):
        build(src, t, args.jobs)


if __name__ == "__main__":
    main()
