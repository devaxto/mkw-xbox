"""Compare the hand-written C decoder with the local specification oracle on extracted shaders.

Checks class, mnemonic, field presence, every raw slot value/width, first symbol and all system-register aliases.
Only translator-observable fields are compared. The oracle determines the end of each program; both decoders must
agree there too. Each distinct word is decoded once per corpus. No encoding rules or C files are generated.
Usage: uv run tools/shaders/hand_decode_check.py [--shaders build/shaders-180] [--json build/run/check.json]
"""

import argparse
import ast
import csv
import json
import re
import sys
import time
from collections import Counter
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path[:0] = [str(ROOT / "sm86/decode"), str(ROOT / "sm86/native")]

import sass_decode
import sass_spec
from decoder import NativeDecoder


def read_names() -> set[str]:
    """Include strings in operand loops and dispatch tables as well as literal accessor arguments."""
    names = set()
    for path in (ROOT / "sm86/translate").rglob("*.py"):
        for node in ast.walk(ast.parse(path.read_text())):
            if isinstance(node, ast.Constant) and isinstance(node.value, str):
                names.add(node.value)
    return names


OPERAND = re.compile(r"(?:U?R[a-d]|S[a-c]1?|U?P[g-v])(?:@(?:not|negate|absolute|invert))?$")


def observed(d, names: set[str]) -> tuple:
    fields = {}
    for iv in d.values:
        name = iv.item.name
        if name in names or OPERAND.fullmatch(name) or name.startswith("ConstBankAddress"):
            symbols = tuple(iv.symbols or ())
            fields[name] = (
                tuple((v, slot.width) for slot, v in iv.slot_values),
                symbols if name == "SRa" else symbols[:1],
            )
    return d.mnemonic, d.cls.name if d.cls else None, fields


def difference(ref: tuple, got: tuple) -> dict:
    diff = {}
    for k, a, b in zip(("mnemonic", "class"), ref[:2], got[:2]):
        if a != b:
            diff[k] = (a, b)
    for k in sorted(ref[2].keys() | got[2].keys()):
        if ref[2].get(k) != got[2].get(k):
            diff[k] = (ref[2].get(k), got[2].get(k))
    return diff


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--shaders", type=Path, default=ROOT / "build/shaders")
    ap.add_argument("--spec", type=Path, default=ROOT / "build/sm86/instructions.json")
    ap.add_argument("--json", type=Path)
    ap.add_argument("--limit", type=int, help="debug only: stop after this many distinct words")
    ap.add_argument("--examples", type=int, default=20)
    args = ap.parse_args()
    native = NativeDecoder()
    spec = sass_spec.Spec(str(args.spec))
    names = read_names()
    shown = set()
    seen, stops, classes, errors, examples = set(), set(), Counter(), Counter(), []
    total = programs = differing = checked = 0
    native_seconds = spec_seconds = 0.0
    started = time.perf_counter()
    rows = list(csv.DictReader((args.shaders / "index.csv").open()))
    for row in rows:
        programs += 1
        code = (args.shaders / f"{row['sha1']}.code").read_bytes()
        for pc in range(0 if row["stage"] == "cs" else 128, len(code) - 15, 16):
            word = int.from_bytes(code[pc : pc + 16], "little")
            if word in stops:
                break
            if word in seen:
                total += 1
                continue
            t = time.perf_counter()
            ref = sass_decode.decode(spec, word)
            spec_seconds += time.perf_counter() - t
            t = time.perf_counter()
            got = native.decode(word)
            native_seconds += time.perf_counter() - t
            checked += 1
            diff = difference(observed(ref, names), observed(got, names))
            if diff:
                differing += 1
                errors.update(diff.keys())
                key = (ref.cls.name if ref.cls else None, tuple(diff))
                if key not in shown and len(examples) < args.examples:
                    shown.add(key)
                    example = {"word": f"{word:032x}", "program": row["sha1"], "pc": pc, "differences": diff}
                    examples.append(example)
                    print(json.dumps(example), flush=True)
            if ref.cls is None:
                stops.add(word)
                break
            seen.add(word)
            total += 1
            classes[ref.cls.name] += 1
            if args.limit and checked >= args.limit:
                break
        if args.limit and checked >= args.limit:
            break
    result = {
        "shaders": str(args.shaders),
        "partial": bool(args.limit),
        "programs": programs,
        "instructions": total,
        "distinct_instructions": len(seen),
        "distinct_stops": len(stops),
        "checked_words": checked,
        "classes": len(classes),
        "differing_words": differing,
        "field_differences": dict(errors),
        "examples": examples,
        "seconds": time.perf_counter() - started,
        "oracle_seconds": spec_seconds,
        "hand_with_binding_seconds": native_seconds,
        "oracle_seconds_per_million": spec_seconds * 1e6 / checked,
        "hand_with_binding_seconds_per_million": native_seconds * 1e6 / checked,
    }
    print(json.dumps({k: v for k, v in result.items() if k != "examples"}, indent=2), flush=True)
    if args.json:
        args.json.write_text(json.dumps(result, indent=2) + "\n")
    return int(bool(differing))


if __name__ == "__main__":
    raise SystemExit(main())
