"""Reference model for the generated PPC instruction tests (gen_random_instr.py).

Exact arithmetic on fractions.Fraction, rounded to an IEEE format by hand, so the model does not depend
on the host's FPU, on the recompiler's lowering or on Python's float. It is written from the PowerPC
architecture rules (Power ISA book I, AltiVec PEM) and the Xbox 360 notes the existing instr_*.s tests
record; it is not copied from the recompiler.

Each rule says what backs it. "Settled" = stated by the cited ISA text (Power ISA 2.07 Book I, AltiVec PEM) or pinned
by an existing fixed instr_*.s test. "Unverified" = the architecture text says it but no source we hold, and no
console result, confirms it for Xenon: the generated tests avoid or isolate those cases (see below).

  * FPU (Book I 4.6.2-4.6.6): round to nearest even or the FPSCR RN mode (4.3.6), denormals kept (settled: instr_fadd.s),
    one rounding for fused ops (settled); a signalling NaN is quieted (settled, 4.5.1).
  * Several NaN operands (priority between them: A, B, C, SNaN before QNaN): UNVERIFIED. The generator emits at most
    one NaN operand per case, so no generated test depends on that priority.
  * Invalid operations (inf - inf, 0 * inf, 0 / 0, inf / inf) give the default QNaN 0x7FF8000000000000 (4.5.1): settled
    by the ISA text, unverified on Xenon hardware (the host default is the negative NaN). Kept: known_gaps.txt lists the
    cases the recompiler differs on.
  * fnmadd / fnmsub do not negate a NaN result (4.6.6 text): settled by the text, unverified on hardware.
  * VMX floats: round to nearest only, whatever the scalar FPSCR RN holds: UNVERIFIED on Xenon (documented for AltiVec (AltiVec PEM, Motorola/Freescale), Xenia does the same (fixed VMX MXCSR);
    verify with a console run of rand_vmx_under_rn.s, as for the NaN rules). With VSCR NJ set, denormal inputs and results become
    signed zero: settled for vaddfp, vmaddfp, vmulfp128, vaddfp128 (pinned by seq_vmx_nj_flush.s); for the other VMX
    and VMX128 ops it is the same rule applied by analogy: UNVERIFIED. NaN results use the single-precision default
    QNaN 0x7FC00000: unverified on hardware.
  * Integer: titles run in 32-bit mode (MSR[SF] = 0). Results are the full 64-bit values, but the mode dependent
    status follows the low 32 bits (Book I 3.3.9 and the Rc=1 rule: "in 32-bit mode ... the low-order 32 bits"): CA is
    the carry out of bit 32, OV of the add, subtract and negate forms the signed overflow of the 32-bit sum, CR0 the
    signed compare of the low 32 bits with 0. Doubleword multiply and divide (mulldo, divdo, divduo) judge OV on 64
    bits in either mode; mullwo, divwo and divwuo on 32. Settled by the titles' own code: in the recompiled main-lane
    and stable games (2026-12-18, 22 titles) there are 222 sign tests of CR0 (blt, bge, bgt, ble) right after a 32-bit
    record form whose 64-bit result can never be negative (rlwinm. with MB = 0, rotlwi., slw., srw.: the high word is
    0), e.g. `lwz r11,0(r27); rotlwi. r11,r11,0; bge`. In 64-bit mode CR0 would never be LT there (blt never taken,
    bge always, ble the same as beq); the compiler emitted them because CR0 follows the low word. Xenia (Canary, "Titles run in 32-bit mode", its UpdateCR truncates
    to 32 bits, CA and OV from the low words; its MSR "dumped from a real 360" is 0x9030, SF clear) agrees.
"""
from fractions import Fraction
import struct

M64 = (1 << 64) - 1
M32 = (1 << 32) - 1

# (precision bits, emin, emax)
DOUBLE = (53, -1022, 1023)
SINGLE = (24, -126, 127)
EXPBITS = {DOUBLE: 11, SINGLE: 8}


