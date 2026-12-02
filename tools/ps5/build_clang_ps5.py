"""Cross-build clang and lld 21.1.8 to run ON the PS5, for the on-console build probe.

Why: a player without a PC can only build on the console if a C compiler runs there. This builds the same LLVM
version the PC build uses (21.1.8, `prepare_ps5.py`'s lift), so the console's objects can be compared byte for byte
with the PC's. ps5-payload-dev's pacbrew `llvm` package showed that LLVM (14, libraries only) runs on the PS5; this
script is our own, with only the idea taken from it. Findings and the plan for an on-console builder: docs/ps5/on-console-build.md.

How: `uv run tools/ps5/build_clang_ps5.py [--sdk /opt/ps5-payload-sdk] [--jobs 12]`. It downloads and checks the
llvm-project release tarball, applies `tools/ps5/ps5_llvm-*.patch` in name order, builds llvm-tblgen and
clang-tblgen for the PC, then cross-builds `clang` and `lld` with the payload SDK's CMake toolchain. The ELFs land in
build/ps5-clang/dist (`clang`, `ld.lld`, stripped). Nothing of the game is involved.
"""

import argparse
import hashlib
import shutil
import subprocess
import tarfile
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
WORK = ROOT / "build/ps5-clang"
VERSION = "21.1.8"
TARBALL = f"llvm-project-{VERSION}.src.tar.xz"
URL = f"https://github.com/llvm/llvm-project/releases/download/llvmorg-{VERSION}/{TARBALL}"
# The release asset's digest as GitHub lists it (api.github.com/repos/llvm/llvm-project/releases/tags/llvmorg-21.1.8).
SHA256 = "4633a23617fa31a3ea51242586ea7fb1da7140e426bd62fc164261fe036aa142"
# Projects the tarball holds that the probe never builds: skipping them saves ~1.5 GB of extraction.
SKIP = ("/test/", "/unittests/", "/libc/", "/flang/", "/mlir/", "/lldb/")

# Off: everything the compiler does not need, and everything the PS5's libc cannot give (terminfo, libedit,
# backtraces, plugins need dlopen). RTTI off as in a normal LLVM release build.
CROSS_FLAGS = [
    "-DCMAKE_BUILD_TYPE=Release", "-DCMAKE_VERBOSE_MAKEFILE=OFF",
    "-DLLVM_TARGETS_TO_BUILD=X86", "-DLLVM_ENABLE_PROJECTS=clang;lld",
    "-DLLVM_ENABLE_PLUGINS=OFF", "-DLLVM_ENABLE_BACKTRACES=OFF", "-DLLVM_ENABLE_LIBXML2=OFF",
    "-DLLVM_ENABLE_ZLIB=OFF", "-DLLVM_ENABLE_ZSTD=OFF", "-DLLVM_ENABLE_LIBEDIT=OFF", "-DLLVM_ENABLE_LIBPFM=OFF",
    "-DLLVM_ENABLE_CRASH_OVERRIDES=OFF", "-DLLVM_ENABLE_RTTI=OFF",
    # Without this the version string (and every object's .comment) names this checkout's git remote.
    "-DLLVM_APPEND_VC_REV=OFF",
    "-DLLVM_INCLUDE_TESTS=OFF", "-DLLVM_INCLUDE_EXAMPLES=OFF", "-DLLVM_INCLUDE_BENCHMARKS=OFF",
    "-DLLVM_INCLUDE_UTILS=OFF", "-DLLVM_INCLUDE_DOCS=OFF",
    "-DLLVM_BUILD_LLVM_DYLIB=OFF", "-DLLVM_LINK_LLVM_DYLIB=OFF",
    "-DCLANG_ENABLE_STATIC_ANALYZER=OFF", "-DCLANG_ENABLE_ARCMT=OFF", "-DCLANG_BUILD_TOOLS=OFF",
    "-DCLANG_INCLUDE_TESTS=OFF", "-DCLANG_INCLUDE_DOCS=OFF", "-DCLANG_PLUGIN_SUPPORT=OFF",
    "-DCLANG_ENABLE_OBJC_REWRITER=OFF",
]


def sha256(path: Path) -> str:
    with path.open("rb") as file:
        return hashlib.file_digest(file, "sha256").hexdigest()


def fetch() -> Path:
    WORK.mkdir(parents=True, exist_ok=True)
    tar = WORK / TARBALL
    if not tar.is_file() or sha256(tar) != SHA256:
        print(f"downloading {URL}")
        urllib.request.urlretrieve(URL, tar)
    if sha256(tar) != SHA256:
        raise SystemExit(f"{tar}: SHA-256 does not match the release's {SHA256}")
    return tar


