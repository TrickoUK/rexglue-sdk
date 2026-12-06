# Zen 3 baseline: why -march=znver3 showed no gain, and what does

Date: 2026-12-06. Branch `zen3` (SDK worktree `rexglue-sdk-zen3`), game branches `zen3-locals`
(worktrees `blur-zen3-locals`, `splitsecond-zen3-locals`). Machine: Ryzen 9 6900HX (Zen 3+),
clang 20.1.2, 16 threads.

## Summary

1. **znver3 does change the generated code**, by about 6% fewer instructions in the hot recompiled
   functions: 80% of byte swaps become `movbe`, VEX 3-operand forms remove vector register moves,
   and guest fused ops (`fmadd`, `vmaddfp`) become `vfmadd` instead of a libm `fma` call or the
   SSE4.1 double-precision path. It is bit-exact (same context state after every replayed hot
   function, see below).
2. **The 12-05 A/B could not see it.** Blur uncapped is render-thread bound (render busy 15–15.5 ms
   of a 15.1 ms frame), so the game thread's speed does not set the frame rate. In Split/Second the
   recompiled code is about 19% of the main thread (perf, 12-05/06), so a 6% faster guest code is
   about 1% of the main thread, 0.3 fps: below the 1 fps spread of the fps runs.
3. **The hot code is dominated by `PPCContext` traffic, not by instruction choice.** 37% of the
   instructions in the hot functions load or store a `ctx` field; byte swaps are 5%, guest memory
   accesses 10–12%, calls about 1% of instructions but each one an indirect call through the GOT.
   No `-march` changes this.
4. **Two configuration changes do pay off, and both already exist in the SDK:**
   - the **small code model** instead of `-mcmodel=large` (cmake, this branch): calls become direct,
     `movabs`/GOT loads go away. −3.4% instructions, −4.2% code bytes, 93% fewer indirect calls;
   - **guest registers in C++ locals** (the codegen's `*_as_local` manifest flags, off in both
     games): −57% `ctx` loads and stores, −21% instructions, −27% code bytes, and the save/restore
     helper calls disappear.
   Together with znver3: **−28% instructions and −31% code bytes** in the hot functions.
5. Recommendation: make `znver3` + small code model the SDK default (branch `zen3`), and turn on the
   `*_as_local` flags per title after a correctness run. Measure with game-thread cycles per frame
   (perf stat), not fps.

## 1. What the generated code looks like

The recompiler (`src/codegen/builder/*.cpp`) writes one C++ function per guest function:

- every guest register is a field of `PPCContext& __restrict ctx` (`ctx.r31.u64 = ...`); with the
  default flags nothing is kept in locals, so each write is a store and each read a load (Clang
  forwards within a block, but must write everything back before every call and return);
- CR compares write four bytes (`lt`, `gt`, `eq`, `so`) to `ctx.crN` with `setcc` to memory;
- guest memory accesses are `volatile` loads and stores at `base + ea` with `__builtin_bswap*`
  (`REX_LOAD_U32` etc. in the generated `*_pch.h`); vector loads and stores use `pshufb` with a
  constant mask (`kVectorMaskL`), via simde intrinsics;
- vector ops are simde intrinsics on `ctx.vN` (load, op, store per guest instruction);
- calls are direct C++ calls `sub_X(ctx, base)` to weak aliases (hooks can override them), so they
  are never inlined; prologues call the guest's own `__savegprlr_N`/`__restgprlr_N` millicode;
- scalar fused ops are `std::fma`; `vmaddfp` uses `fpu.h` `MultiplyAdd`, which has an `__FMA__`
  path (bit-exact, with a fallback for NaN and smallest-normal lanes) and an SSE4.1 path that
  computes in double.

### Instruction classes in the hot functions

The 80 hottest recompiled functions (top 40 of each game by game-thread cycles in the 12-05/06
perf profiles `blur-perf2`, `ss-perf2`; they hold about 40% of the recompiled-code samples, the rest
is a flat tail of 1,500+ functions). Each source file was compiled exactly like the Release build
(`-O3`, same defines, no PCH), disassembled with `llvm-objdump`, and every count weighted by the
function's perf share. Means per function:

