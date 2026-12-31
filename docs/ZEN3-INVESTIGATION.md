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
   Together with znver3: **−28% instructions and −31% code bytes** in the hot functions (static),
   **−24 to −27% cycles** in a replay benchmark of the hot functions, against −0 to −3.5% for
   znver3 alone.
5. Recommendation: make `znver3` + small code model the SDK default (branch `zen3`), and turn on the
   `*_as_local` flags per title after a correctness run. Measure with game-thread cycles per frame
   (perf stat), not fps. Expected: Split/Second about +4–5% fps from the locals (main-thread bound);
   Blur about 10% less game-thread time, no fps change (render-thread bound).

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
  extracts that Clang maps to BEXTR/PDEP); AVX2 256-bit was never used (guest vectors are 128-bit,
  and widening across two guest ops is not something a compiler does; only the
  optional exact dot products, `DotProductWide` in `fpu.h`, use it now). FMA contraction is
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
codegen.

**Hooks and detours (audited 2026-12-06).** Every hook and detour reads only registers that stay in
`ctx`. rexrender's hook dispatch (`hooks/hook_dispatch.cpp`, `module_router.cpp`, `module_shim.h`)
reads `r3`–`r10` as arguments and `r1` for the stack. Handlers see `call.ctx` and read only `r1`,
`r3` and `lr`. `xdk/swap_kickoff.h` snapshots and restores the whole `ctx` around the guest call it
makes. `debug/stall_watchdog` reads `lr`. `blur/src` and `splitsecond/src` read no registers other
than these. The SDK kernel touches `f0`–`f31` only in `KeSave/RestoreFloatingPointState`, which is
harmless because non-volatile locals are preserved by each function. Blur's three mid-asm hooks
(`r11`, `r5`) get the local by reference. Split/Second has none.

**Localized register flow (codegen check, 2026-12-06).** Codegen's old live-in report covers only
non-volatile registers read on entry, and it drops any register the function also writes. Two
further cases break under the flags:

- a function reads `r0`, `r11`, `r12` or `f0` that its caller set;
- a caller reads a register after a call that changed it.

Codegen now warns about both ("localized register flow"; unit tests in
`non_volatile_live_in_test.cpp`). After the decoder false positives were fixed (VMX128 and cache ops
with RA 0, `twi 31`, `subfe rX,rY,rY`), the findings are:

- Blur: the stack probe `0x82954F04` reads `r12`, the frame size its caller set. With a zeroed `r12`
  it probes no pages, which is harmless here but wrong. It now has `share_registers`.
- Split/Second: the same probe in splitsecond1 (`0x888BDCA4`) and skipper (`0x981253A4`), also given
  `share_registers`. Skipper has 17 one-instruction entry points (`stb r0,…`) reached only by
  indirect calls. `r0` is caller garbage there in either build.
- Both games: one exception-unwind path restores `r14`–`r31` from a CONTEXT record (Blur
  `0x8296FABC` via `0x8296B728`; Split/Second `0x88DB628C` via `0x88DB5710`). It runs only when an
  exception is unwound, which recompiled code does not support anyway.
- CR, CTR and XER: no function reads them before writing them, apart from the setjmp body, which
  codegen replaces.

**Race-load crashes (2026-12-06): likely cause found and fixed (codegen 92eb1994), not yet
confirmed by a run.**
- *Bisect.* `blur-zen3-small` has the same compiler flags without locals and runs the race. The locals
  builds of both games crash at race load:
  - Blur: a null pool pointer read in `sub_822AA048`;
  - Split/Second: a read of guest 0 in `sub_8823A240`.
- *Pitfall.* The `+0x…` offsets in crash reports were file offsets. Add 0x1000 for the virtual
  address before running `addr2line` on reports from builds before branch `invalid-call-diag`, which
  prints the virtual address offset.
- *Mechanism.* Split/Second faults in a register-sharing function (`sub_8823A240`, called from the
  sharing functions `sub_8823E0C8` and `sub_88217E78`). Right after an indirect call it reads
  `ctx.r31`, which is 0.
  - A function with locals copies its non-volatile locals into ctx before calling a register-sharing
    function (or setjmp), and back afterwards.
  - It left its own values in ctx, and with `non_volatile_as_local` no function saves non-volatiles in
    a frame. So the nearest caller that keeps its registers in ctx got its r14–r31, f14–f31,
    v14–v31/v64–v127 and cr2–cr4 back changed, often as zero.
- *Fix.* The copy into ctx now keeps the old value in `saved_<reg>`, and the copy back restores it
  (unit tests in `funclet_sync_test.cpp`).
- *Checked.* No other ctx write of a localized non-volatile occurs in a function with locals, in any
  module of either game.

