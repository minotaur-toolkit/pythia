#!/usr/bin/env python3
"""Check Pythia's instruction semantics against LLVM itself.

Pythia's semantics are written by hand from the ISA manual. This script
compares them with an implementation that shares none of that code: LLVM's
RISC-V instruction selector and LLVM's IR constant folder.

For each small IR function below:
  reference   opt folds a call with constant arguments to a constant.
  under test  llc selects RISC-V instructions for the function, and
              `pythia --eval` interprets the resulting machine IR on the same
              arguments.
The two must agree wherever the IR is defined. Argument vectors on which the
IR has undefined behaviour (division by zero, signed overflow in a division)
are skipped: opt does not fold them to a constant.

The script also reports which of Pythia's instructions were selected at least
once, since only those are actually checked.
"""

import argparse
import os
import random
import re
import subprocess
import sys
import tempfile

MASK = (1 << 64) - 1
FEATURES = "+m,+zba,+zbb,+zbs,+zicond,+zbkb,+zbc"

W = "%x = trunc i64 %a to i32\n  %y = trunc i64 %b to i32\n  "
SH = "%s = and i64 %b, 63\n  "
SHW = W + "%s = and i32 %y, 31\n  "
BIT = SH + "%m = shl i64 1, %s\n  "
WIDE = lambda xa, xb: (
    f"%x = {xa} i64 %a to i128\n  %y = {xb} i64 %b to i128\n  %p = mul i128 %x, %y\n  "
    "%h = lshr i128 %p, 64\n  %r = trunc i128 %h to i64"
)

CLWIDE = lambda sh: (
    "%x = zext i64 %a to i128\n  %y = zext i64 %b to i128\n  "
    "%p = call i128 @llvm.clmul.i128(i128 %x, i128 %y)\n  "
    f"%h = lshr i128 %p, {sh}\n  %r = trunc i128 %h to i64"
)