def s64(x):
    x &= M64
    return x - (1 << 64) if x >> 63 else x


def s32(x):
    x &= M32
    return x - (1 << 32) if x >> 31 else x


# ---- IEEE bit patterns ------------------------------------------------------------------------------
def fmt_of(width):
    return DOUBLE if width == 64 else SINGLE


def parts(bits, fmt):
    p, emin, emax = fmt
    eb = EXPBITS[fmt]
    mb = p - 1
    sign = bits >> (mb + eb)
    exp = (bits >> mb) & ((1 << eb) - 1)
    man = bits & ((1 << mb) - 1)
    return sign, exp, man


def is_nan(bits, fmt):
    s, e, m = parts(bits, fmt)
    return e == (1 << EXPBITS[fmt]) - 1 and m != 0


def is_snan(bits, fmt):
    s, e, m = parts(bits, fmt)
    return is_nan(bits, fmt) and not (m >> (fmt[0] - 2)) & 1


def quiet(bits, fmt):
    return bits | (1 << (fmt[0] - 2))


def default_nan(fmt):
    p = fmt[0]
    eb = EXPBITS[fmt]
    return (((1 << eb) - 1) << (p - 1)) | (1 << (p - 2))


def is_inf(bits, fmt):
    s, e, m = parts(bits, fmt)
    return e == (1 << EXPBITS[fmt]) - 1 and m == 0


def is_zero(bits, fmt):
    s, e, m = parts(bits, fmt)
    return e == 0 and m == 0


def is_denormal(bits, fmt):
    s, e, m = parts(bits, fmt)
    return e == 0 and m != 0


def sign_of(bits, fmt):
    return bits >> (fmt[0] - 1 + EXPBITS[fmt])


def inf_bits(sign, fmt):
    p = fmt[0]
    eb = EXPBITS[fmt]
    return (sign << (p - 1 + eb)) | (((1 << eb) - 1) << (p - 1))


def zero_bits(sign, fmt):
    return sign << (fmt[0] - 1 + EXPBITS[fmt])


def to_fraction(bits, fmt):
    p, emin, emax = fmt
    s, e, m = parts(bits, fmt)
    if e == 0:
        v = Fraction(m, 1) * Fraction(2) ** (emin - (p - 1))
    else:
        v = Fraction((1 << (p - 1)) | m, 1) * Fraction(2) ** (e - (1 << (EXPBITS[fmt] - 1)) + 1 - (p - 1))
    return -v if s else v


def maxfinite(fmt):
    p, emin, emax = fmt
    return Fraction((1 << p) - 1, 1) * Fraction(2) ** (emax - (p - 1))


def from_fraction(v, fmt, mode=0, zero_sign=0):
    """Round the exact value v to `fmt`. mode: 0 nearest even, 1 toward zero, 2 toward +inf, 3 toward -inf."""
    p, emin, emax = fmt
    eb = EXPBITS[fmt]
    if v == 0:
        return zero_bits(zero_sign, fmt)
    neg = v < 0
    a = -v if neg else v
    # exponent e: 2^e <= a < 2^(e+1)
    e = a.numerator.bit_length() - a.denominator.bit_length()
    if Fraction(2) ** e > a:
        e -= 1
    q = max(e, emin) - (p - 1)  # quantum exponent
    scaled = a / Fraction(2) ** q
    n = scaled.numerator // scaled.denominator
    rem = scaled - n
    up = False
    if rem:
        if mode == 0:
            up = rem > Fraction(1, 2) or (rem == Fraction(1, 2) and n & 1)
        elif mode == 1:
            up = False
        elif mode == 2:
            up = not neg
        else:
            up = neg
    if up:
        n += 1
    val = Fraction(n) * Fraction(2) ** q
    if val > maxfinite(fmt):
        # overflow: to infinity, or to the largest finite number for the directed modes that go the other way
        to_inf = mode == 0 or (mode == 2 and not neg) or (mode == 3 and neg)
        return inf_bits(int(neg), fmt) if to_inf else (int(neg) << (p - 1 + eb)) | (((1 << eb) - 2) << (p - 1)) | ((1 << (p - 1)) - 1)
    if n == 0:
        return zero_bits(int(neg), fmt)
    # encode
    if n >= (1 << (p - 1)) and (q + (p - 1)) >= emin:
        # normal: n in [2^(p-1), 2^p]
        if n == (1 << p):
            n >>= 1
            q += 1
        ex = q + (p - 1) + (1 << (eb - 1)) - 1
        return (int(neg) << (p - 1 + eb)) | (ex << (p - 1)) | (n & ((1 << (p - 1)) - 1))
    # denormal (n < 2^(p-1)); n == 2^(p-1) after rounding is the smallest normal
    if n == (1 << (p - 1)):
        return (int(neg) << (p - 1 + eb)) | (1 << (p - 1))
    return (int(neg) << (p - 1 + eb)) | n


