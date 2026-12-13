"""Compile prepared SPIR-V shader modules to DXIL for Xbox's Shader Model 6.4.

The graphics runtime looks up programs by their 64-character key. This step
keeps that key, the register bindings and the distinction between stage and
compute fallback. Run this after tools/shaders/translate.py with SPIRV-Cross
and Microsoft DXC on PATH, or pass their paths explicitly.

  python tools/xbox/compile_shaders.py --spirv build/spirv --out build/xbox-dxil
"""

import argparse
import json
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path[:0] = [str(ROOT / "sm86/translate"), str(ROOT / "sm86/translate/frontend")]
from glsl.head import CS_BUFFERS  # noqa: E402

PROGRAM_KEY = re.compile(r"[0-9a-f]{64}")
REFLECTION_SUFFIX = ".res.json"
STAGES = {
    "vs": ("vert", "vs"),
    "ps": ("frag", "ps"),
    "gs": ("geom", "gs"),
    "tcs": ("tesc", "hs"),
    "tes": ("tese", "ds"),
    "cs": ("comp", "cs"),
}
SHADER_MODEL = "6.4"
MESH_SPACE = 2


def command(args: list[str]) -> subprocess.CompletedProcess[str]:
    return subprocess.run(args, capture_output=True, encoding="utf-8", errors="replace", check=False)


def diagnostic(result: subprocess.CompletedProcess[str]) -> str:
    return result.stderr.strip() or result.stdout.strip() or f"exit status {result.returncode}"


def dxil_container(path: Path) -> bool:
    """A valid DX container header and a bounded DXIL part distinguish it from DXBC bytecode."""
    data = path.read_bytes()
    if len(data) < 32 or data[:4] != b"DXBC":
        return False
    size, count = struct.unpack_from("<II", data, 24)
    if size != len(data) or 32 + 4 * count > size:
        return False
    for (offset,) in struct.iter_unpack("<I", data[32 : 32 + 4 * count]):
        if offset < 32 + 4 * count or offset + 8 > size:
            return False
        part, length = struct.unpack_from("<4sI", data, offset)
        if offset + 8 + length > size:
            return False
        if part == b"DXIL" and length > 0:
            return True
    return False


def compile_mesh_spirv(path: Path, work: Path, key: str, stage: str, glslc: str | None) -> Path | None:
    if not path.is_file():
        return None
    glsl = path.read_text(encoding="utf-8")
    pointer_layout = "\n".join(CS_BUFFERS)
    if pointer_layout not in glsl:
        return None
    if not glslc:
        raise ValueError("the mesh compute fallback needs glslc; provide --glslc")
    # D3D12 shaders address these buffers through descriptors. The Vulkan
    # variant passes physical GPU addresses in push constants.
    input_names = set() if stage == "task" else {"trec", "mmap"}
    descriptors = []
    for binding, name in enumerate(("trec", "mvo", "mto", "mmap")):
        access = "readonly " if name in input_names else ""
        descriptors.append(
            f"layout(std430, set = {MESH_SPACE}, binding = {binding}) "
            f"{access}buffer MeshBuffer{binding} {{ uint d[]; }} {name};"
        )
    descriptors.append(f"layout(std140, set = {MESH_SPACE}, binding = 4) uniform MeshPass {{ uint has_task; }} mp;")
    source, spirv = work / f"{key}.comp", work / f"{key}.comp.spv"
    source.write_text(glsl.replace(pointer_layout, "\n".join(descriptors), 1), encoding="utf-8")
    result = command([glslc, "--target-env=vulkan1.3", "-fshader-stage=compute", "-o", str(spirv), str(source)])
    if result.returncode:
        raise ValueError(f"glslc mesh fallback: {diagnostic(result)}")
    return spirv