# name -> body of `define i64 @name(i64 %a, i64 %b)`, ending in a value %r.
CASES = {
    "add": "%r = add i64 %a, %b",
    "sub": "%r = sub i64 %a, %b",
    "and": "%r = and i64 %a, %b",
    "or": "%r = or i64 %a, %b",
    "xor": "%r = xor i64 %a, %b",
    "sll": SH + "%r = shl i64 %a, %s",
    "srl": SH + "%r = lshr i64 %a, %s",
    "sra": SH + "%r = ashr i64 %a, %s",
    "slt": "%c = icmp slt i64 %a, %b\n  %r = zext i1 %c to i64",
    "sltu": "%c = icmp ult i64 %a, %b\n  %r = zext i1 %c to i64",
    "addw": W + "%z = add i32 %x, %y\n  %r = sext i32 %z to i64",
    "subw": W + "%z = sub i32 %x, %y\n  %r = sext i32 %z to i64",
    "sllw": SHW + "%z = shl i32 %x, %s\n  %r = sext i32 %z to i64",
    "srlw": SHW + "%z = lshr i32 %x, %s\n  %r = sext i32 %z to i64",
    "sraw": SHW + "%z = ashr i32 %x, %s\n  %r = sext i32 %z to i64",
    "addi": "%r = add i64 %a, 1234",
    "addi_neg": "%r = add i64 %a, -2048",
    "andi": "%r = and i64 %a, 1234",
    "andi_neg": "%r = and i64 %a, -1234",
    "ori": "%r = or i64 %a, 1234",
    "xori": "%r = xor i64 %a, -1234",
    "slti": "%c = icmp slt i64 %a, -1234\n  %r = zext i1 %c to i64",
    "sltiu": "%c = icmp ult i64 %a, 1234\n  %r = zext i1 %c to i64",
    "sltiu_neg": "%c = icmp ult i64 %a, -1234\n  %r = zext i1 %c to i64",
    "addiw": W + "%z = add i32 %x, 1234\n  %r = sext i32 %z to i64",
    "sext_w": W + "%r = sext i32 %x to i64",
    "slli": "%r = shl i64 %a, 13",
    "srli": "%r = lshr i64 %a, 13",
    "srai": "%r = ashr i64 %a, 13",
    "slliw": W + "%z = shl i32 %x, 13\n  %r = sext i32 %z to i64",
    "srliw": W + "%z = lshr i32 %x, 13\n  %r = sext i32 %z to i64",
    "sraiw": W + "%z = ashr i32 %x, 13\n  %r = sext i32 %z to i64",
    "lui": "%r = add i64 0, 305418240",
    "lui_neg": "%r = add i64 0, -305418240",
    "lui_addi": "%r = add i64 %a, 305419896",
    "mul": "%r = mul i64 %a, %b",
    "mulh": WIDE("sext", "sext"),
    "mulhsu": WIDE("sext", "zext"),
    "mulhu": WIDE("zext", "zext"),
    "mulw": W + "%z = mul i32 %x, %y\n  %r = sext i32 %z to i64",
    "div": "%r = sdiv i64 %a, %b",
    "divu": "%r = udiv i64 %a, %b",
    "rem": "%r = srem i64 %a, %b",
    "remu": "%r = urem i64 %a, %b",
    "divw": W + "%z = sdiv i32 %x, %y\n  %r = sext i32 %z to i64",
    "divuw": W + "%z = udiv i32 %x, %y\n  %r = sext i32 %z to i64",
    "remw": W + "%z = srem i32 %x, %y\n  %r = sext i32 %z to i64",
    "remuw": W + "%z = urem i32 %x, %y\n  %r = sext i32 %z to i64",
    "sh1add": "%t = shl i64 %a, 1\n  %r = add i64 %t, %b",
    "sh2add": "%t = shl i64 %a, 2\n  %r = add i64 %t, %b",
    "sh3add": "%t = shl i64 %a, 3\n  %r = add i64 %t, %b",
    "add_uw": "%t = and i64 %a, 4294967295\n  %r = add i64 %t, %b",
    "sh1add_uw": "%t = and i64 %a, 4294967295\n  %u = shl i64 %t, 1\n  %r = add i64 %u, %b",
    "sh2add_uw": "%t = and i64 %a, 4294967295\n  %u = shl i64 %t, 2\n  %r = add i64 %u, %b",
    "sh3add_uw": "%t = and i64 %a, 4294967295\n  %u = shl i64 %t, 3\n  %r = add i64 %u, %b",
    "slli_uw": "%t = and i64 %a, 4294967295\n  %r = shl i64 %t, 13",
    "zext_w": "%r = and i64 %a, 4294967295",
    "andn": "%n = xor i64 %b, -1\n  %r = and i64 %a, %n",
    "orn": "%n = xor i64 %b, -1\n  %r = or i64 %a, %n",
    "xnor": "%n = xor i64 %a, %b\n  %r = xor i64 %n, -1",
    "max": "%r = call i64 @llvm.smax.i64(i64 %a, i64 %b)",
    "maxu": "%r = call i64 @llvm.umax.i64(i64 %a, i64 %b)",
    "min": "%r = call i64 @llvm.smin.i64(i64 %a, i64 %b)",
    "minu": "%r = call i64 @llvm.umin.i64(i64 %a, i64 %b)",
    "rol": "%r = call i64 @llvm.fshl.i64(i64 %a, i64 %a, i64 %b)",
    "ror": "%r = call i64 @llvm.fshr.i64(i64 %a, i64 %a, i64 %b)",
    "rolw": W + "%z = call i32 @llvm.fshl.i32(i32 %x, i32 %x, i32 %y)\n  %r = sext i32 %z to i64",
    "rorw": W + "%z = call i32 @llvm.fshr.i32(i32 %x, i32 %x, i32 %y)\n  %r = sext i32 %z to i64",
    "rori": "%r = call i64 @llvm.fshr.i64(i64 %a, i64 %a, i64 13)",
    "roriw": W + "%z = call i32 @llvm.fshr.i32(i32 %x, i32 %x, i32 13)\n  %r = sext i32 %z to i64",
    "clz": "%r = call i64 @llvm.ctlz.i64(i64 %a, i1 false)",
    "clzw": W + "%z = call i32 @llvm.ctlz.i32(i32 %x, i1 false)\n  %r = zext i32 %z to i64",
    "ctz": "%r = call i64 @llvm.cttz.i64(i64 %a, i1 false)",
    "ctzw": W + "%z = call i32 @llvm.cttz.i32(i32 %x, i1 false)\n  %r = zext i32 %z to i64",
    "cpop": "%r = call i64 @llvm.ctpop.i64(i64 %a)",
    "cpopw": W + "%z = call i32 @llvm.ctpop.i32(i32 %x)\n  %r = zext i32 %z to i64",
    "sext_b": "%t = trunc i64 %a to i8\n  %r = sext i8 %t to i64",
    "sext_h": "%t = trunc i64 %a to i16\n  %r = sext i16 %t to i64",
    "zext_h": "%r = and i64 %a, 65535",
    "rev8": "%r = call i64 @llvm.bswap.i64(i64 %a)",
    "bclr": BIT + "%n = xor i64 %m, -1\n  %r = and i64 %a, %n",
    "bext": SH + "%t = lshr i64 %a, %s\n  %r = and i64 %t, 1",
    "binv": BIT + "%r = xor i64 %a, %m",
    "bset": BIT + "%r = or i64 %a, %m",
    "bclri": "%r = and i64 %a, -1099511627777",
    "bexti": "%t = lshr i64 %a, 40\n  %r = and i64 %t, 1",
    "binvi": "%r = xor i64 %a, 1099511627776",
    "bseti": "%r = or i64 %a, 1099511627776",
    "pack": "%lo = and i64 %a, 4294967295\n  %hi = shl i64 %b, 32\n  %r = or i64 %hi, %lo",
    "packh": "%lo = and i64 %a, 255\n  %t = shl i64 %b, 8\n  %hi = and i64 %t, 65280\n  %r = or i64 %hi, %lo",
    "packw": W + "%lo = and i32 %x, 65535\n  %hi = shl i32 %y, 16\n  %z = or i32 %hi, %lo\n  %r = sext i32 %z to i64",
    "brev8": "%s = call i64 @llvm.bswap.i64(i64 %a)\n  %r = call i64 @llvm.bitreverse.i64(i64 %s)",
    "clmul": "%r = call i64 @llvm.clmul.i64(i64 %a, i64 %b)",
    "clmulh": CLWIDE(64),
    "clmulr": CLWIDE(63),
    "czero_eqz": "%c = icmp ne i64 %b, 0\n  %r = select i1 %c, i64 %a, i64 0",
    "czero_nez": "%c = icmp eq i64 %b, 0\n  %r = select i1 %c, i64 %a, i64 0",
}

