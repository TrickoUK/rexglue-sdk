# Generated PPC instruction tests

`gen_random_instr.py` writes `../asm/rand_*.s`: ordinary `instr_*`-style tests (`#_ REGISTER_IN` / `#_ REGISTER_OUT`)
whose inputs come from a pool of edge values (zero, denormals, infinities, NaNs, carry and overflow boundaries) and a seeded
random generator, and whose expected results come from the reference model `ppc_model.py` (exact `Fraction` arithmetic
rounded by hand, written from the Power ISA and AltiVec rules; it does not use the host FPU or the recompiler). The output
is deterministic and committed. Groups: FPU arithmetic, fused and single forms, conversions (`rand_fpu_arith`), the same
under FPSCR RN 1 to 3 set with `mtfsf` (`rand_fpu_round1..3`), VMX and VMX128 floats with VSCR NJ clear and set
(`rand_vmx_float`), VMX arithmetic while the scalar RN field is not 0 (`rand_vmx_under_rn`), integer add/subtract with carry,
overflow and record forms (`rand_int_arith`), multiply and divide (`rand_int_muldiv`), shifts, count leading zeros and sign
extension (`rand_int_shift`).

```
python3 tests/ppc/gen/gen_random_instr.py            # rewrite the files (after changing the generator, the model or known_gaps.txt)
python3 tests/ppc/gen/gen_random_instr.py --check     # what ctest ppc.random_tests_current runs
python3 tests/ppc/gen/gen_random_instr.py --list-skipped
```

Run them like the other PPC tests (`ctest --test-dir <build> -C Release -R "^ppc\.rand" -j<n> --output-on-failure`, through
`tools/heavy.sh` in this project); `ppc_tests 'rand_*'` runs them in one process. The new cases need a CMake re-configure
(the `asm/*.s` list is a glob).

## Known deviations: `known_gaps.txt`

The model is the architecture, not the recompiler. The first run (2026-12-18) found cases where the recompiler differs;
they are left out of the `.s` files (so the suite is green and a regression elsewhere shows) and listed in
`known_gaps.txt` with the reason, either per mnemonic or per case. When the recompiler is fixed, delete the lines and
regenerate: the cases come back and must pass. Do not add a line to make a new failure go away without a reason that names
the rule: a failure is a recompiler finding first. Findings of the first run:

- `addo`, `addo.`, `subfo`, `nego`, `mullwo`, `mulldo` and the other OE forms: the recompiler throws "Unimplemented PPC instruction".
- Record forms (`add.`, `subf.`, `neg.` ...) set CR0 from the low 32 bits of the result; in 64-bit mode CR0 compares all 64.
- `addc`, `adde`, `addze`, `addme`, `subfc`, `subfe`, `subfze`, `subfme` set XER.CA from the 32-bit carry; in 64-bit mode CA is the carry out of bit 0.
- VMX arithmetic (`vaddfp`, `vmaddfp`, `vcfsx`) follows the host rounding mode `mtfsf` set from the scalar FPSCR RN field; VMX always rounds to nearest.
- NaNs: `vmaxfp`/`vminfp` return the second operand when one is NaN (AltiVec returns the NaN); NaN operand priority follows the host (the ISA takes a signalling NaN before a quiet one), and an invalid operation gives the host's negative default NaN (the ISA: positive `0x7FF8...` / `0x7FC00000`); `fnmadd`/`fnmsub` negate a NaN result (the ISA text: a NaN result is not negated). The NaN rules are the architecture's; whether the console behaves so on hardware is not checked here (no hardware).

`mtfsfi` and `mtfsb0`/`mtfsb1` are not used: the recompiler throws "Unimplemented PPC instruction: mtfsfi" (`mtfsf` works). A finding too.
