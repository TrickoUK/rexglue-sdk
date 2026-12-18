#!/usr/bin/env python3
"""Generates the randomised PPC instruction tests tests/ppc/asm/rand_*.s (stage 4 of VALIDATION-TOOLING-PLAN.md).

Each case is an ordinary instr_*-style test (REGISTER_IN / REGISTER_OUT directives, see
docs/site/pages/contributing.md): inputs picked from a pool of edge values (zero, denormal, infinity, NaN,
carry and overflow boundaries) and from a seeded random generator, the expected results computed by the
reference model in ppc_model.py. The output is deterministic (fixed seeds) and committed; the ctest
`ppc.random_tests_current` regenerates it into a temporary folder and compares.

  python3 gen_random_instr.py [--out DIR]          write the files (default tests/ppc/asm)
  python3 gen_random_instr.py --check              compare against the committed files, exit 1 on a difference
  python3 gen_random_instr.py --list-skipped       print the cases left out because the recompiler differs
                                                   from the model (KNOWN_GAPS), with their inputs

The model is the PowerPC architecture, not the recompiler: where the two differ the case is a recompiler
finding. A finding is listed in KNOWN_GAPS (instruction group, why) so the suite stays green; the case is not
emitted until the recompiler is fixed and the entry removed. Nothing here is copied from a game.
"""
import argparse
import hashlib
import os
import random
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import ppc_model as m  # noqa: E402

D, S = m.DOUBLE, m.SINGLE
CASES_PER_OP = 14

GAPS_FILE = os.path.join(HERE, "known_gaps.txt")


def load_gaps():
    """known_gaps.txt, written from runs against the recompiler (see the header):
      mnemonic <mn>  # reason      every case using that mnemonic is left out
      case <file> <key>  # reason  one case, keyed by a hash of its content (not its position, so a change of
                                   the generator that leaves the case alone leaves the entry valid)
      expect <n>                   the number of cases the entries leave out: --check fails on another number
      requires <option> case <file> <key>  # reason
                                   a gap of the codegen without the option only: the case stays in the file with a
                                   `#_ REQUIRES <option>` line, so the sets recompiled with the option run it (ppc.*,
                                   the default, for vmx_round_nearest) and the others leave it out (ppc_off.*)
      expect-requires <n>          the number of cases the requires entries mark
    """
    mnemonics, cases, expect = {}, {}, None
    global GAP_REQUIRES, GAP_REQUIRES_EXPECT
    if os.path.exists(GAPS_FILE):
        for line in open(GAPS_FILE):
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            body, _, why = line.partition("#")
            f = body.split()
            if f[0] == "mnemonic":
                mnemonics[f[1]] = why.strip()
            elif f[0] == "case":
                cases[(f[1], f[2])] = why.strip()
            elif f[0] == "expect":
                expect = int(f[1])
            elif f[0] == "requires" and f[2] == "case":
                GAP_REQUIRES[(f[3], f[4])] = (f[1], why.strip())
            elif f[0] == "expect-requires":
                GAP_REQUIRES_EXPECT = int(f[1])
            else:
                raise SystemExit("known_gaps.txt: cannot read the line: " + line)
    return mnemonics, cases, expect


GAP_REQUIRES, GAP_REQUIRES_EXPECT = {}, None
GAP_MNEMONICS, GAP_CASES, GAP_EXPECT = load_gaps()


def hx64(x):
    return "0x%016X" % (x & m.M64)


def hx32(x):
    return "%08X" % (x & m.M32)


class Case:
    def __init__(self, name):
        self.name = name
        self.ins = []
        self.body = []
        self.outs = []
        self.group = ""
        self.requires = []

    def inp(self, reg, val):
        self.ins.append((reg, val))

    def out(self, reg, val):
        self.outs.append((reg, val))

    def key(self):
        """Content hash (inputs, code, expected results; not the name, not the REQUIRES lines)."""
        text = self.render(with_requires=False).split("\n", 1)[1]
        return hashlib.sha1(text.encode()).hexdigest()[:12]

    def mnemonic(self):
        for b in self.body:
            tok = b.split()[0]
            if tok not in ("li", "addic", "mfxer", "mtfsf", "clrldi", "mtvscr"):
                return tok
        return ""

    def render(self, with_requires=True):
        lines = ["test_%s:" % self.name]
        if with_requires:
            lines += ["  #_ REQUIRES %s" % opt for opt in self.requires]
        for reg, val in self.ins:
            lines.append(self._dir("IN", reg, val))
        lines += ["  " + b for b in self.body]
        lines.append("  blr")
        for reg, val in self.outs:
            lines.append(self._dir("OUT", reg, val))
        return "\n".join(lines) + "\n"

    @staticmethod
    def _dir(kind, reg, val):
        if isinstance(val, (list, tuple)):
            return "  #_ REGISTER_%s %s [%s]" % (kind, reg, ", ".join(hx32(w) for w in val))
        return "  #_ REGISTER_%s %s %s" % (kind, reg, hx64(val))


def pick(rng, pool, rand_fn):
    return rng.choice(pool) if rng.random() < 0.6 else rand_fn(rng)