def constant_bindings(reflection: dict) -> bytes:
    """Map DXIL buffer and combined texture registers to the NVN inputs."""
    pairs = []
    has_words = False
    for resource in reflection.get("cbufs", []):
        register, bank = resource["binding"], resource["slot"]
        if not (1 <= register <= 65535 and 0 <= bank < 32):
            raise ValueError(f"invalid constant bank binding {register}: c{bank}")
        if resource.get("flags", 0) & 2:
            bank |= 0x8000  # Read-only ByteAddressBuffer in the t register file.
            has_words = True
        pairs.append((register, bank))
    if len({b for _, b in pairs}) != len(pairs):
        raise ValueError("duplicate constant bank view")
    header = b"CBV2" if has_words else b"CBV1"
    for resource in reflection.get("textures", []):
        offset = (resource.get("handle", 0) & 0x3fff) * 4
        if (
            resource.get("type") == 3 and resource.get("array", 1) == 1
            and not resource.get("separate") and resource.get("cbuf_slot") in (-1, 2)
            and 0x20 <= offset < 0x120 and offset % 8 == 0
        ):
            register = resource["binding"]
            if not 1 <= register <= 65535:
                raise ValueError(f"invalid sampled texture register {register}")
            pairs.append((register, 0x4000 | ((offset - 0x20) // 8)))
            header = b"CBV3"
    if len({r for r, _ in pairs}) != len(pairs):
        raise ValueError("duplicate shader register in binding map")
    return header + b"".join(struct.pack("<HH", register, bank) for register, bank in sorted(pairs))


def compile_program(
    key: str, shaders: Path, work: Path, out: Path, cross: str, dxc: str, glslc: str | None
) -> dict[str, str | bool | int]:
    try:
        reflection = json.loads((shaders / f"{key}{REFLECTION_SUFFIX}").read_text(encoding="utf-8"))
        stage = reflection["stage"]
        mesh_spirv = None
        if stage in ("task", "mesh"):
            # SM 6.4 has no mesh or amplification shader profiles. The upstream
            # translator can produce a compute implementation for these stages.
            mesh_spirv = compile_mesh_spirv(shaders / f"{key}.cs.glsl", work, key, stage, glslc)
            source = mesh_spirv or shaders / f"{key}.cs.spv"
            target = f"{key}.cs.dxil"
            stage_flags = STAGES["cs"]
        elif isinstance(stage, str) and stage in STAGES:
            source = shaders / f"{key}.spv"
            target = f"{key}.dxil"
            stage_flags = STAGES[stage]
            verdict = shaders / f"{key}.result"
            if verdict.is_file() and (reason := verdict.read_text(encoding="utf-8").strip()) != "ok":
                raise ValueError(f"SPIR-V preparation failed: {reason}")
        else:
            raise ValueError(f"unsupported shader stage {stage!r}")
        if not source.is_file():
            raise ValueError(f"missing prepared module {source.name}")
        spirv_stage, dxil_stage = stage_flags
        profile = f"{dxil_stage}_{SHADER_MODEL.replace('.', '_')}"

        hlsl, dxil = work / f"{key}.hlsl", work / target
        cross_args = [
            cross, str(source), "--hlsl", "--shader-model", SHADER_MODEL.replace(".", ""),
            "--entry", "main", "--stage", spirv_stage, "--output", str(hlsl),
        ]
        if stage == "vs":
            # The translated GLSL uses the Vulkan vertex/instance indices.
            # Space 0 holds the translated NVN bindings; space 1 holds the base indices.
            cross_args += [
                "--hlsl-support-nonzero-basevertex-baseinstance",
                "--hlsl-basevertex-baseinstance-binding", "0", "1",
            ]
        result = command(cross_args)
        error = diagnostic(result) if result.returncode else ""
        unsupported_point_size = error.partition("\n")[0].endswith("Unsupported builtin in HLSL: 1")
        point_size_ignored = stage == "vs" and unsupported_point_size
        if point_size_ignored:
            # The writer emits PointSize even for the common triangle path.
            # D3D12 cannot consume that output; record the topology constraint.
            result = command(cross_args + ["--hlsl-enable-compat"])
        if result.returncode:
            failure = diagnostic(result)
            if stage in ("task", "mesh") and mesh_spirv is None:
                failure += f"\nKeep {key}.cs.glsl from tools/shaders/translate.py for mesh pointer lowering."
            raise ValueError(f"SPIRV-Cross: {failure}")

        result = command([dxc, "-E", "main", "-T", profile, "-Fo", str(dxil), str(hlsl)])
        if result.returncode:
            raise ValueError(f"DXC: {diagnostic(result)}")
        if not dxil_container(dxil):
            raise ValueError("DXC output does not contain a DXIL part")
        bindings = None
        if stage in ("vs", "ps"):
            bindings = f"{key}.cbv"
            binding_file = work / bindings
            binding_file.write_bytes(constant_bindings(reflection))
            binding_file.replace(out / bindings)
        dxil.replace(out / target)
        record: dict[str, str | bool | int] = {
            "key": key, "stage": stage, "profile": profile, "file": target, "point_size_ignored": point_size_ignored
        }
        if bindings:
            record["constant_bindings"] = bindings
        if mesh_spirv is not None:
            record["mesh_register_space"] = MESH_SPACE
        return record
    except (OSError, KeyError, TypeError, ValueError) as exc:
        return {"key": key, "error": str(exc)}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--spirv", type=Path, default=ROOT / "build" / "spirv")
    parser.add_argument("--out", type=Path, default=ROOT / "build" / "xbox-dxil")
    parser.add_argument("--spirv-cross", default="spirv-cross")
    parser.add_argument("--dxc", default="dxc")
    parser.add_argument("--glslc", default="glslc", help="used for prepared mesh and task compute GLSL")
    parser.add_argument("--key", action="append", help="compile this program key (repeat to select multiple)")
    parser.add_argument("--jobs", type=int, default=4)
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    cross, dxc = shutil.which(args.spirv_cross), shutil.which(args.dxc)
    glslc = shutil.which(args.glslc)
    if not cross or not dxc:
        parser.error("could not find SPIRV-Cross and DXC; provide --spirv-cross and --dxc")
    if args.key and any(not PROGRAM_KEY.fullmatch(key) for key in args.key):
        parser.error("--key must be a lowercase 64-digit hexadecimal program key")

    keys = sorted(
        set(args.key or ()) or {
            entry.name[:-len(REFLECTION_SUFFIX)] for entry in args.spirv.glob(f"*{REFLECTION_SUFFIX}")
            if PROGRAM_KEY.fullmatch(entry.name[:-len(REFLECTION_SUFFIX)])
        }
    )
    if not keys:
        parser.error(f"no prepared programs found in {args.spirv}")
    args.out.mkdir(parents=True, exist_ok=True)
    report = args.out / "dxil-report.json"
    with tempfile.TemporaryDirectory(dir=args.out, prefix=".compile-dxil-") as temp:
        work = Path(temp)
        with ThreadPoolExecutor(max_workers=args.jobs) as pool:
            results = list(pool.map(lambda key: compile_program(key, args.spirv, work, args.out, cross, dxc, glslc), keys))
        failures = sum("error" in result for result in results)
        temporary_report = work / report.name
        temporary_report.write_text(
            json.dumps({"shader_model": SHADER_MODEL, "programs": results}, indent=2) + "\n", encoding="utf-8"
        )
        temporary_report.replace(report)
    print(f"DXIL SM {SHADER_MODEL}: {len(keys) - failures}/{len(keys)} compiled. Report: {report}")
    return int(failures != 0)


if __name__ == "__main__":
    raise SystemExit(main())