def flush(bits, fmt):
    return zero_bits(sign_of(bits, fmt), fmt) if is_denormal(bits, fmt) else bits


# ---- floating point operations ----------------------------------------------------------------------
class Invalid(Exception):
    pass


def nan_result(operands, fmt):
    """The NaN an operation with these operand bit patterns returns, or None when none is a NaN."""
    for b in operands:
        if is_snan(b, fmt):
            return quiet(b, fmt)
    for b in operands:
        if is_nan(b, fmt):
            return b
    return None


def fp_fma(a, b, c, fmt, mode=0, nj=False, negate=False, sub=False, out_fmt=None, nan_order=None):
    """(a * c) +/- b, one rounding: the PPC fmadd family (frD = frA * frC + frB). a, b, c are bit patterns;
    b may be None (a plain product). Returns the result bit pattern in `fmt` (callers widen singles)."""
    ops = [a] + ([b] if b is not None else []) + [c]
    if nan_order is not None:
        ops = [x for x in nan_order]
    nan = nan_result(ops, fmt)
    if nan is not None:
        return nan  # a NaN result is not negated
    a_inf, c_inf = is_inf(a, fmt), is_inf(c, fmt)
    if (a_inf and is_zero(c, fmt)) or (c_inf and is_zero(a, fmt)):
        return default_nan(fmt)
    psign = sign_of(a, fmt) ^ sign_of(c, fmt)
    if b is not None:
        bsign = sign_of(b, fmt) ^ (1 if sub else 0)
    if a_inf or c_inf:
        if b is not None and is_inf(b, fmt) and bsign != psign:
            return default_nan(fmt)
        r = inf_bits(psign, fmt)
    elif b is not None and is_inf(b, fmt):
        r = inf_bits(bsign, fmt)
    else:
        prod = to_fraction(a, fmt) * to_fraction(c, fmt)
        if b is None:
            total = prod
            zsign = psign
        else:
            bv = to_fraction(b, fmt)
            if sub:
                bv = -bv
            total = prod + bv
            if total == 0:
                if (prod == 0 and bv == 0) and psign == bsign:
                    zsign = psign
                else:
                    zsign = 1 if mode == 3 else 0
            else:
                zsign = 0
        r = from_fraction(total, fmt, mode, zsign)
    if negate:
        r ^= 1 << (fmt[0] - 1 + EXPBITS[fmt])
    return r


def fp_add(a, b, fmt, mode=0, sub=False):
    nan = nan_result([a, b], fmt)
    if nan is not None:
        return nan
    bsign = sign_of(b, fmt) ^ (1 if sub else 0)
    if is_inf(a, fmt) and is_inf(b, fmt):
        return default_nan(fmt) if sign_of(a, fmt) != bsign else inf_bits(bsign, fmt)
    if is_inf(a, fmt):
        return a
    if is_inf(b, fmt):
        return inf_bits(bsign, fmt)
    av, bv = to_fraction(a, fmt), to_fraction(b, fmt)
    if sub:
        bv = -bv
    total = av + bv
    if total == 0:
        if av == 0 and bv == 0 and sign_of(a, fmt) == bsign:
            zsign = bsign
        else:
            zsign = 1 if mode == 3 else 0
        return zero_bits(zsign, fmt)
    return from_fraction(total, fmt, mode)