# ---- value pools -------------------------------------------------------------------------------------
DBL_POOL = [0x0000000000000000, 0x8000000000000000, 0x3FF0000000000000, 0xBFF0000000000000, 0x4000000000000000,
            0x3FE0000000000000, 0x4008000000000000, 0x0000000000000001, 0x8000000000000001, 0x000FFFFFFFFFFFFF,
            0x800FFFFFFFFFFFFF, 0x0010000000000000, 0x8010000000000000, 0x7FEFFFFFFFFFFFFF, 0xFFEFFFFFFFFFFFFF,
            0x7FF0000000000000, 0xFFF0000000000000, 0x7FF8000000000000, 0xFFF8000000000000, 0x7FF0000000000001,
            0x7FF8000000000123, 0x3FB999999999999A, 0x7E37E43C8800759C, 0x01A56E1FC2F8F359, 0x433FFFFFFFFFFFFF,
            0x4340000000000000, 0x41DFFFFFFFC00000, 0xC1E0000000000000, 0x43E0000000000000, 0xC3E0000000000000,
            0x3FF0000000000001, 0x3FEFFFFFFFFFFFFF]


def rand_double(rng):
    kind = rng.random()
    sign = rng.getrandbits(1) << 63
    if kind < 0.7:
        exp = rng.randint(0x3C0, 0x440)  # around 1.0, many bits of cancellation
    elif kind < 0.85:
        exp = rng.randint(1, 0x7FE)
    elif kind < 0.95:
        exp = 0  # denormal
    else:
        exp = 0x7FE - rng.randint(0, 3)
    return sign | (exp << 52) | rng.getrandbits(52)


def single_pool():
    return [m.M32 & x for x in (0x00000000, 0x80000000, 0x3F800000, 0xBF800000, 0x40000000, 0x3F000000, 0x00000001,
                                0x80000001, 0x007FFFFF, 0x807FFFFF, 0x00800000, 0x80800000, 0x7F7FFFFF, 0xFF7FFFFF,
                                0x7F800000, 0xFF800000, 0x7FC00000, 0xFFC00000, 0x7F800001, 0x7FC00123, 0x3F8CCCCD,
                                0x3FF33333, 0x4B000000, 0x4B7FFFFF, 0xCF000000, 0x4F000000, 0x3F800001, 0x3F7FFFFF,
                                0x40490FDB, 0x00400000, 0x7F000000, 0x00FFFFFF)]


SINGLE_POOL = single_pool()


def rand_single(rng):
    kind = rng.random()
    sign = rng.getrandbits(1) << 31
    if kind < 0.7:
        exp = rng.randint(0x6F, 0x8F)
    elif kind < 0.85:
        exp = rng.randint(1, 0xFE)
    elif kind < 0.95:
        exp = 0
    else:
        exp = 0xFE - rng.randint(0, 2)
    return sign | (exp << 23) | rng.getrandbits(23)


def dbl(rng):
    return pick(rng, DBL_POOL, rand_double)


def sgl_as_double(rng):
    """A double that is exactly a single (single-precision instructions take such operands)."""
    s = pick(rng, SINGLE_POOL, rand_single)
    return m.widen(s)


def sgl(rng):
    return pick(rng, SINGLE_POOL, rand_single)


# ---- FPU --------------------------------------------------------------------------------------------
def _one_nan(vals, isnan, fresh):
    """At most one NaN operand per case: with two or more the result depends on the NaN priority, which no
    source we hold settles (ppc_model.py header), so such cases are not generated."""
    seen = False
    for i, v in enumerate(vals):
        if isnan(v):
            if seen:
                while isnan(v):
                    v = fresh()
                vals[i] = v
            seen = True
    return vals


def dbls(rng, n):
    return _one_nan([dbl(rng) for _ in range(n)], lambda x: m.is_nan(x, D), lambda: dbl(rng))


def sgls_d(rng, n):
    return _one_nan([sgl_as_double(rng) for _ in range(n)], lambda x: m.is_nan(x, D), lambda: sgl_as_double(rng))