| variant | insn | bytes | ctx mem | guest mem | host stack | bswap | movbe | indirect calls | movabs | setcc→mem |
|---|---|---|---|---|---|---|---|---|---|---|
| `-msse4.1` (today) | 702 | 3387 | 263 | 70* | 26 | 37 | 0 | 8.5 | 12.8 | 24 |
| `-msse4.1 -mtune=znver3` | 707 | 3416 | 264 | 72* | 27 | 37 | 0 | 8.5 | 12.9 | 24 |
| `-mavx2 -mbmi -mbmi2 -mmovbe -mfma` (no tune) | 656 | 3366 | 261 | 70* | 24 | 7 | 31 | 8.0 | 13.2 | 24 |
| `-march=x86-64-v3` | 657 | 3371 | 261 | 70* | 24 | 7 | 31 | 8.0 | 13.2 | 24 |
| `-march=znver3` | 661 | 3394 | 262 | 73* | 25 | 7 | 31 | 8.0 | 13.2 | 24 |
| `-march=znver3`, default fp-contract | 661 | 3394 | (identical code) | | | | | | | |
| `-msse4.1`, small model | 679 | 3245 | 263 | 70 | 19 | 37 | 0 | 0.6 | 1.0 | 24 |
| `-march=znver3`, small (or medium) model | 638 | 3245 | 263 | 73 | 19 | 7 | 31 | 0.6 | 1.0 | 24 |
| locals, `-msse4.1`, large | 557 | 2465 | 112 | 68* | 71 | 33 | 0 | 7.4 | 12.5 | 0.1 |
| **locals, `-march=znver3`, small** | **506** | **2346** | **121** | 74 | 51 | 5 | 30 | 0.6 | 1.4 | 0.1 |

\* the large-model rows count about 12 GOT accesses (`call *(%r12,%rax)`) as base+index memory
operands; the small-model rows show the real guest access count.

Reading the table:

- `ctx` memory operands are 37% of all instructions today, the largest class by far. Guest memory
  is about 10%, byte swaps 5%, vector instructions 19% (half of them loads/stores to `ctx`).
- znver3 removes 42 instructions per function: 30 `bswap` folded into `movbe` (Clang does this even
  for the `volatile` accesses), about 5 vector register moves (VEX 3-operand forms), and the libm
  `fma` calls (715 call sites in these 76 files at `-msse4.1`, none at znver3). Bytes do not shrink
  (VEX prefixes are longer). `-mtune=znver3` alone changes nothing useful; `-march=x86-64-v3` and the
  bare ISA flags give the same code as znver3 within 1%.
- BMI is nearly unused (0.3 per function: the code has few variable shifts and no bit-field
  extracts that Clang maps to BEXTR/PDEP); AVX2 256-bit is never used (guest vectors are 128-bit,
  and widening across two guest ops is not something a compiler does). FMA contraction is
  irrelevant to the generated code: `-ffp-contract=off` and the default give byte-identical
  objects, because the recompiler writes `fmul` and `fadd` as separate statements. It still matters
  for SDK and rexrender code, so the flag stays.
- The large code model costs 12.8 `movabs` and 8 indirect calls per function, plus a register
  pinned to the GOT base (more spills: host stack 26 → 19 with the small model).
- Registers in locals remove 57% of the `ctx` traffic and all `setcc`-to-memory, at the price of
  more host spills (26 → 51–71; spills are store-forwarded, cheaper than `ctx` traffic, which has
  to be written back anyway at calls).

Per function (sse41/large vs znver3/small), the reduction is 6–20% for almost all functions; two
small ones grow (vector code where Clang chose a different shuffle). Full list:
`zen3/perfunc.txt` in the session scratchpad.

## 2. Is it a flag problem?

Partly. The flags were right for what they do, but they act on the 5% of instructions that are
byte swaps and the vector moves. The flags that matter more:

- **`-mcmodel=large`**: set since the first commit, with the comment "for linking with large
  recompiled executables (35MB+)". The small model reaches 2 GB; Blur is 58 MB (`rexguest` 42 MB),
  Split/Second smaller. Nothing in the SDK, rexrender or the games depends on `.ltext`/`.ldata`
  sections or fixed addresses. Blur and Split/Second build and link with `-mcmodel=small` (lld,
  without `--no-relax`). Gain: −3.4% instructions, −4.2% bytes, direct calls.
- **`-O` level**: Release is `-O3` for the generated code (CMake default), fine. RelWithDebInfo is
  `-O2`.
- **LTO**: no help for guest code: every guest function is a weak alias (hooks override them), so no
  cross-TU inlining is possible; LTO would only cost link time.
- **`-fno-plt`**: irrelevant in the executable once the small model makes calls direct; calls into
  the SDK `.so` files go through the PLT either way.
- **Alignment**: functions are 16-byte aligned (Clang default). Hot-loop alignment is not the issue:
  the hot code is a flat tail of 1,500+ functions with few loops. The footprint is: the 80 hottest
  functions average 3.4 KB each, and `rexguest` is 42 MB, so the instruction cache and op cache
  matter more than instruction choice. That is why code-size reductions (locals −27%, small model
  −4%) are worth more than the 6% instruction-count gain of znver3, which leaves bytes unchanged.
- The SDK itself compiles with `-ffp-model=strict` (strict FP exceptions, no contraction); that
  slows SDK float code (not the generated code, not rexrender). Not changed here.

## 3. Is it noise? A measurement that resolves 2–3%

fps cannot resolve this: Blur is render-thread bound, and in Split/Second the recompiled code is
about a fifth of the main thread. Measure the game thread directly:

- **perf stat on the game thread only** (`perf stat -t <tid>`, user space), 20 s after the
  harness "measure start" of `race-30s-driving`, uncapped. Compare **game-thread cycles per frame**
  (cycles ÷ (fps × 20 s)), and instructions per frame. Instructions per frame is nearly
  deterministic for a fixed route, so it shows a 2% change with 2–3 runs per variant; cycles per
  frame has run-to-run noise of about 1–2% (to be confirmed by the runs).
- **perf record** (optional second pass) gives the share of game-thread cycles in `sub_*`: the
  part the code changes can affect.
- **Replay microbenchmark** (this investigation, `zen3/bench/` in the scratchpad): links the 76 hot
  object files of each variant with stubs for every callee outside the set, gives them a 4 GiB
  zero-filled guest memory and a zeroed context, and times each hot function from that state
  (pinned core, interleaved variants, 5 rounds). It runs real generated code (prologues, millicode,
  first blocks, early exits on null pointers), not the real data paths, so it measures the fixed
  per-call cost well and the loop bodies not at all. It also hashes the full context after the first
  call of each function: every flag variant gives the same hash for every function, a bit-exactness
  check of the flag changes on the hot code.

Results of the replay benchmark: see section 6.

## 4. What is Zen 3 specific that would help

- **movbe**: already emitted by Clang at znver3 for the `volatile` loads and stores (80% of swaps).
  Nothing to do in the recompiler.
- **pshufb vector byte swaps**: already used at SSE4.1 (SSSE3); no change.
- **FMA in guest vector ops**: `fpu.h` already has a bit-exact `__FMA__` path for `vmaddfp`
  (tested by `tests/unit/ppc/multiply_add_test.cpp` against hardware cases) and the scalar `fmadd`
  family uses `std::fma`, which is a libm call at SSE4.1 and `vfmadd` at znver3. FMA is never used for
  separate guest `fmul`+`fadd` (`-ffp-contract=off`, and now a test, `cpu_flags_no_contraction`).
- **AVX2 widening of vmx128**: not worth it. Guest vector code is one 128-bit op per instruction,
  each loaded from and stored to `ctx`; pairing two guest ops into a 256-bit op needs a
  vectorizing recompiler pass, and the context traffic dominates anyway.
- **Keeping guest registers in host registers across basic blocks**: this is exactly what the
  existing `*_as_local` codegen flags do, within a function (Clang then allocates the locals to
  host registers across blocks). They are documented
  (`docs/site/pages/codegen/codegen-pipeline.md#registers-in-locals`), handle `setjmp`/`longjmp`
  (locals are flushed to `ctx` around `ppc_setjmp`), mid-asm hooks (passed by reference) and
  millicode, and report the functions that read a caller's non-volatile registers. Neither game
  enables them. Keeping registers in host registers across calls would need a new calling
  convention (arguments in C++ parameters), a large recompiler change that is not needed first.
- **SDK hot paths at znver3**: the SDK libraries, rexrender and the game code all take the same
  `rexglue_cpu_flags`, so with this branch they are all znver3. The 12-05 A/B had the SDK at znver3
  in both variants. The game-thread hot spots outside the guest code (rexrender `ReadRange`,
  `memcmp`/`memmove` from glibc, which already dispatch to AVX2) gain little from `-march`.

## 5. Changes

### SDK, branch `zen3` (cmake only, no codegen change)

- `REXGLUE_X86_MARCH` default `znver3` (empty restores `-msse4.1`); `-ffp-contract=off` kept.
- New `REXGLUE_CODE_MODEL` (`small` | `medium` | `large`, default `small`) replaces the hard-wired
  `-mcmodel=large`; `large` restores the old model and its `--no-relax` link option. All models
  link with lld.
- Tests (`tests/CMakeLists.txt`): `cpu_flags_default`, `cpu_flags_sse41_kill_switch`,
  `cpu_flags_large_kill_switch`, `cpu_flags_rejects_unknown_model` check the flags;
  `cpu_flags_no_contraction` compiles `a * b + c` with this build's flags and fails on any
  `fmadd` (it fails without `-ffp-contract=off`); `cpu_flags_guest_fma_inline` checks that
  `std::fma` is the `vfmadd` instruction, not a libm call.

### Games, branch `zen3-locals` (manifest only)

`ctr_as_local`, `xer_as_local`, `reserved_as_local`, `cr_as_local`, `non_argument_as_local`,
`non_volatile_as_local` on every binary, and `share_registers = true` for the functions codegen
reports as reading non-volatile registers their caller set (Blur 14, all vector helpers reading
v123–v127; Split/Second 16, in splitsecond1.dll). Kill switch: set the flags to false and rerun
codegen. No game source reads `ctx.r0`, `r11`, `r12`, `r14`–`r31`, CR, CTR, XER or the
non-argument vector registers (grep of `blur/src`, `splitsecond/src`, `rexrender`), so hooks are not
affected; native D3D hooks read only argument registers, which stay in `ctx`.

These flags change the generated code, so they need a correctness check in the game (a tour of each
game, and the user's eye) before they become the default.

## 6. Results and expectations

(filled in below)