def fp_mul(a, c, fmt, mode=0):
    return fp_fma(a, None, c, fmt, mode)


def fp_div(a, b, fmt, mode=0):
    nan = nan_result([a, b], fmt)
    if nan is not None:
        return nan
    sign = sign_of(a, fmt) ^ sign_of(b, fmt)
    if (is_zero(a, fmt) and is_zero(b, fmt)) or (is_inf(a, fmt) and is_inf(b, fmt)):
        return default_nan(fmt)
    if is_inf(a, fmt) or is_zero(b, fmt):
        return inf_bits(sign, fmt)
    if is_inf(b, fmt) or is_zero(a, fmt):
        return zero_bits(sign, fmt)
    return from_fraction(to_fraction(a, fmt) / to_fraction(b, fmt), fmt, mode, sign)


def frsp(a, mode=0):
    """Double bits -> single-rounded value, as double bits."""
    if is_nan(a, DOUBLE):
        q = quiet(a, DOUBLE)
        return q & ~((1 << 29) - 1)
    if is_inf(a, DOUBLE):
        return a
    if is_zero(a, DOUBLE):
        return a
    return widen(from_fraction(to_fraction(a, DOUBLE), SINGLE, mode, sign_of(a, DOUBLE)))


def widen(s):
    """Single bits -> double bits (exact)."""
    if is_nan(s, SINGLE):
        return (sign_of(s, SINGLE) << 63) | (0x7FF << 52) | ((s & ((1 << 23) - 1)) << 29)
    if is_inf(s, SINGLE):
        return inf_bits(sign_of(s, SINGLE), DOUBLE)
    return from_fraction(to_fraction(s, SINGLE), DOUBLE, 0, sign_of(s, SINGLE)) if not is_zero(s, SINGLE) else zero_bits(sign_of(s, SINGLE), DOUBLE)


def fctiwz(a):
    if is_nan(a, DOUBLE):
        return 0xFFFFFFFF80000000
    v = to_fraction(a, DOUBLE) if not is_inf(a, DOUBLE) else (Fraction(1 << 40) if sign_of(a, DOUBLE) == 0 else Fraction(-(1 << 40)))
    t = int(v)  # truncates toward zero
    t = max(-(1 << 31), min((1 << 31) - 1, t))
    return t & M64


def fctidz(a):
    if is_nan(a, DOUBLE):
        return 0x8000000000000000
    v = to_fraction(a, DOUBLE) if not is_inf(a, DOUBLE) else (Fraction(1 << 70) if sign_of(a, DOUBLE) == 0 else Fraction(-(1 << 70)))
    t = int(v)
    t = max(-(1 << 63), min((1 << 63) - 1, t))
    return t & M64


# ---- VMX float lanes ---------------------------------------------------------------------------------
def vin(bits, nj):
    return flush(bits, SINGLE) if nj else bits


def vout(bits, nj):
    return flush(bits, SINGLE) if nj else bits


def v_add(a, b, nj, sub=False):
    a, b = vin(a, nj), vin(b, nj)
    return vout(fp_add(a, b, SINGLE, 0, sub), nj)


def v_mul(a, c, nj):
    a, c = vin(a, nj), vin(c, nj)
    return vout(fp_mul(a, c, SINGLE), nj)


def v_madd(a, c, b, nj, nmsub=False):
    """vmaddfp (a * c + b) / vnmsubfp (-(a * c - b))."""
    a, c, b = vin(a, nj), vin(c, nj), vin(b, nj)
    if nmsub:
        return vout(fp_fma(a, b, c, SINGLE, 0, False, negate=True, sub=True, nan_order=[a, b, c]), nj)
    return vout(fp_fma(a, b, c, SINGLE, 0, False, nan_order=[a, b, c]), nj)


