# FPSCR RN writes (mtfsf with a field mask, mtfsfi, mtfsb0, mtfsb1) and how RN reaches FPU and VMX arithmetic.
# FPSCR fields are numbered from the most significant: FM bit 0x80 selects field 0 (FX, FEX, VX, OX), FM bit 0x01
# field 7 (XE, NI, RN); mtfsfi BF=7 and mtfsb0/mtfsb1 bits 30-31 write RN. VMX float arithmetic rounds to nearest
# whatever RN says (AltiVec PEM rule, Xenia does the same; unverified on Xenon VMX128: needs a console run), and
# leaves RN for the FPU instructions after it. The VMX cases need codegen vmx_round_nearest (`#_ REQUIRES`), the
# default: the default set (ppc.*) runs them, the opt-out set (ppc_off.*, vmx_round_nearest = false) leaves them out.

test_mtfsf_field7_sets_rn:
  #_ REGISTER_IN f8 0x0000000000000000
  #_ REGISTER_IN f9 0x0000000000000001
  mtfsf 1, f9
  mffs f3
  mtfsf 255, f8
  blr
  #_ REGISTER_OUT f3 0x0000000000000001

test_mtfsf_field0_leaves_rn:
  #_ REGISTER_IN f8 0x0000000000000000
  #_ REGISTER_IN f9 0x0000000000000003
  mtfsf 128, f9
  mffs f3
  mtfsf 255, f8
  blr
  #_ REGISTER_OUT f3 0x0000000000000000

test_mtfsfi_field7_sets_rn:
  #_ REGISTER_IN f8 0x0000000000000000
  mtfsfi 7, 2
  mffs f3
  mtfsf 255, f8
  blr
  #_ REGISTER_OUT f3 0x0000000000000002

test_mtfsfi_other_field_leaves_rn:
  #_ REGISTER_IN f8 0x0000000000000000
  mtfsfi 7, 1
  mtfsfi 0, 3
  mffs f3
  mtfsf 255, f8
  blr
  #_ REGISTER_OUT f3 0x0000000000000001

test_mtfsfi_rounds_fadd:
  #_ REGISTER_IN f8 0x0000000000000000
  #_ REGISTER_IN f4 0x3FF0000000000000
  #_ REGISTER_IN f5 0x3CA0000000000000
  mtfsfi 7, 2
  fadd f3, f4, f5
  mtfsf 255, f8
  blr
  #_ REGISTER_OUT f3 0x3FF0000000000001

test_mtfsb1_sets_rn_bits:
  #_ REGISTER_IN f8 0x0000000000000000
  mtfsb1 31
  mffs f3
  mtfsb1 30
  mffs f4
  mtfsb0 31
  mffs f5
  mtfsf 255, f8
  blr
  #_ REGISTER_OUT f3 0x0000000000000001
  #_ REGISTER_OUT f4 0x0000000000000003
  #_ REGISTER_OUT f5 0x0000000000000002

test_rn_kept_across_vmx_fpu:
  #_ REGISTER_IN f8 0x0000000000000000
  #_ REGISTER_IN f9 0x0000000000000002
  #_ REGISTER_IN f4 0x3FF0000000000000
  #_ REGISTER_IN f5 0x3CA0000000000000
  #_ REGISTER_IN v4 [3F800000, 3F800000, 3F800000, 3F800000]
  #_ REGISTER_IN v5 [33800000, 33800000, 33800000, 33800000]
  mtfsf 255, f9
  vaddfp v3, v4, v5
  mffs f6
  fadd f3, f4, f5
  mtfsf 255, f8
  blr
  #_ REGISTER_OUT f6 0x0000000000000002
  #_ REGISTER_OUT f3 0x3FF0000000000001

test_rn_kept_across_vmx:
  #_ REQUIRES vmx_round_nearest
  #_ REGISTER_IN f8 0x0000000000000000
  #_ REGISTER_IN f9 0x0000000000000002
  #_ REGISTER_IN f4 0x3FF0000000000000
  #_ REGISTER_IN f5 0x3CA0000000000000
  #_ REGISTER_IN v4 [3F800000, 3F800000, 3F800000, 3F800000]
  #_ REGISTER_IN v5 [33800000, 33800000, 33800000, 33800000]
  mtfsf 255, f9
  vaddfp v3, v4, v5
  mffs f6
  fadd f3, f4, f5
  mtfsf 255, f8
  blr
  #_ REGISTER_OUT v3 [3F800000, 3F800000, 3F800000, 3F800000]
  #_ REGISTER_OUT f6 0x0000000000000002
  #_ REGISTER_OUT f3 0x3FF0000000000001

test_mtfsf_between_vmx_ops:
  #_ REQUIRES vmx_round_nearest
  #_ REGISTER_IN f8 0x0000000000000000
  #_ REGISTER_IN f9 0x0000000000000002
  #_ REGISTER_IN v4 [3F800000, 3F800000, 3F800000, 3F800000]
  #_ REGISTER_IN v5 [33800000, 33800000, 33800000, 33800000]
  vaddfp v6, v4, v5
  mtfsf 255, f9
  vaddfp v3, v4, v5
  mtfsf 255, f8
  blr
  #_ REGISTER_OUT v3 [3F800000, 3F800000, 3F800000, 3F800000]