def extract(tar: Path) -> Path:
    src = WORK / "src"
    patches = sorted(Path(__file__).resolve().parent.glob("ps5_llvm-*.patch"))
    stamp = WORK / "src.stamp"
    want = SHA256 + "".join(f"\n{p.name} {sha256(p)}" for p in patches)
    if src.is_dir() and stamp.is_file() and stamp.read_text() == want:
        return src
    shutil.rmtree(src, ignore_errors=True)
    top = f"llvm-project-{VERSION}.src"
    with tarfile.open(tar) as archive:
        members = [m for m in archive if not any(s in m.name for s in SKIP)]
        archive.extractall(WORK, members=members, filter="data")
    (WORK / top).rename(src)
    for patch in patches:
        print(f"applying {patch.name}")
        subprocess.run(["patch", "-p1", "-i", str(patch)], cwd=src, check=True)
    stamp.write_text(want)
    return src


def build_host(src: Path, jobs: int) -> Path:
    host = WORK / "host"
    subprocess.run(["cmake", "-S", src / "llvm", "-B", host, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
                    "-DLLVM_ENABLE_PROJECTS=clang", "-DLLVM_TARGETS_TO_BUILD=X86", "-DLLVM_INCLUDE_TESTS=OFF",
                    "-DLLVM_INCLUDE_BENCHMARKS=OFF", "-DLLVM_INCLUDE_EXAMPLES=OFF"], check=True)
    subprocess.run(["ninja", "-C", host, f"-j{jobs}", "llvm-tblgen", "clang-tblgen", "llvm-min-tblgen"],
                   check=True)
    return host / "bin"


def build_cross(src: Path, sdk: Path, host_bin: Path, jobs: int) -> Path:
    # The SDK has no libm: the math functions are in libSceLibcInternal, which prospero-clang links by default.
    # LLVM's CMake links -lm (its atomics check failed on "unable to find library -lm"), so an empty archive stands in.
    stubs = WORK / "stubs"
    stubs.mkdir(exist_ok=True)
    if not (stubs / "libm.a").is_file():
        subprocess.run([sdk / "bin/prospero-ar", "rc", stubs / "libm.a"], check=True)
    out = WORK / "ps5"
    subprocess.run(["cmake", "-S", src / "llvm", "-B", out, "-G", "Ninja",
                    f"-DCMAKE_TOOLCHAIN_FILE={sdk / 'toolchain/prospero.cmake'}",
                    f"-DCMAKE_EXE_LINKER_FLAGS=-L{stubs}", f"-DCMAKE_REQUIRED_LINK_OPTIONS=-L{stubs}",
                    "-DLLVM_HOST_TRIPLE=x86_64-sie-ps5", "-DLLVM_DEFAULT_TARGET_TRIPLE=x86_64-sie-ps5",
                    f"-DLLVM_TABLEGEN={host_bin / 'llvm-tblgen'}", f"-DCLANG_TABLEGEN={host_bin / 'clang-tblgen'}",
                    f"-DLLVM_NATIVE_TOOL_DIR={host_bin}", "-DLLVM_USE_HOST_TOOLS=ON", *CROSS_FLAGS], check=True)
    subprocess.run(["ninja", "-C", out, f"-j{jobs}", "clang", "lld"], check=True)
    return out / "bin"


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--sdk", type=Path, default=Path("/opt/ps5-payload-sdk"))
    # 12 of 16 threads: clang's biggest files need ~1 GB each to compile, and the WSL box has 15 GB.
    parser.add_argument("--jobs", type=int, default=12)
    args = parser.parse_args()
    src = extract(fetch())
    host_bin = build_host(src, args.jobs)
    out = build_cross(src, args.sdk, host_bin, args.jobs)
    # The console's FTP servers cannot make symlinks, and clang and lld pick their mode from argv[0]: ship real,
    # stripped files under the names they are run as.
    dist = WORK / "dist"
    dist.mkdir(exist_ok=True)
    for built, name in (("clang", "clang"), ("lld", "ld.lld")):
        dest = dist / name
        subprocess.run([args.sdk / "bin/prospero-strip", "-o", dest, (out / built).resolve()], check=True)
        print(f"{dest}: {dest.stat().st_size / 2**20:.1f} MiB, sha256 {sha256(dest)}")

if __name__ == "__main__":
    main()