def v_minmax(a, b, nj, want_max):
    a, b = vin(a, nj), vin(b, nj)
    nan = nan_result([a, b], SINGLE)
    if nan is not None:
        return nan

    def key(x):
        # infinities outside every finite value; -0 orders below +0
        if is_inf(x, SINGLE):
            return (Fraction(10) ** 60 * (1 if sign_of(x, SINGLE) == 0 else -1), 0)
        v = to_fraction(x, SINGLE)
        return (v, 0 if v != 0 else (1 if sign_of(x, SINGLE) == 0 else -1))
    ka, kb = key(a), key(b)
    if want_max:
        return vout(a if ka >= kb else b, nj)
    return vout(a if ka <= kb else b, nj)


def v_cmp(a, b, nj, kind):
    a, b = vin(a, nj), vin(b, nj)
    if is_nan(a, SINGLE) or is_nan(b, SINGLE):
        return 0
    def val(x):
        if is_inf(x, SINGLE):
            return Fraction(10) ** 60 * (1 if sign_of(x, SINGLE) == 0 else -1)
        return to_fraction(x, SINGLE)
    av, bv = val(a), val(b)
    ok = {"eq": av == bv, "gt": av > bv, "ge": av >= bv}[kind]
    return M32 if ok else 0


def v_rfi(a, nj, mode_name):
    a = vin(a, nj)
    if is_nan(a, SINGLE):
        return quiet(a, SINGLE)
    if is_inf(a, SINGLE) or is_zero(a, SINGLE):
        return a
    v = to_fraction(a, SINGLE)
    fl = v.numerator // v.denominator
    frac = v - fl
    if mode_name == "z":
        r = int(v)
    elif mode_name == "m":
        r = fl
    elif mode_name == "p":
        r = fl + (1 if frac else 0)
    else:  # n: nearest even
        r = fl + (1 if frac > Fraction(1, 2) or (frac == Fraction(1, 2) and fl & 1) else 0)
    if r == 0:
        return zero_bits(sign_of(a, SINGLE), SINGLE)
    return from_fraction(Fraction(r), SINGLE)


def v_cts(a, imm, signed, nj):
    a = vin(a, nj)
    if is_nan(a, SINGLE):
        return 0
    if is_inf(a, SINGLE):
        v = Fraction(1 << 60) * (1 if sign_of(a, SINGLE) == 0 else -1)
    else:
        v = to_fraction(a, SINGLE) * (1 << imm)
    t = int(v)
    lo, hi = (-(1 << 31), (1 << 31) - 1) if signed else (0, M32)
    return max(lo, min(hi, t)) & M32


def v_cf(w, imm, signed, nj):
    n = s32(w) if signed else w & M32
    return vout(from_fraction(Fraction(n, 1 << imm), SINGLE), nj)


# ---- integer ----------------------------------------------------------------------------------------
def add_carry(a, b, cin):
    t = (a & M64) + (b & M64) + cin
    return t & M64, t >> 64


def add_ov(a, b, r):
    return ((a ^ r) & (b ^ r)) >> 63 & 1


# 32-bit mode (the titles' mode, see the header): status from the low words.
def add_carry32(a, b, cin):
    """CA in 32-bit mode: the carry out of bit 32 of a + b + cin."""
    return ((a & M32) + (b & M32) + cin) >> 32


def add_ov32(a, b, cin):
    """OV in 32-bit mode: a + b + cin overflows as a signed 32-bit sum."""
    v = s32(a) + s32(b) + cin
    return 0 if -(1 << 31) <= v < (1 << 31) else 1


def cr0_32(r, so):
    """CR0 after a record form in 32-bit mode: the low 32 bits of the result compared with 0, then SO."""
    v = s32(r)
    return ((8 if v < 0 else 4 if v > 0 else 2) | so) << 28
