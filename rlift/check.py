"""Compare the native lifter (rlift, `rlift`) with the Python reference (recomp/*.py), stage by stage.

Why: the C port must write byte-identical output, so each stage is checked against the Python on a real ExeFS before
the next is built on it. Run on the PC; nothing of the game is written outside build/.

How: uv run rlift/check.py --exefs game/exefs [--guest-layout ps5-high144] [--stages nso,layout,seeds]
Builds build/rlift/rlift with the host clang first (rlift/build.py).
"""

import argparse
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "recomp"))
sys.path.insert(0, str(Path(__file__).resolve().parent))

from build import build  # noqa: E402
from gen import discover, estimate_sizes, partition  # noqa: E402
from lifter import Unsupported, hx  # noqa: E402
from layout import layout  # noqa: E402
from module import Module  # noqa: E402
from nso import Nso  # noqa: E402

STAGES = ("nso", "layout", "seeds", "discover", "lift", "plans", "jt")


def run(exe: Path, *args: str) -> str:
    return subprocess.run([str(exe), *args], capture_output=True, text=True, check=True).stdout


def first_difference(name: str, want: list[str], got: list[str]) -> bool:
    if want == got:
        print(f"  {name}: same ({len(want)} lines)")
        return True
    for i, (a, b) in enumerate(zip(want, got)):
        if a != b:
            print(f"  {name}: DIFFERS at line {i + 1}\n    python {a}\n    native {b}")
            return False
    print(f"  {name}: DIFFERS in length: python {len(want)} lines, native {len(got)}")
    return False


def check_nso(exe: Path, path: Path) -> bool:
    n = Nso(str(path))
    want = [f"build {n.build_id} size {n.size:#x} text {n.text[0]:#x}+{n.text[1]:#x} ro {n.rodata[0]:#x}+"
            f"{n.rodata[1]:#x} data {n.data[0]:#x}+{n.data[1]:#x} bss {n.bss_size:#x}",
            f"mod0 dynamic {n.dynamic:#x} bss {n.bss_start:#x}-{n.bss_end:#x} eh {n.eh_start:#x}-{n.eh_end:#x} "
            f"modobj {n.module_obj:#x}"]
    want += [f"sym {s[0]} {s[1]} {s[2]} {s[3]:#x} {s[4]:#x}" for s in n.syms]
    want += [f"rel {r[0]:#x} {r[1]} {r[2]} {r[3]}" for r in n.relocs]
    # C's %#x prints 0 as "0", Python's as "0x0"
    want = [w.replace(" 0x0 ", " 0 ").replace(" 0x0+", " 0+") for w in want]
    want = [w[:-4] + " 0" if w.endswith(" 0x0") else w for w in want]
    with tempfile.TemporaryDirectory() as tmp:
        img = Path(tmp) / "image"
        got = run(exe, "nso", str(path), str(img)).splitlines()
        ok = first_difference(f"{path.name} header/syms/relocs", want, got)
        same = img.read_bytes() == bytes(n.image)
        print(f"  {path.name} image: {'same' if same else 'DIFFERS'} ({n.size:#x} bytes)")
    return ok and same


def lift_line(mod: Module, a: int) -> str:
    """module.py Module.lift, without its cache, as one dump line."""
    try:
        ins = mod.lifter.lift(mod.word(a), a)
    except Unsupported as e:
        return f"{a:#x} trap - - rt_udf(c, {hx(a)}); /* {e} */"
    if ins.kind in ("br", "blr"):
        target = ins.target
    elif ins.kind in ("b", "bcond", "bl"):
        target = f"{ins.target:#x}"
    else:
        target = "-"
    return f"{a:#x} {ins.kind} {target} {ins.cond or '-'} {ins.code or '-'}"


def check_jt(exe: Path, args: argparse.Namespace, name: str, base: int) -> bool:
    import jumptables

    mod = Module(name, args.exefs / name, base, "c")
    starts, _ = discover(mod)
    abs_starts = (mod.lo + starts * 4).tolist()
    ends = abs_starts[1:] + [mod.hi]
    proc = subprocess.Popen([str(exe), "jt", str(args.exefs), args.guest_layout, name], stdout=subprocess.PIPE,
                            text=True, bufsize=1 << 20)
    got = iter(proc.stdout)
    same = tables = 0
    first = None
    for entry, end in zip(abs_starts, ends):
        w = mod.words[(entry - mod.lo) >> 2:(end - mod.lo) >> 2]
        for i in (w & 0xFFFFFC1F == 0xD61F0000).nonzero()[0].tolist():
            a = entry + 4 * i
            t = jumptables.resolve(mod, a, entry, end)
            want = f"{a:#x} {int(jumptables.is_computed(mod, a, entry))}" + (" -" if t is None else "".join(f" {x:#x}" for x in t))
            line = next(got, "").rstrip("\n")
            tables += t is not None
            if want == line:
                same += 1
            elif first is None:
                first = (want, line)
    rest = sum(1 for _ in got)
    proc.wait()
    if first or rest:
        print(f"  {name}: DIFFERS ({same} same)" + (f"\n    python {first[0]}\n    native {first[1]}" if first else f", {rest} extra native lines"))
        return False
    print(f"  {name}: same ({same} br, {tables} resolved tables)")
    return True


