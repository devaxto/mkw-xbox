"""Extract ExeFS modules from a MKW .nup (zstd-aware) into a folder for Xbox guest mapping.

Usage:
  python tools/xbox/extract_exefs.py GAME.nup build/xbox-game/exefs
"""
from __future__ import annotations

import struct
import sys
from compression import zstd
from pathlib import Path

ZSTD_OPTIONS = {zstd.DecompressionParameter.window_log_max: 31}


def main() -> int:
    if len(sys.argv) != 3:
        print(__doc__.strip(), file=sys.stderr)
        return 2
    nup = Path(sys.argv[1])
    out = Path(sys.argv[2])
    out.mkdir(parents=True, exist_ok=True)

    with nup.open("rb") as f:
        head = f.read(12)
        if head[:4] != b"NUP\x01":
            raise SystemExit(f"{nup}: not a NUP")
        toc = struct.unpack_from("<I", head, 8)[0]
        f.seek(toc)
        th = f.read(0x30)
        if th[:4] != b"TOC\x01":
            raise SystemExit(f"{nup}: no TOC")
        nt = struct.unpack_from("<I", th, 4)[0]
        nd, nf, pool, pool_size = struct.unpack_from("<QQQQ", th, 8)
        f.seek(toc)
        t = f.read(pool + pool_size)

    dirs = 0x30 + nt * 0x40
    files = dirs + nd * 24
    children = files + nf * 80

    def name(rec: int) -> str:
        off, n = struct.unpack_from("<II", t, rec)
        return t[pool + off : pool + off + n].decode()

    titles = [struct.unpack_from("<QIIII", t, 0x30 + i * 0x40) for i in range(nt)]
    titles.sort(key=lambda x: x[4])
    tid, _, exefs_dir, _, ver = titles[-1]
    print(f"title {tid:016x} v{ver} exefs_dir={exefs_dir}")

    with nup.open("rb") as f:

        def walk(d: int, prefix: str = "") -> None:
            _, _, first, count = struct.unpack_from("<4I", t, dirs + d * 24)
            for k in range(first, first + count):
                c = struct.unpack_from("<I", t, children + k * 4)[0]
                if c < nd:
                    walk(c, prefix + name(dirs + c * 24) + "/")
                    continue
                rec = files + (c - nd) * 80
                nm = name(rec)
                size, off, stored = struct.unpack_from("<QQQ", t, rec + 8)
                codec = t[rec + 0x40]
                rel = prefix + nm
                f.seek(off)
                raw = f.read(stored)
                data = zstd.decompress(raw, options=ZSTD_OPTIONS) if codec == 1 else raw
                if len(data) != size:
                    raise SystemExit(f"{rel}: size {len(data)} != {size}")
                dest = out / rel
                dest.parent.mkdir(parents=True, exist_ok=True)
                dest.write_bytes(data)
                print(f"  {rel}: {size} bytes (codec={codec})")

        walk(exefs_dir)
    print("wrote", out)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