def gen_fpu(rng, out, mode=0):
    pre = ["mtfsf 255, f9"] if mode else []
    tag = "" if mode == 0 else "_rn%d" % mode

    def cases(op, n, build):
        for i in range(n):
            c = Case("%s%s_rand_%d" % (op, tag, i))
            c.group = "%s%s" % (op, tag)
            c.body = list(pre)
            if mode:
                c.inp("f9", mode)  # FPSCR image: RN in the low two bits
            build(c)
            if mode:
                c.body.append("mtfsf 255, f8")  # f8 is 0: back to round to nearest (the host mode would leak into later tests)
            out.append(c)

    def bin3(op, fn, single=False):
        def build(c):
            a, b = sgls_d(rng, 2) if single else dbls(rng, 2)
            c.inp("f1", a)
            c.inp("f2", b)
            c.body.append("%s f3, f1, f2" % op)
            c.out("f3", fn(a, b))
        cases(op, CASES_PER_OP, build)

    to = lambda x: x if mode == 0 else x  # noqa: E731
    bin3("fadd", lambda a, b: m.fp_add(a, b, D, mode))
    bin3("fsub", lambda a, b: m.fp_add(a, b, D, mode, sub=True))
    bin3("fdiv", lambda a, b: m.fp_div(a, b, D, mode))

    def fmul_build(c):
        a, b = dbls(rng, 2)
        c.inp("f1", a)
        c.inp("f2", b)
        c.body.append("fmul f3, f1, f2")
        c.out("f3", m.fp_mul(a, b, D, mode))
    cases("fmul", CASES_PER_OP, fmul_build)

    def fused(op, negate, sub):
        def build(c):
            a, b, cc = dbls(rng, 3)
            c.inp("f1", a)
            c.inp("f2", b)
            c.inp("f3", cc)
            c.body.append("%s f4, f1, f3, f2" % op)  # frD = frA * frC +/- frB
            c.out("f4", m.fp_fma(a, b, cc, D, mode, negate=negate, sub=sub, nan_order=[a, b, cc]))
        cases(op, CASES_PER_OP, build)
    fused("fmadd", False, False)
    fused("fmsub", False, True)
    fused("fnmadd", True, False)
    fused("fnmsub", True, True)

    if mode == 0:
        def single_op(op, fn):
            def build(c):
                a, b = sgls_d(rng, 2)
                c.inp("f1", a)
                c.inp("f2", b)
                c.body.append("%s f3, f1, f2" % op)
                c.out("f3", fn(a, b))
            cases(op, CASES_PER_OP, build)

        def swiden(fn):
            def go(a, b):
                sa, sb = to_single(a), to_single(b)
                return m.widen(fn(sa, sb))
            return go

        def to_single(d):
            # exact: the operand is a widened single; NaNs keep their top payload bits
            if m.is_nan(d, D):
                return (m.sign_of(d, D) << 31) | (0xFF << 23) | ((d >> 29) & ((1 << 23) - 1))
            if m.is_inf(d, D):
                return m.inf_bits(m.sign_of(d, D), S)
            return m.from_fraction(m.to_fraction(d, D), S, 0, m.sign_of(d, D)) if not m.is_zero(d, D) else m.zero_bits(m.sign_of(d, D), S)
        single_op("fadds", swiden(lambda a, b: m.fp_add(a, b, S)))
        single_op("fsubs", swiden(lambda a, b: m.fp_add(a, b, S, sub=True)))
        single_op("fmuls", swiden(lambda a, b: m.fp_mul(a, b, S)))
        single_op("fdivs", swiden(lambda a, b: m.fp_div(a, b, S)))

        def fmadds_build(c):
            a, b, cc = sgls_d(rng, 3)
            c.inp("f1", a)
            c.inp("f2", b)
            c.inp("f3", cc)
            c.body.append("fmadds f4, f1, f3, f2")
            c.out("f4", m.widen(m.fp_fma(to_single(a), to_single(b), to_single(cc), S, 0, nan_order=[to_single(a), to_single(b), to_single(cc)])))
        cases("fmadds", CASES_PER_OP, fmadds_build)

    def frsp_build(c):
        a = dbl(rng)
        c.inp("f1", a)
        c.body.append("frsp f3, f1")
        c.out("f3", m.frsp(a, mode))
    cases("frsp", CASES_PER_OP, frsp_build)

    if mode == 0:
        def fsel_build(c):
            a, b, cc = dbls(rng, 3)
            c.inp("f1", a)
            c.inp("f2", b)
            c.inp("f3", cc)
            c.body.append("fsel f4, f1, f3, f2")  # frD = frA >= 0 ? frC : frB
            ge0 = (not m.is_nan(a, D)) and (m.is_zero(a, D) or m.sign_of(a, D) == 0)
            c.out("f4", cc if ge0 else b)
        cases("fsel", CASES_PER_OP, fsel_build)

        def conv(op, fn):
            def build(c):
                a = dbl(rng)
                c.inp("f1", a)
                c.body.append("%s f3, f1" % op)
                c.out("f3", fn(a))
            cases(op, CASES_PER_OP, build)
        conv("fctiwz", m.fctiwz)
        conv("fctidz", m.fctidz)

    else:
        def ctiw(op, wide):
            def build(c):
                a = dbl(rng)
                c.inp("f1", a)
                c.body.append("%s f3, f1" % op)
                c.out("f3", fcti(a, mode, wide))
            cases(op, CASES_PER_OP, build)
        ctiw("fctiw", False)
        ctiw("fctid", True)


def fcti(a, mode, wide):
    """fctiw / fctid with RN `mode`: round to an integer then saturate (NaN: the minimum)."""
    from fractions import Fraction
    lo, hi = (-(1 << 63), (1 << 63) - 1) if wide else (-(1 << 31), (1 << 31) - 1)
    if m.is_nan(a, D):
        return (lo & m.M64)
    if m.is_inf(a, D):
        return (hi if m.sign_of(a, D) == 0 else lo) & m.M64
    v = m.to_fraction(a, D)
    fl = v.numerator // v.denominator
    frac = v - fl
    if mode == 0:
        r = fl + (1 if frac > Fraction(1, 2) or (frac == Fraction(1, 2) and fl & 1) else 0)
    elif mode == 1:
        r = int(v)
    elif mode == 2:
        r = fl + (1 if frac else 0)
    else:
        r = fl
    return max(lo, min(hi, r)) & m.M64


