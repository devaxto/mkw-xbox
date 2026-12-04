"""Adapt the hand-written C decoder to the Python translator's small field interface.

The host library is compiled once per source/compiler hash under build/, never from a specification or game input.
The compiler is SM86_CC (a JSON list, as spec.py's --cc: Windows paths have spaces), else CC, else cc. The setups set
SM86_CC to the package's zig cc and, on Windows, SM86_CRT to its prebuilt C runtime (setup/lib/crt/link.json): a
player's PC has no cc, and the 0.4.0 and 0.4.1 Windows builders stopped at the shaders step on it (issue #73).
Usage: from decoder import NativeDecoder; decoder = NativeDecoder(); decoded = decoder.decode(word).
A native translator can instead compile decode.c and call sm86_decode directly, without Python or a host compiler.
"""

import ctypes
import hashlib
import json
import os
import shlex
import subprocess
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path
from types import SimpleNamespace

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]


class _Field(ctypes.Structure):
    _fields_ = [
        ("name", ctypes.c_char * 80),
        ("value", ctypes.c_uint64 * 2),
        ("width", ctypes.c_uint8 * 2),
        ("slots", ctypes.c_uint8),
        ("symbol", ctypes.c_char * 48),
    ]


class _Insn(ctypes.Structure):
    _fields_ = [
        ("mnemonic", ctypes.c_char * 16),
        ("cls", ctypes.c_char * 128),
        ("count", ctypes.c_uint32),
        ("fields", _Field * 64),
    ]


@dataclass(slots=True)
class ItemValue:
    item: object
    slot_values: tuple
    symbols: tuple[str, ...]

    @property
    def value(self) -> int:
        return self.slot_values[0][1]


@dataclass(slots=True)
class Decoded:
    mnemonic: str | None
    cls: object
    values: tuple[ItemValue, ...]


def compiler() -> list[str]:
    """SM86_CC as a JSON list (or one command line), else CC, else cc."""
    raw = os.environ.get("SM86_CC", "").strip()
    if raw.startswith("["):
        try:
            cc = json.loads(raw)
        except json.JSONDecodeError:
            cc = None
        if isinstance(cc, list) and cc and all(isinstance(a, str) for a in cc):
            return cc
        print(f"decoder: SM86_CC {raw!r} is not a JSON list of strings; using CC or cc", file=sys.stderr)
        raw = ""
    return shlex.split(raw or os.environ.get("CC", "cc"), posix=os.name != "nt")


def crt() -> Path | None:
    """SM86_CRT: the package's Windows C runtime (link.json), linked with zig lld-link as the setup links its DLLs."""
    raw = os.environ.get("SM86_CRT")
    if not raw or os.name != "nt":
        return None
    path = Path(raw)
    if not path.is_file():
        print(f"decoder: SM86_CRT {raw} is not a file; zig cc links the decoder itself", file=sys.stderr)
        return None
    return path


def build(cc: list[str], flags: list[str], link_json: Path | None, work: Path, out: Path) -> None:
    """decode.c into the shared library out, in work (whose leftovers, objects and import libraries, go with it)."""
    if link_json is None:
        subprocess.run([*cc, *flags, str(HERE / "decode.c"), "-o", str(out)], check=True)
        return
    sys.path.insert(0, str(ROOT / "tools/prepare"))
    import fastcc  # noqa: PLC0415
    from machine import lld_link  # noqa: PLC0415

    obj = work / "decode.o"
    fastcc.compile_c(cc, link_json.resolve().parents[2], work, ["-std=c11", "-O2"], HERE / "decode.c", obj)
    # lld-link exports only what it is told; zig cc -shared on MinGW exported every symbol
    link = lld_link(cc[0], link_json, out, [str(obj)], "-EXPORT:sm86_decode", f"-IMPLIB:{work / 'decode.lib'}")
    subprocess.run(link, check=True)


def library_path() -> Path:
    """Use a source-addressed filename and atomic publication across translator workers."""
    cc = compiler()
    link_json = crt()
    flags = ["-std=c11", "-O2", "-fPIC", "-shared"]
    key = (cc, flags, str(link_json or ""), sys.platform, ctypes.sizeof(ctypes.c_void_p))
    h = hashlib.sha256(repr(key).encode())
    for name in ("decode.c", "decode.h"):
        h.update((HERE / name).read_bytes())
    if link_json:
        h.update(link_json.read_bytes())
    folder = ROOT / "build/sm86-native"
    target = folder / (h.hexdigest()[:20] + (".dll" if os.name == "nt" else ".so"))
    if target.exists():
        return target
    folder.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=folder) as work:
        tmp = Path(work) / target.name
        try:
            build(cc, flags, link_json, Path(work), tmp)
        except FileNotFoundError as e:
            raise RuntimeError(
                f"no C compiler {cc[0]!r} to build the SM86 decoder: set SM86_CC (a JSON list) or CC, "
                "or translate with SM86_DECODER=spec"
            ) from e
        try:
            os.replace(tmp, target)
        except PermissionError:
            # Windows: another worker published the same library first and has it loaded
            if not target.exists():
                raise
    return target


class NativeDecoder:
    def __init__(self) -> None:
        self.lib = ctypes.CDLL(str(library_path()))
        self.lib.sm86_decode.argtypes = [ctypes.c_uint64, ctypes.c_uint64, ctypes.POINTER(_Insn)]
        self.lib.sm86_decode.restype = ctypes.c_int
        self.out = _Insn()
        self.items: dict[str, object] = {}
        self.classes: dict[str, object] = {}
        self.slots = tuple(SimpleNamespace(width=n) for n in range(65))

    def decode(self, word: int) -> Decoded:
        if not 0 <= word < 1 << 128:
            raise ValueError("SM86 word must fit in 128 bits")
        if not self.lib.sm86_decode(word & ((1 << 64) - 1), word >> 64, ctypes.byref(self.out)):
            return Decoded(None, None, ())
        cls = self.out.cls.decode()
        if cls not in self.classes:
            self.classes[cls] = SimpleNamespace(name=cls)
        values = []
        for f in self.out.fields[: self.out.count]:
            name = f.name.decode()
            if name not in self.items:
                self.items[name] = SimpleNamespace(name=name)
            values.append(
                ItemValue(
                    self.items[name],
                    tuple((self.slots[f.width[k]], f.value[k]) for k in range(f.slots)),
                    tuple(f.symbol.decode().split("|")) if f.symbol else (),
                )
            )
        return Decoded(self.out.mnemonic.decode(), self.classes[cls], tuple(values))