INTRINSICS = """
declare i64 @llvm.smax.i64(i64, i64)
declare i64 @llvm.umax.i64(i64, i64)
declare i64 @llvm.smin.i64(i64, i64)
declare i64 @llvm.umin.i64(i64, i64)
declare i64 @llvm.fshl.i64(i64, i64, i64)
declare i64 @llvm.fshr.i64(i64, i64, i64)
declare i32 @llvm.fshl.i32(i32, i32, i32)
declare i32 @llvm.fshr.i32(i32, i32, i32)
declare i64 @llvm.ctlz.i64(i64, i1)
declare i32 @llvm.ctlz.i32(i32, i1)
declare i64 @llvm.cttz.i64(i64, i1)
declare i32 @llvm.cttz.i32(i32, i1)
declare i64 @llvm.ctpop.i64(i64)
declare i32 @llvm.ctpop.i32(i32)
declare i64 @llvm.bswap.i64(i64)
declare i64 @llvm.bitreverse.i64(i64)
declare i64 @llvm.clmul.i64(i64, i64)
declare i128 @llvm.clmul.i128(i128, i128)
"""


def vectors(count, seed):
    corner = [0, 1, 2, 3, 31, 32, 33, 63, 64, 65, 0xFF, 0x7FFF, 0x8000, 0xFFFF,
              0x7FFFFFFF, 0x80000000, 0xFFFFFFFF, 0x100000000,
              0xFFFFFFFF80000000, 0x7FFFFFFFFFFFFFFF, 0x8000000000000000,
              MASK, MASK - 1, 0x00FF00FF00FF00FF]
    rng = random.Random(seed)
    vecs = [(a, b) for a in corner[::3] for b in corner[::4]]
    while len(vecs) < count:
        pick = lambda: rng.choice(corner) if rng.random() < 0.3 else rng.getrandbits(64) >> rng.choice([0, 0, 0, 32, 48, 58])
        vecs.append((pick(), pick()))
    return vecs[:count]


def signed(v):
    return v - (1 << 64) if v >> 63 else v


