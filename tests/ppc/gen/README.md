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
the rule: a failure is a recompiler finding first.

Findings of the first run (2026-12-18) and what became of them:

- Fixed in the recompiler (2026-12-18, branch `ppc-gaps`): the OE forms (`addo`, `subfco`, `nego`, `mullwo`, `mulldo`,
  `divwo` ... threw "Unimplemented PPC instruction"; they now set XER[OV] and XER[SO]); `mtfsfi`, `mtfsb0`, `mtfsb1`
  (unimplemented; now write RN); VMX float arithmetic (`vaddfp`, `vmaddfp`, `vcfsx` ...) followed the host rounding mode
  `mtfsf` set from the scalar FPSCR RN field, while VMX rounds to nearest by the AltiVec rule (documented for AltiVec (AltiVec PEM, Motorola/Freescale), Xenia does the same (fixed VMX MXCSR); unverified on Xenon VMX128; verify with a console run of `rand_vmx_under_rn.s`, as for the NaN rules). Fixed behind the codegen key
  `vmx_round_nearest`, on by default since 2026-12-18 (an on/off A/B on a game that sets RN showed no visible or
  behaviour difference and no measurable cost); a title can opt out with `vmx_round_nearest = false`, and the runtime
  logs at exit how often a game set a non-nearest RN. The asm suite runs twice: `ppc.*` with the default codegen (what
  games ship, key on; every case runs) and `ppc_off.*` recompiled with the opt-out (`recompile-tests
  --vmx-round-nearest=false`). The 56 `rand_vmx_under_rn.s` cases that differ under the opt-out are `requires
  vmx_round_nearest case` entries in `known_gaps.txt` (`expect-requires 56`): they stay in the file with `#_ REQUIRES
  vmx_round_nearest`, so the default set runs them and the `ppc_off` set leaves them out (two hand-written cases in
  `instr_fpscr_rn.s` carry the same line). Also `mtfsf` with a partial field mask applied the
  fields in reverse order (FM 0x01, field 7 with RN, was taken as field 0): `instr_fpscr_rn.s`.
- The model was wrong, not the recompiler: record forms set CR0 from the low 32 bits and the carry forms set XER.CA from
  the carry out of bit 32 because titles run in 32-bit mode (MSR[SF] = 0); the model first assumed 64-bit mode. The
  evidence is in the `ppc_model.py` header (the titles' own code tests CR0's sign after 32-bit record forms whose 64-bit
  result is never negative). OV of the add, subtract and negate OE forms follows the low 32 bits too.
- Needing a console source, like the NaN rules below: VMX rounding to nearest under a scalar RN (the cases run with
  `vmx_round_nearest` on, the default, and pass, but the rule is the AltiVec PEM's, not a Xenon result).
- Left out, NaN rules (the rules are the architecture text's; no source we hold states them for Xenon, so they stay
  "unverified" and the recompiler is unchanged): an invalid operation gives the host's negative default NaN (Book I 4.5.1: positive
  `0x7FF8...` / `0x7FC00000`); `fnmadd`/`fnmsub` negate a NaN result (Book I 4.6.6 text: not negated). Xenia's
  `src/xenia/cpu/ppc/testing/instr__gen_*.s` (commit 54582cc, 2019, "Generated tests from Rick") agree with the model on
  these, and on the NaN rule of `vmaxfp`/`vminfp` that the exact form (`[vector_math]`) follows and the cases check; the repository does not say they were recorded on a console. Priority between two NaN operands (SNaN before
  QNaN, A before B before C) is not settled by any source we hold, so the generator emits at most one NaN operand per
  case and no test depends on it. The same goes for the VSCR NJ flush of VMX ops other than the ones
  `seq_vmx_nj_flush.s` pins: not generated as an assertion beyond that rule's analogy, marked unverified in
  `ppc_model.py`.

## Keeping the list honest

- Cases are keyed by a hash of their content, not by their position, so a generator change that leaves a case alone keeps
  its entry. `expect <n>` records how many cases are left out. `gen_random_instr.py --check` (ctest
  `ppc.random_tests_current`) fails on an entry that matches no case, on a count that differs from `expect`, and on a
  `.s` file that differs from the generator's output. `--keys` lists every case with its key.
- To see whether a recompiler fix landed: `ppc.random_gaps_emit` (or `gen_random_instr.py --emit-gaps <dir>`) writes the
  left-out cases as `rand_gaps_*.s`; copy them into `tests/ppc/asm/` (git-ignored there), re-configure, run
  `ppc_tests 'rand_gaps_*'`: the ones that pass can have their entry removed.
- `mnemonic` entries drop every case with that mnemonic (none are listed now).
