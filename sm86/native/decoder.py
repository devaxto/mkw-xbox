"""Adapt the hand-written C decoder to the Python translator's small field interface.

The host library is compiled once per source/compiler hash under build/, never from a specification or game input.
Usage: from decoder import NativeDecoder; decoder = NativeDecoder(); decoded = decoder.decode(word).
A native translator can instead compile decode.c and call sm86_decode directly, without Python or a host compiler.
"""

import ctypes
import hashlib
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


def library_path() -> Path:
    """Use a source-addressed filename and atomic publication across translator workers."""
    cc = shlex.split(os.environ.get("CC", "cc"))
    flags = ["-std=c11", "-O2", "-fPIC", "-shared"]
    h = hashlib.sha256(repr((cc, flags, sys.platform, ctypes.sizeof(ctypes.c_void_p))).encode())
    for name in ("decode.c", "decode.h"):
        h.update((HERE / name).read_bytes())
    folder = ROOT / "build/sm86-native"
    target = folder / (h.hexdigest()[:20] + (".dll" if os.name == "nt" else ".so"))
    if target.exists():
        return target
    folder.mkdir(parents=True, exist_ok=True)
    fd, tmp = tempfile.mkstemp(dir=folder, suffix=target.suffix)
    os.close(fd)
    try:
        subprocess.run([*cc, *flags, str(HERE / "decode.c"), "-o", tmp], check=True)
        os.replace(tmp, target)
    finally:
        Path(tmp).unlink(missing_ok=True)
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