def run(cmd, **kw):
    res = subprocess.run(cmd, capture_output=True, text=True, **kw)
    if res.returncode != 0:
        sys.exit(f"command failed: {' '.join(cmd)}\n{res.stderr}")
    return res.stdout


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--llvm-bin", required=True, help="directory with opt and llc")
    ap.add_argument("--pythia", required=True, help="the pythia executable")
    ap.add_argument("--vectors", type=int, default=96)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--ops-def", help="Ops.def, to report which instructions were covered")
    args = ap.parse_args()
    opt, llc = (os.path.join(args.llvm_bin, t) for t in ("opt", "llc"))
    vecs = vectors(args.vectors, args.seed)
    names = sorted(CASES)

    with tempfile.TemporaryDirectory() as tmp:
        funcs = "".join(
            f"define i64 @{n}(i64 %a, i64 %b) {{\n  {CASES[n]}\n  ret i64 %r\n}}\n\n"
            for n in names)

        # Reference: constant-fold a call for every (function, vector).
        callers = "".join(
            f"define i64 @t_{ci}_{vi}() {{\n  %r = call i64 @{n}(i64 {signed(a)}, i64 {signed(b)})\n  ret i64 %r\n}}\n"
            for ci, n in enumerate(names) for vi, (a, b) in enumerate(vecs))
        ref_ll = os.path.join(tmp, "ref.ll")
        with open(ref_ll, "w") as f:
            f.write('target triple = "riscv64"\n' + INTRINSICS + funcs + callers)
        folded = run([opt, "-passes=default<O2>", "-S", ref_ll])
        expect = {}
        for m in re.finditer(r"define [^@]*@t_(\d+)_(\d+)\(\)[^{]*\{\s*ret i64 (-?\d+)\s*\}", folded):
            expect[(int(m.group(1)), int(m.group(2)))] = int(m.group(3)) & MASK

        # Under test: select instructions, interpret them with Pythia.
        fn_ll = os.path.join(tmp, "fn.ll")
        with open(fn_ll, "w") as f:
            f.write(INTRINSICS + funcs)
        mir = os.path.join(tmp, "fn.mir")
        run([llc, "-mtriple=riscv64", f"-mattr={FEATURES}", "-O2",
             "-stop-after=finalize-isel", fn_ll, "-o", mir])
        vec_file = os.path.join(tmp, "vectors.txt")
        with open(vec_file, "w") as f:
            f.writelines(f"{a:#x} {b:#x}\n" for a, b in vecs)
        actual = {}
        for line in run([args.pythia, mir, "--eval", vec_file]).splitlines():
            name, _, rest = line.partition(":")
            actual[name] = rest.split()
        mir_text = open(mir).read()

    # Which opcodes did each function select?
    selected = {}
    for m in re.finditer(r"^name:\s+(\S+)\n(.*?)^\.\.\.$", mir_text, re.M | re.S):
        selected[m.group(1)] = set(re.findall(r"= (?:[a-z-]+ )*([A-Z][A-Za-z0-9_]*)", m.group(2)))

    checked = skipped = 0
    failures = []
    covered = set()
    for ci, n in enumerate(names):
        got = actual.get(n, [])
        if not got or got[0] == "unsupported":
            failures.append(f"{n}: pythia cannot interpret it: {' '.join(got)}")
            continue
        ok = True
        for vi, (a, b) in enumerate(vecs):
            want = expect.get((ci, vi))
            if want is None:
                skipped += 1
                continue
            checked += 1
            if int(got[vi], 16) != want:
                ok = False
                failures.append(f"{n}({a:#x}, {b:#x}): LLVM says {want:#x}, pythia says {got[vi]}"
                                f"  [selected: {' '.join(sorted(selected.get(n, [])))}]")
                break
        if ok:
            covered |= selected.get(n, set())

    print(f"{len(names)} functions, {checked} comparisons, {skipped} skipped (undefined in IR)")
    if args.ops_def:
        ops = re.findall(r"^PYTHIA_OP\((\w+),", open(args.ops_def).read(), re.M)
        missing = [o for o in ops if o not in covered]
        print(f"instructions checked: {len(ops) - len(missing)} of {len(ops)}")
        if missing:
            print("not selected by any function: " + " ".join(missing))
    for f in failures:
        print("MISMATCH " + f)
    print("FAIL" if failures else "PASS")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
