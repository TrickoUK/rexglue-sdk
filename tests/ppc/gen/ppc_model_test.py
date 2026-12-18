#!/usr/bin/env python3
"""Checks the reference model (ppc_model.py) against results the fixed instr_*.s tests already pin (so the
generated tests are measured by a model that agrees with them) and a few IEEE facts. Exit 0 = passed."""
import os
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ppc_model as m  # noqa: E402

D, S = m.DOUBLE, m.SINGLE


class Model(unittest.TestCase):
    def test_fadd_denormal_result_kept(self):  # instr_fadd.s test_fadd_fpu_keeps_ieee_denormal_result
        self.assertEqual(m.fp_add(0x0010000000000000, 0x800FFFFFFFFFFFFF, D), 0x1)

    def test_fadd_simple(self):
        self.assertEqual(m.fp_add(0x3FF0000000000000, 0x4000000000000000, D), 0x4008000000000000)

    def test_vmaddfp_rounding(self):  # instr_vmaddfp.s test_vmaddfp_1
        self.assertEqual([m.v_madd(x, x, x, False) for x in (0x3F800000, 0x3FC00000, 0x3F8CCCCD, 0x3FF33333)],
                         [0x40000000, 0x40700000, 0x4013D70B, 0x40B051EB])

    def test_vmx_nj_flush(self):  # seq_vmx_nj_flush.s vaddfp
        a = [0x80000001, 0x00000001, 0x80800001, 0x00800001]
        b = [0x80800000, 0x00800000, 0x00800000, 0x80800000]
        self.assertEqual([m.v_add(x, y, True) for x, y in zip(a, b)], [0x80800000, 0x00800000, 0x80000000, 0x00000000])
        self.assertEqual([m.v_add(x, y, False) for x, y in zip(a, b)], [0x80800001, 0x00800001, 0x80000001, 0x00000001])

    def test_fctiw_nan_and_range(self):  # instr_fctiw.s, instr_fctixz.s
        self.assertEqual(m.fctiwz(0x7FF8000000000000), 0xFFFFFFFF80000000)
        self.assertEqual(m.fctiwz(0xBFF0000000000000), 0xFFFFFFFFFFFFFFFF)
        self.assertEqual(m.fctiwz(0xC1E0000000000000), 0xFFFFFFFF80000000)
        self.assertEqual(m.fctidz(0x43E0000000000000), 0x7FFFFFFFFFFFFFFF)

    def test_rounding_modes(self):
        one_ulp = 0x3CA0000000000000  # 2^-53: half an ulp of 1.0
        self.assertEqual(m.fp_add(0x3FF0000000000000, one_ulp, D, 0), 0x3FF0000000000000)  # tie to even
        self.assertEqual(m.fp_add(0x3FF0000000000000, one_ulp, D, 2), 0x3FF0000000000001)  # toward +inf
        self.assertEqual(m.fp_add(0x3FF0000000000000, one_ulp, D, 1), 0x3FF0000000000000)  # toward zero

    def test_invalid_operations_give_the_default_nan(self):
        self.assertEqual(m.fp_add(0x7FF0000000000000, 0xFFF0000000000000, D), 0x7FF8000000000000)
        self.assertEqual(m.fp_mul(0x7FF0000000000000, 0, D), 0x7FF8000000000000)
        self.assertEqual(m.fp_div(0, 0, D), 0x7FF8000000000000)

    def test_snan_before_qnan(self):
        self.assertEqual(m.fp_add(0x7FF8000000000001, 0x7FF0000000000002, D), 0x7FF8000000000002)

    def test_overflow(self):
        self.assertEqual(m.fp_mul(0x7FEFFFFFFFFFFFFF, 0x4000000000000000, D), 0x7FF0000000000000)
        self.assertEqual(m.fp_mul(0x7FEFFFFFFFFFFFFF, 0x4000000000000000, D, 1), 0x7FEFFFFFFFFFFFFF)

    def test_addc_carry_pinned_by_instr_addc(self):  # instr_addc.s test_addc_1..3: r6 = CA after addc
        def addc(a, b):
            r, ca = m.add_carry(a, b, 0)
            return r, ca
        self.assertEqual(addc(1, 2), (3, 0))
        self.assertEqual(addc(m.M64, 0), (m.M64, 0))
        self.assertEqual(addc(m.M64, 1), (0, 1))

    def test_adde_carry_in_pinned_by_instr_adde(self):  # instr_adde.s test_adde_2: CA=1 in, 1 + 2 + 1 = 4
        self.assertEqual(m.add_carry(1, 2, 1), (4, 0))
        self.assertEqual(m.add_carry(m.M64, 0, 1), (0, 1))

    def test_overflow_flag(self):
        self.assertEqual(m.add_ov((1 << 63) - 1, 1, ((1 << 63) - 1 + 1) & m.M64), 1)
        self.assertEqual(m.add_ov(1, 2, 3), 0)

    def test_32_bit_mode_status(self):  # titles run with MSR[SF] = 0 (ppc_model.py header)
        self.assertEqual(m.add_carry32(0xF1, 0xFFFFFFFF, 0), 1)  # carry out of bit 32, not of bit 0
        self.assertEqual(m.add_carry32(m.M64, 1, 0), 1)
        self.assertEqual(m.add_carry32(0xFFFFFFFF00000000, 0xFFFFFFFF00000000, 0), 0)  # high words ignored
        self.assertEqual(m.add_ov32(0x7FFFFFFF, 1, 0), 1)
        self.assertEqual(m.add_ov32((1 << 63) - 1, 1, 0), 0)  # low words -1 + 1: no 32-bit overflow
        self.assertEqual(m.add_ov32(0, 0x7FFFFFFF, 1), 1)
        self.assertEqual(m.cr0_32(0x80000000, 0), 8 << 28)  # 64-bit positive, low word negative: LT
        self.assertEqual(m.cr0_32(0xFFFFFFFF00000000, 1), 3 << 28)  # low word zero: EQ, plus SO


if __name__ == "__main__":
    unittest.main()