These flags change the generated code, so they need a correctness check in the game (a tour of each
game, and the user's eye) before they become the default.

## 6. Results and expectations

### Binary size

| | base (sse4.1, large) | znver3, large | znver3, small | znver3, small, locals |
|---|---|---|---|---|
| Blur executable | 57.7 MB | 57.7 MB | 51.4 MB | 40.8 MB |
| Split/Second `libsplitsecond_SPLITSECOND1.so` | 67 MB | 67 MB | 60 MB | 48 MB |

### Replay benchmark

Self-counted user cycles and instructions of the benchmark thread (`perf_event_open` in the
driver, so CPU frequency and other processes do not enter), per call with the empty-loop cost
subtracted, share-weighted over the hot functions, median of 5 interleaved rounds on a pinned core
(06:52–06:57, load 0.8 at start). Functions taking more than 5,000 cycles per call (long loops on
zero data) are left out. Relative to `-msse4.1`, large model:

| variant | Blur cycles | Blur insn | Split/Second cycles | Split/Second insn |
|---|---|---|---|---|
| `-msse4.1 -mtune=znver3` | −0.9% | +0.2% | +1.4% | −0.2% |
| `-mavx2 -mbmi -mbmi2 -mmovbe -mfma` | +0.6% | −7.4% | −0.3% | −10.3% |
| `-march=x86-64-v3` | −3.0% | −7.0% | −0.7% | −10.3% |
| `-march=znver3` | −3.5% | −7.1% | −0.1% | −10.5% |
| `-msse4.1`, small model | −2.8% | −6.4% | −1.9% | −5.1% |
| `-march=znver3`, medium model | −5.3% | −13.5% | −1.8% | −15.6% |
| `-march=znver3`, small model | −4.8% | −13.5% | −1.4% | −15.6% |
| locals, `-msse4.1`, large | −24.4% | −42.0% | −11.7% | −16.9% |
| locals, `-msse4.1`, small | −30.3% | −45.8% | −14.7% | −20.7% |
| **locals, `-march=znver3`, small** | **−26.5%** | **−48.6%** | **−24.0%** | **−29.4%** |

Round-to-round spread of the cycle sums is 1–5% with an occasional outlier round (the per-round
columns are in `zen3/bench/analyze2.py` output); instruction counts are exact. So the flag-only
variants (−0 to −5% cycles) are at the edge of what this benchmark resolves, and the locals
variants (−24 to −30%) are far outside it.

What it shows: the instructions znver3 removes are cheap ones (a `bswap` next to a load, a register
move): −7 to −10% instructions become −0 to −3.5% cycles. The code is latency and memory bound
(context loads and stores, pointer chasing), so the instruction count is the wrong yardstick for
`-march`. Taking the context traffic out is what moves cycles.

Limits: the replay runs each function from a zeroed state, so it follows prologues, millicode
calls and early exits, not the data-dependent paths of a race. It overstates the gain from removing
the save/restore millicode calls (a larger share of a short path) and understates i-cache effects
(76 objects, a tiny footprint against the game's 42 MB of guest code). Bit-exactness: the context
hash after the first call is identical across all flag variants for all 70 functions that run
(and across the two locals variants).

### Expected effect on a full run

The guest code is about 40% of Blur's game-thread cycles and about 19% of Split/Second's main
thread (12-05/06 profiles). A cycle reduction of X% in the guest code gives about 0.4·X% on Blur's
game thread and 0.19·X% on Split/Second's main thread.

| change | guest code cycles (replay) | Blur game thread | Split/Second main thread / fps |
|---|---|---|---|
| znver3 only (the 12-05 A/B) | −0 to −3.5% | about −1% | about 0%: invisible, as measured |
| znver3 + small model | −1.5 to −5% | about −1 to −2% | about −0.3 to −1% |
| + registers in locals | −24 to −27% | about −10% | about −4.5%, so about +4–5% fps where the main thread is the limit (32.4 → about 34 fps) |

The small model also applies to the SDK and rexrender (two thirds of Blur's game thread), which the
replay does not cover; expect a little more there, not less. Blur's fps does not move at 60 (cap) or
uncapped (render-thread bound); its gain is game-thread headroom, visible in perf stat. These are
expectations from the replay and the profile shares, not measurements of a run.

### A/B builds and commands

Built from the same commits (SDK `zen3` worktree, blur 3bf665b, splitsecond 0e04b78, rexrender main),
diagnostics rexrender (as the 12-05 A/B):

| variant | flags | Blur binary | Split/Second binary |
|---|---|---|---|
| base | `-msse4.1`, large model (today's main) | `blur-zen3-base/out/build/linux-amd64/Release/blur` | `splitsecond-zen3-base/out/build/linux-amd64/Release/splitsecond` |
| znver3 | `-march=znver3`, large model | `blur-zen3-znver3/...` | `splitsecond-zen3-znver3/...` |
| small | `-march=znver3`, small model (branch `zen3` default) | `blur-zen3-small/...` | `splitsecond-zen3-small/...` |
| locals | small + `*_as_local` (branch `zen3-locals`) | `blur-zen3-locals/...` | `splitsecond-zen3-locals/...` |

(all under `/var/home/bazzite/Projects/xbox360/`; SDK installs in
`rexglue-sdk-zen3/out/install/zen3-{base,znver3,small}`.)

Commands (scratchpad `zen3/`, on a quiet machine; each run waits for load < 1.5 and no game):

```
Z=/tmp/claude-1000/s/307431749060/scratchpad/zen3
$Z/perfab-all.sh "blur splitsecond" "base znver3 small locals" 3      # 24 interleaved runs
MODE=record $Z/perfab-all.sh "blur splitsecond" "base locals" 1      # guest-code share, optional
cat $Z/ab/summary.txt
```

One run: `$Z/perfab.sh <blur|splitsecond> <base|znver3|small|locals|main> <n> [record]`. It runs
`race-30s-driving` uncapped (Blur with run-ahead 1), attaches
`perf stat -t <game thread> -e cycles:u,instructions:u,branch-misses:u,ic_tag_hit_miss.instruction_cache_miss:u,ic_fetch_stall.ic_stall_any:u -- sleep 20`
at "measure start", and prints fps, the rexrender timing line, and game-thread cycles and
instructions per frame, IPC, branch misses and i-cache misses per 1000 instructions.

**Compare game-thread Mcyc per frame** (the work the game thread does for one frame; lower is
better), using the mean of 3 runs per variant. Instructions per frame is a cross-check that the
runs did the same work. fps only for Split/Second, where the main thread is the limit.

The locals builds change the generated code: watch both games (the user) before relying on them.