# ---- VMX floats -------------------------------------------------------------------------------------
def gen_vmx(rng, out):
    def vec(): return [sgl(rng) for _ in range(4)]

    def vecs(n):
        """n vectors with at most one NaN operand per lane (the NaN-priority rules are not settled: see ppc_model.py)."""
        vs = [vec() for _ in range(n)]
        for lane in range(4):
            seen = False
            for v in vs:
                if m.is_nan(v[lane], S):
                    if seen:
                        while m.is_nan(v[lane], S):
                            v[lane] = sgl(rng)
                    seen = True
        return vs

    def nj_pre(nj):
        return ["mtvscr v8"], [("v8", [0, 0, 0, 0x00010000 if nj else 0])]

    def emit(op, nj, build, n=CASES_PER_OP // 2, tag=None):
        for i in range(n):
            c = Case("%s_%s_rand_%d" % (op, "nj" if nj else "ieee", i))
            c.group = "%s_%s" % (op, "nj" if nj else "ieee")
            body, ins = nj_pre(nj)
            c.ins += ins
            c.body += body
            build(c, nj)
            out.append(c)

    def lanes(fn, nj, *vs):
        return [fn(*[v[i] for v in vs], nj) for i in range(4)]

    for op, fn in (("vaddfp", lambda a, b, nj: m.v_add(a, b, nj)), ("vsubfp", lambda a, b, nj: m.v_add(a, b, nj, True)),
                   ("vmaxfp", lambda a, b, nj: m.v_minmax(a, b, nj, True)), ("vminfp", lambda a, b, nj: m.v_minmax(a, b, nj, False)),
                   ("vaddfp128", lambda a, b, nj: m.v_add(a, b, nj)), ("vsubfp128", lambda a, b, nj: m.v_add(a, b, nj, True)),
                   ("vmulfp128", lambda a, b, nj: m.v_mul(a, b, nj)), ("vmaxfp128", lambda a, b, nj: m.v_minmax(a, b, nj, True)),
                   ("vminfp128", lambda a, b, nj: m.v_minmax(a, b, nj, False))):
        def build(c, nj, op=op, fn=fn):
            a, b = vecs(2)
            c.inp("v4", a)
            c.inp("v5", b)
            d = "v0" if op.endswith("128") else "v3"
            c.body.append("%s %s, v4, v5" % (op, d))
            c.out(d, lanes(fn, nj, a, b))
        emit(op, False, build)
        emit(op, True, build)

    for op, nm in (("vmaddfp", False), ("vnmsubfp", True)):
        def build(c, nj, op=op, nm=nm):
            a, cc, b = vecs(3)
            c.inp("v4", a)
            c.inp("v5", cc)
            c.inp("v6", b)
            c.body.append("%s v3, v4, v5, v6" % op)  # vD = vA * vC +/- vB
            c.out("v3", [m.v_madd(a[i], cc[i], b[i], nj, nm) for i in range(4)])
        emit(op, False, build)
        emit(op, True, build)

    for kind in ("eq", "gt", "ge"):
        def build(c, nj, kind=kind):
            a, b = vecs(2)
            c.inp("v4", a)
            c.inp("v5", b)
            c.body.append("vcmp%sfp v3, v4, v5" % kind)
            c.out("v3", [m.v_cmp(a[i], b[i], nj, kind) for i in range(4)])
        emit("vcmp%sfp" % kind, False, build)
        emit("vcmp%sfp" % kind, True, build)

    for mode_name, op in (("n", "vrfin"), ("z", "vrfiz"), ("m", "vrfim"), ("p", "vrfip")):
        def build(c, nj, op=op, mode_name=mode_name):
            a = vec()
            c.inp("v4", a)
            c.body.append("%s v3, v4" % op)
            c.out("v3", [m.v_rfi(a[i], nj, mode_name) for i in range(4)])
        emit(op, False, build)
        emit(op, True, build)

    for op, signed in (("vctsxs", True), ("vctuxs", False)):
        def build(c, nj, op=op, signed=signed):
            a = vec()
            imm = rng.choice([0, 1, 4, 8, 16, 31])
            c.inp("v4", a)
            c.body.append("%s v3, v4, %d" % (op, imm))
            c.out("v3", [m.v_cts(a[i], imm, signed, nj) for i in range(4)])
        emit(op, False, build)
        emit(op, True, build)

    for op, signed in (("vcfsx", True), ("vcfux", False)):
        def build(c, nj, op=op, signed=signed):
            a = [rng.choice([0, 1, m.M32, 0x80000000, 0x7FFFFFFF, rng.getrandbits(32), rng.getrandbits(32), rng.getrandbits(16)]) for _ in range(4)]
            imm = rng.choice([0, 1, 4, 8, 16, 31])
            c.inp("v4", a)
            c.body.append("%s v3, v4, %d" % (op, imm))
            c.out("v3", [m.v_cf(a[i], imm, signed, nj) for i in range(4)])
        emit(op, False, build)
        emit(op, True, build)


def gen_vmx_under_rn(rng, out):
    """VMX arithmetic rounds to nearest, whatever the scalar FPSCR RN field says: documented for AltiVec (AltiVec PEM),
    Xenia does the same; unverified on Xenon VMX128 (needs a console run of rand_vmx_under_rn.s)."""
    for mode in (1, 2, 3):
        for op in ("vaddfp", "vmaddfp", "vcfsx"):
            for i in range(CASES_PER_OP // 2):
                c = Case("%s_rn%d_rand_%d" % (op, mode, i))
                c.group = op
                c.inp("f9", mode)
                c.inp("v8", [0, 0, 0, 0])
                c.body += ["mtvscr v8", "mtfsf 255, f9"]
                vec = lambda: [rng.choice([rand_single(rng), rand_single(rng), 0x3F800001]) for _ in range(4)]
                vecs = lambda n: [vec() for _ in range(n)]  # no NaN here: rand_single never makes one
                if op == "vaddfp":
                    a, b = vecs(2)
                    c.inp("v4", a); c.inp("v5", b)
                    c.body.append("vaddfp v3, v4, v5")
                    c.out("v3", [m.v_add(a[k], b[k], False) for k in range(4)])
                elif op == "vmaddfp":
                    a, b, d = vecs(3)
                    c.inp("v4", a); c.inp("v5", b); c.inp("v6", d)
                    c.body.append("vmaddfp v3, v4, v5, v6")
                    c.out("v3", [m.v_madd(a[k], b[k], d[k], False) for k in range(4)])
                else:
                    a = [rng.getrandbits(31) for _ in range(4)]
                    c.inp("v4", a)
                    c.body.append("vcfsx v3, v4, 4")
                    c.out("v3", [m.v_cf(a[k], 4, True, False) for k in range(4)])
                c.body.append("mtfsf 255, f8")
                out.append(c)


# ---- integer carry and overflow ----------------------------------------------------------------------
INT_POOL = [0, 1, m.M64, 1 << 63, (1 << 63) - 1, 1 << 31, m.M32, 0x80000000, 0x7FFFFFFF, 0xFFFFFFFF80000000,
            0x00000000FFFFFFFE, 2, 3, 0x8000000000000001, 0x7FFFFFFFFFFFFFFE]


def rint(rng):
    return pick(rng, INT_POOL, lambda r: r.getrandbits(r.choice([8, 16, 32, 64])))


def cr0_of(r, so):
    return m.cr0_32(r, so)


def gen_int_arith(rng, out):
    # (op, x, y, carry in) as the sum x + y + c
    forms = {
        "add": lambda a, b: (a, b, None), "addc": lambda a, b: (a, b, 0), "adde": lambda a, b: (a, b, "ca"),
        "addze": lambda a, b: (a, 0, "ca"), "addme": lambda a, b: (a, m.M64, "ca"),
        "subf": lambda a, b: (~a & m.M64, b, 1), "subfc": lambda a, b: (~a & m.M64, b, 1),
        "subfe": lambda a, b: (~a & m.M64, b, "ca"), "subfze": lambda a, b: (~a & m.M64, 0, "ca"),
        "subfme": lambda a, b: (~a & m.M64, m.M64, "ca"), "neg": lambda a, b: (~a & m.M64, 0, 1)}
    sets_ca = {"addc", "adde", "addze", "addme", "subfc", "subfe", "subfze", "subfme"}
    one_src = {"addze", "addme", "subfze", "subfme", "neg"}
    for op, form in forms.items():
        for i in range(CASES_PER_OP):
            variant = rng.choice(["", "o", ".", "o."]) if i >= 8 else ["", "o", ".", "o."][i % 4]
            mn = op + variant
            a, b = rint(rng), rint(rng)
            cin = rng.getrandbits(1)
            x, y, c = form(a, b)
            c_in = cin if c == "ca" else (c or 0)
            r = (x + y + c_in) & m.M64
            # 32-bit mode (ppc_model.py header): CA and OV from the low words
            ca_out = m.add_carry32(x, y, c_in)
            ov = m.add_ov32(x, y, c_in)
            case = Case("%s_rand_%d" % (op, i))
            case.group = op
            case.inp("r4", a)
            if op not in one_src:
                case.inp("r5", b)
            if c == "ca":
                case.body.append("li r9, %d" % (-1 if cin else 0))
                case.body.append("addic r9, r9, %d" % (1 if cin else 0))
            regs = "r3, r4" if op in one_src else "r3, r4, r5"
            case.body.append("%s %s" % (mn, regs))
            case.body.append("mfxer r7")
            ca = ca_out if op in sets_ca else 0
            if c == "ca" and op not in sets_ca:
                ca = 0
            has_o = "o" in variant
            xer = (ca << 29) | ((ov << 30 | ov << 31) if has_o else 0)
            case.out("r3", r)
            case.out("r7", xer)
            if "." in variant:
                case.out("cr", cr0_of(r, ov if has_o else 0))
            out.append(case)


def gen_int_muldiv(rng, out):
    def mk(name, a, b, op, rd, ov=None, low32=False, rec=False, so=0):
        c = Case(name)
        c.group = op.rstrip("o.")
        c.inp("r4", a)
        c.inp("r5", b)
        c.body.append("%s r3, r4, r5" % op)
        if low32:
            c.body.append("clrldi r3, r3, 32")
        if ov is not None:
            c.body.append("mfxer r7")
        if rd is not None:  # None: the result is undefined (divide overflow), only XER is checked
            c.out("r3", rd & (m.M32 if low32 else m.M64))
        if ov is not None:
            c.out("r7", (ov << 30) | (ov << 31))
        if rec:
            c.out("cr", cr0_of(rd, ov or 0))
        out.append(c)

    for i in range(CASES_PER_OP):
        a, b = rint(rng), rint(rng)
        sa, sb = m.s32(a), m.s32(b)
        # mullw: the low 32 bits of the product are compared; mullwo: overflow when it does not fit 32 bits
        prod = sa * sb
        v = ["", "o"][i % 2]
        mk("mullw_rand_%d" % i, a, b, "mullw" + v, prod, ov=(0 if -(1 << 31) <= prod < (1 << 31) else 1) if v else None, low32=True)
        mk("mulhw_rand_%d" % i, a, b, "mulhw", (prod >> 32) & m.M32, low32=True)
        mk("mulhwu_rand_%d" % i, a, b, "mulhwu", ((a & m.M32) * (b & m.M32) >> 32) & m.M32, low32=True)
        p64 = m.s64(a) * m.s64(b)
        mk("mulld_rand_%d" % i, a, b, "mulld" + v, p64, ov=(0 if -(1 << 63) <= p64 < (1 << 63) else 1) if v else None)
        mk("mulhd_rand_%d" % i, a, b, "mulhd", (p64 >> 64) & m.M64)
        mk("mulhdu_rand_%d" % i, a, b, "mulhdu", ((a * b) >> 64) & m.M64)
        # division: the result is checked in the defined cases only (divisor not zero, no INT_MIN / -1); the o forms
        # set OV in the others (Book I 3.3.9: divwo, divwuo on the 32-bit operands, divdo, divduo on 64 in either mode)
        ovw = 1 if sb == 0 or (sa == -(1 << 31) and sb == -1) else 0
        if not ovw:
            q = abs(sa) // abs(sb) * (1 if (sa < 0) == (sb < 0) else -1)
            mk("divw_rand_%d" % i, a, b, "divw" + v, q, ov=0 if v else None, low32=True)
        elif v:
            mk("divw_rand_%d" % i, a, b, "divwo", None, ov=1, low32=True)
        if b & m.M32:
            mk("divwu_rand_%d" % i, a, b, "divwu" + v, (a & m.M32) // (b & m.M32), ov=0 if v else None, low32=True)
        elif v:
            mk("divwu_rand_%d" % i, a, b, "divwuo", None, ov=1, low32=True)
        sa64, sb64 = m.s64(a), m.s64(b)
        if sb64 != 0 and not (sa64 == -(1 << 63) and sb64 == -1):
            q = abs(sa64) // abs(sb64) * (1 if (sa64 < 0) == (sb64 < 0) else -1)
            mk("divd_rand_%d" % i, a, b, "divd" + v, q, ov=0 if v else None)
        elif v:
            mk("divd_rand_%d" % i, a, b, "divdo", None, ov=1)
        if b:
            mk("divdu_rand_%d" % i, a, b, "divdu" + v, a // b, ov=0 if v else None)
        elif v:
            mk("divdu_rand_%d" % i, a, b, "divduo", None, ov=1)
    # the overflow cases of the o forms, whatever the random inputs gave
    for name, a, b, op, low32 in [("divwo_zero", 7, 0xFFFFFFFF00000000, "divwo", True),
                                  ("divwo_min", 0x80000000, m.M64, "divwo", True),
                                  ("divwuo_zero", 7, 0x1234567800000000, "divwuo", True),
                                  ("divdo_zero", 7, 0, "divdo", False), ("divdo_min", 1 << 63, m.M64, "divdo", False),
                                  ("divduo_zero", 7, 0, "divduo", False),
                                  # a 32-bit form judges the low words only: these do not overflow
                                  ("divwo_high_word_only", 0x1234567800000006, 0xFFFFFFFF00000003, None, True)]:
        if op is None:
            mk(name, a, b, "divwo", 2, ov=0, low32=True)
        else:
            mk(name, a, b, op, None, ov=1, low32=low32)
    # record and OE together: CR0 from the low word of the result, SO copied from the new XER[SO]. A divide that
    # overflows leaves CR0 LT, GT and EQ undefined (Book I 3.3.9), so only XER is checked there.
    mk("mullwo_rec_overflow", 0x10000, 0x10000, "mullwo.", 1 << 32, ov=1, low32=True, rec=True)
    mk("mullwo_rec_negative", m.M64 - 1, 3, "mullwo.", -6, ov=0, low32=True, rec=True)
    mk("divwo_rec", 7, 0xFFFFFFFF00000002, "divwo.", 3, ov=0, low32=True, rec=True)
    mk("divwo_rec_negative", 0xFFFFFFF9, 2, "divwo.", -3, ov=0, low32=True, rec=True)
    mk("divwo_rec_zero", 7, 0, "divwo.", None, ov=1, low32=True)


def gen_int_shift(rng, out):
    def mk(name, ins, op, rd, ca=None, dest="r3"):
        c = Case(name)
        c.group = op
        for reg, v in ins:
            c.inp(reg, v)
        c.body.append(op)
        if ca is not None:
            c.body.append("mfxer r7")
        c.out(dest, rd & m.M64)
        if ca is not None:
            c.out("r7", ca << 29)
        out.append(c)

    for i in range(CASES_PER_OP):
        a = rint(rng)
        n = rng.choice([0, 1, 5, 31, 32, 33, 63, 64, 65, 127, rng.getrandbits(7)])
        low = a & m.M32
        sh6, sh7 = n & 0x3F, n & 0x7F
        ins = [("r4", a), ("r5", n)]
        mk("slw_rand_%d" % i, ins, "slw r3, r4, r5", 0 if sh6 >= 32 else (low << sh6) & m.M32)
        mk("srw_rand_%d" % i, ins, "srw r3, r4, r5", 0 if sh6 >= 32 else low >> sh6)
        mk("sld_rand_%d" % i, ins, "sld r3, r4, r5", 0 if sh7 >= 64 else (a << sh7) & m.M64)
        mk("srd_rand_%d" % i, ins, "srd r3, r4, r5", 0 if sh7 >= 64 else a >> sh7)
        s = m.s32(a)
        neg = 1 if s < 0 else 0
        if sh6 >= 32:
            res, ca = (m.M64 if neg else 0), (1 if neg and low else 0)
        else:
            res, ca = (s >> sh6) & m.M64, (1 if neg and (low & ((1 << sh6) - 1)) else 0)
        mk("sraw_rand_%d" % i, ins, "sraw r3, r4, r5", res, ca)
        k = n & 31
        mk("srawi_rand_%d" % i, [("r4", a)], "srawi r3, r4, %d" % k, (s >> k) & m.M64, 1 if neg and (low & ((1 << k) - 1)) else 0)
        s64 = m.s64(a)
        neg64 = 1 if s64 < 0 else 0
        if sh7 >= 64:
            res, ca = (m.M64 if neg64 else 0), (1 if neg64 and a else 0)
        else:
            res, ca = (s64 >> sh7) & m.M64, (1 if neg64 and (a & ((1 << sh7) - 1)) else 0)
        mk("srad_rand_%d" % i, ins, "srad r3, r4, r5", res, ca)
        k6 = n & 63
        mk("sradi_rand_%d" % i, [("r4", a)], "sradi r3, r4, %d" % k6, (s64 >> k6) & m.M64, 1 if neg64 and (a & ((1 << k6) - 1)) else 0)
        mk("cntlzw_rand_%d" % i, [("r4", a)], "cntlzw r3, r4", 32 - low.bit_length())
        mk("cntlzd_rand_%d" % i, [("r4", a)], "cntlzd r3, r4", 64 - a.bit_length())
        mk("extsb_rand_%d" % i, [("r4", a)], "extsb r3, r4", ((a & 0xFF) ^ 0x80) - 0x80)
        mk("extsh_rand_%d" % i, [("r4", a)], "extsh r3, r4", ((a & 0xFFFF) ^ 0x8000) - 0x8000)
        mk("extsw_rand_%d" % i, [("r4", a)], "extsw r3, r4", m.s32(a))


# ---- driver -----------------------------------------------------------------------------------------
HEADER = """# GENERATED by tests/ppc/gen/gen_random_instr.py (seed %s): do not edit; re-run the generator.
# Randomised inputs (edge-value pool plus a seeded generator) checked against the reference model in
# tests/ppc/gen/ppc_model.py (Power ISA rules, see its header). %s
"""


def build_files(skipped=None, gap_files=None, problems=None):
    """files: name -> text of the kept cases. skipped: appended (file, case name, key, reason) per left-out case.
    gap_files: filled with name -> text of the left-out cases (rand_gaps_*.s). problems: appended with a line per
    known_gaps.txt entry that matched no generated case (a stale or mistyped entry)."""
    files = {}
    used_mn, used_case, used_requires = set(), set(), set()

    def make(fname, fn, note, *extra):
        rng = random.Random("ppc-random-" + fname)
        cases = []
        fn(rng, cases, *extra)
        kept, gapped = [], []
        for c in cases:
            mn = c.mnemonic()
            gap = None
            if mn in GAP_MNEMONICS:
                gap = GAP_MNEMONICS[mn]
                used_mn.add(mn)
            elif (fname, c.key()) in GAP_CASES:
                gap = GAP_CASES[(fname, c.key())]
                used_case.add((fname, c.key()))
            if not gap and (fname, c.key()) in GAP_REQUIRES:
                c.requires.append(GAP_REQUIRES[(fname, c.key())][0])
                used_requires.add((fname, c.key()))
            if gap:
                gapped.append(c)
                if skipped is not None:
                    skipped.append((fname, c.name, c.key(), gap))
            else:
                kept.append(c)
        files[fname] = HEADER % (fname, note) + "\n" + "\n".join(c.render() for c in kept)
        if gap_files is not None and gapped:
            gap_files["rand_gaps_" + fname[len("rand_"):]] = (
                "# Cases left out by known_gaps.txt (the recompiler differs from the model): run to see which now pass.\n\n"
                + "\n".join(c.render() for c in gapped))

    make("rand_fpu_arith.s", gen_fpu, "FPU: double and single arithmetic, fused ops, conversions, NaN and denormal inputs.", 0)
    for mode in (1, 2, 3):
        make("rand_fpu_round%d.s" % mode, gen_fpu, "FPU with FPSCR RN = %d (mtfsf)." % mode, mode)
    make("rand_vmx_float.s", gen_vmx, "VMX / VMX128 floats with VSCR NJ clear and set: NaN, denormals, saturation, rounding.")
    make("rand_vmx_under_rn.s", gen_vmx_under_rn, "VMX arithmetic with the scalar FPSCR RN field set to 1, 2 and 3: expects round to nearest (AltiVec PEM rule, Xenia does the same; unverified on Xenon VMX128).")
    make("rand_int_arith.s", gen_int_arith, "Integer add/subtract family: carry in and out, overflow (o forms), record forms.")
    make("rand_int_muldiv.s", gen_int_muldiv, "Integer multiply and divide: high parts, overflow.")
    make("rand_int_shift.s", gen_int_shift, "Shifts (algebraic carry), count leading zeros, sign extension.")
    if problems is not None:
        for mn in sorted(set(GAP_MNEMONICS) - used_mn):
            problems.append("known_gaps.txt: mnemonic %s matches no generated case" % mn)
        for f, k in sorted(set(GAP_REQUIRES) - used_requires):
            problems.append("known_gaps.txt: requires case %s %s matches no generated case" % (f, k))
        if GAP_REQUIRES_EXPECT is not None and len(used_requires) != GAP_REQUIRES_EXPECT:
            problems.append("known_gaps.txt: expect-requires %d, but %d cases are marked"
                            % (GAP_REQUIRES_EXPECT, len(used_requires)))
        if GAP_REQUIRES and GAP_REQUIRES_EXPECT is None:
            problems.append("known_gaps.txt: no `expect-requires <n>` line")
        for f, k in sorted(set(GAP_CASES) - used_case):
            problems.append("known_gaps.txt: case %s %s matches no generated case" % (f, k))
        n = len(skipped) if skipped is not None else None
        if n is not None and GAP_EXPECT is not None and n != GAP_EXPECT:
            problems.append("known_gaps.txt: expect %d, but %d cases are left out" % (GAP_EXPECT, n))
        if GAP_EXPECT is None and (GAP_MNEMONICS or GAP_CASES):
            problems.append("known_gaps.txt: no `expect <n>` line")
    return files


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=os.path.join(HERE, "..", "asm"))
    ap.add_argument("--check", action="store_true")
    ap.add_argument("--list-skipped", action="store_true")
    ap.add_argument("--emit-gaps", metavar="DIR", help="write the left-out cases as DIR/rand_gaps_*.s (a fix landed? re-configure, run ppc_tests 'rand_gaps_*')")
    ap.add_argument("--keys", action="store_true", help="print file, case name, key of every generated case (also the left-out ones)")
    args = ap.parse_args()
    skipped, problems, gap_files = [], [], {}
    files = build_files(skipped, gap_files, problems)
    if args.keys:
        saved = (dict(GAP_MNEMONICS), dict(GAP_CASES))
        GAP_MNEMONICS.clear(); GAP_CASES.clear()
        for fname, fn, extra in [("rand_fpu_arith.s", gen_fpu, (0,)), ("rand_fpu_round1.s", gen_fpu, (1,)), ("rand_fpu_round2.s", gen_fpu, (2,)),
                                 ("rand_fpu_round3.s", gen_fpu, (3,)), ("rand_vmx_float.s", gen_vmx, ()), ("rand_vmx_under_rn.s", gen_vmx_under_rn, ()),
                                 ("rand_int_arith.s", gen_int_arith, ()), ("rand_int_muldiv.s", gen_int_muldiv, ()), ("rand_int_shift.s", gen_int_shift, ())]:
            rng = random.Random("ppc-random-" + fname)
            cs = []
            fn(rng, cs, *extra)
            for c in cs:
                print(fname, "test_" + c.name, c.key(), c.mnemonic())
        GAP_MNEMONICS.update(saved[0]); GAP_CASES.update(saved[1])
        return 0
    if args.list_skipped:
        for f, n, k, why in skipped:
            print(f, n, k, why)
        return 0
    if args.emit_gaps:
        os.makedirs(args.emit_gaps, exist_ok=True)
        for fname, text in gap_files.items():
            with open(os.path.join(args.emit_gaps, fname), "w") as f:
                f.write(text)
        print("wrote %d files with %d left-out cases to %s" % (len(gap_files), len(skipped), args.emit_gaps))
        return 1 if problems else 0
    if args.check:
        bad = 0
        for fname, text in files.items():
            path = os.path.join(args.out, fname)
            try:
                have = open(path).read()
            except OSError:
                have = None
            if have != text:
                print("gen_random_instr: %s differs from the generator output; re-run tests/ppc/gen/gen_random_instr.py" % fname)
                bad = 1
        print("gen_random_instr: %d cases left out by known_gaps.txt (expected %s)" % (len(skipped), GAP_EXPECT))
        for p in problems:
            print("gen_random_instr: " + p)
        return 1 if (bad or problems) else 0
    for p in problems:
        print("gen_random_instr: " + p, file=sys.stderr)
    for fname, text in files.items():
        with open(os.path.join(args.out, fname), "w") as f:
            f.write(text)
    print("wrote %d files, %d cases, %d left out" % (len(files), sum(t.count("\ntest_") + (1 if t.startswith("test_") else 0) for t in files.values()), len(skipped)))
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