def check_lift(exe: Path, args: argparse.Namespace, name: str, base: int) -> bool:
    """Streams rlift's lines against the Python's: main alone has millions of instructions."""
    mod = Module(name, args.exefs / name, base, "c")
    proc = subprocess.Popen([str(exe), "lift", str(args.exefs), args.guest_layout, name], stdout=subprocess.PIPE,
                            text=True, bufsize=1 << 20)
    same = pending = 0
    first = None
    for i, got in enumerate(proc.stdout):
        got = got.rstrip("\n")
        a = mod.lo + 4 * i
        if got.split(" ", 2)[1] == "pending":
            pending += 1
            continue
        want = lift_line(mod, a)
        if want == got:
            same += 1
        elif first is None:
            first = (want, got)
    proc.wait()
    if first:
        print(f"  {name}: DIFFERS ({same} same, {pending} pending)\n    python {first[0]}\n    native {first[1]}")
        return False
    print(f"  {name}: same ({same} instructions, {pending} FP/SIMD pending)")
    return True


def esc(s: str) -> str:
    return s.replace("\\", "\\\\").replace("\n", "\\n").replace("\x00", "\\0")


def kname(k) -> str:
    return k or "-"


def check_plans(exe: Path, args: argparse.Namespace, mods: list, name: str, base: int) -> bool:
    """Emits every --sample-th function of name with gen.py's Emitter, recording each flags.py and regs.py call and
    result, then has rlift replay the record. The function's own C is not compared here (the emitter is not ported)."""
    import flags
    import gen
    import patches
    import regs
    import versions

    table_path = args.patches or versions.detect(args.exefs).patches
    table = patches.load(table_path, layout(args.exefs, args.guest_layout))   # every module, not only --modules
    mod = Module(name, args.exefs / name, base, "c")
    starts, _ = discover(mod)
    abs_starts = (mod.lo + starts * 4).tolist()
    emitter = gen.Emitter(mod, set(abs_starts), table.for_module(name, base), spins=table.spins_for(name, base),
                          spanned=table.spans_for(name, base))
    out = open(ROOT / f"build/rlift/plans-{name}.txt", "w")
    seen = set()
    orig_effect, orig_fplan, orig_rplan = flags.effect, flags.plan, regs.plan

    def effect(code):
        r = orig_effect(code)
        if code not in seen:
            seen.add(code)
            out.write(f"X {esc(code)}\n= {int(r[0])} {kname(r[1])}\n")
        return r

    def graph(succ):
        return "".join("s" + "".join(f" {t}" for t in ss) + "\n" for ss in succ)

    def fplan(effects, succ, calls, exits):
        p = orig_fplan(effects, succ, calls, exits)
        n = len(effects)
        out.write(f"P {n}\n" + "".join(f"e {int(r)} {kname(k)}\n" for r, k in effects) + graph(succ))
        out.write("c" + "".join(f" {i}" for i in sorted(calls)) + "\n" + "x" + "".join(f" {i}" for i in sorted(exits)) + "\n")
        out.write(f"= {int(p.entry)} {int(p.entry_read)} {p.after_call} {int(p.used)}\n")
        out.write("r" + "".join(f" {kname(k)}" for k in p.reader) + "\n")
        out.write("k" + "".join(f" {int(k)}" for k in p.pack) + "\n")
        out.write("q" + "".join(f" {kname(k)}" for k in p.exit) + "\n")
        rewrite, publish, decl = p.rewrite, p.publish, p.decl

        def w(i, code):
            try:
                r = rewrite(i, code)
            except flags.FlagError:
                out.write(f"W {i} {esc(code)}\n> !ERR\n")
                raise
            out.write(f"W {i} {esc(code)}\n> {esc(r)}\n")
            return r

        def u(i):
            r = publish(i)
            out.write(f"U {i}\n> {esc(r)}\n")
            return r

        def d():
            r = decl()
            out.write(f"D\n> {esc(r)}\n")
            return r

        p.rewrite, p.publish, p.decl = w, u, d
        return p

    def mask(rs):
        return sum(1 << r for r in rs)

    def rplan(texts, succ, clean, n_locals=regs.LOCALS, kept=regs.CALLEE_SAVED, weight=None):
        p = orig_rplan(texts, succ, clean, n_locals, kept, weight)
        n = len(texts)
        out.write(f"G {n} {n_locals} {mask(kept)} {int(weight is not None)}\n")
        out.write("".join(f"t {esc(t)}\n" for t in texts) + graph(succ[:n]))
        out.write("l" + "".join(f" {i}" for i in sorted(clean)) + "\n")
        if weight is not None:
            out.write("w" + "".join(f" {x}" for x in weight) + "\n")
        out.write(f"= {mask(p.regs)}\n" + "p" + "".join(f" {mask(s)}" for s in p.spill) + "\n")
        resolve, decl = p.resolve, p.decl

        def v(i, text):
            r = resolve(i, text)
            out.write(f"v {i} {esc(text)}\n> {esc(r)}\n")
            return r

        def d():
            r = decl()
            out.write(f"d\n> {esc(r)}\n")
            return r

        p.resolve, p.decl = v, d
        return p

    flags.effect, flags.plan, regs.plan = effect, fplan, rplan
    try:
        ends = abs_starts[1:] + [mod.hi]
        for i in range(0, len(abs_starts), args.sample):
            emitter.function(abs_starts[i], ends[i])
    finally:
        flags.effect, flags.plan, regs.plan = orig_effect, orig_fplan, orig_rplan
        out.close()
    got = subprocess.run([str(exe), "replay", out.name], capture_output=True, text=True)
    text = (got.stdout + got.stderr).strip()
    print(f"  {name}: {text}")
    return got.returncode == 0 and text.startswith("same")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--exefs", type=Path, required=True)
    ap.add_argument("--guest-layout", default="ps5-high144")
    ap.add_argument("--stages", default=",".join(STAGES))
    ap.add_argument("--modules", help="comma-separated; default: every module")
    ap.add_argument("--sample", type=int, default=7, help="plans: every Nth function (1: all)")
    ap.add_argument("--patches", type=Path, help="plans: patch table (default: the version's, recomp/versions.py)")
    args = ap.parse_args()
    stages = args.stages.split(",")
    exe = build()
    mods = layout(args.exefs, args.guest_layout)
    if args.modules:
        mods = [m for m in mods if m[0] in args.modules.split(",")]
    ok = True
    if "nso" in stages:
        print("nso:")
        for name, _, _ in mods:
            ok &= check_nso(exe, args.exefs / name)
    if "layout" in stages:
        print("layout:")
        want = [f"{n} {b:#x} {s:#x}" for n, b, s in mods]
        ok &= first_difference("modules", want, run(exe, "layout", str(args.exefs), args.guest_layout).splitlines())
    if "seeds" in stages:
        print("seeds:")
        for name, base, _ in mods:
            want = [f"{a:#x}" for a in Module(name, args.exefs / name, base).seeds()]
            got = run(exe, "seeds", str(args.exefs), args.guest_layout, name).splitlines()
            ok &= first_difference(name, want, got)
    if "discover" in stages:
        print("discover (function starts, size estimates, chunks):")
        for name, base, _ in mods:
            mod = Module(name, args.exefs / name, base)
            starts, st = discover(mod)
            est = estimate_sizes(mod, starts)
            want = [f"stats seeds {st['seeds']} bl_targets {st['bl_targets']} materialised_targets "
                    f"{st['materialised_targets']} initial_starts {st['initial_starts']} rounds {st['rounds']} "
                    f"functions {st['functions']}"]
            want += [f"fn {mod.lo + int(a) * 4:#x} {int(e)}" for a, e in zip(starts, est)]
            want += [f"chunk {a} {b}" for a, b in partition(est, 3000, 3000000, 300000)]
            got = run(exe, "discover", str(args.exefs), args.guest_layout, name).splitlines()
            ok &= first_difference(name, want, got)
    if "plans" in stages:
        print(f"plans (flags.py and regs.py on every {args.sample}th function, replayed by rlift):")
        for name, base, _ in mods:
            ok &= check_plans(exe, args, mods, name, base)
    if "jt" in stages:
        print("jt (jump tables: every br of every function, is_computed and resolve):")
        for name, base, _ in mods:
            ok &= check_jt(exe, args, name, base)
    if "lift" in stages:
        print("lift (every .text word; FP/SIMD skipped while rlift reports it pending):")
        for name, base, _ in mods:
            ok &= check_lift(exe, args, name, base)
    print("ALL SAME" if ok else "DIFFERENCES FOUND")
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
