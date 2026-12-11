# Recompiled code: CPU performance options

Options that make the generated guest code cheaper on the host CPU. Most of them trade a Xenon detail for speed, so they are off by default and are turned on per title, after checking the title in play.

Instruction counts below are static counts of one FP-heavy translation unit of Perfect Dark Zero (`recomp.26.cpp`, clang `-O3 -march=x86-64-v2`), not frame times. Check a title with a profile before and after.

## Single-precision operands outside the single range

Xenon's single-precision arithmetic treats a finite nonzero double operand outside the single range specially: below 2^-149 (every double denormal included) or from 2^128 up, `fadds`, `fsubs`, `fmuls` and the single multiply-adds answer with the default QNaN, while `fdivs` and `fsqrts` keep the double result without rounding it to single. Operands from 2^-149 to just under 2^128 round as usual. Generated code checks every such instruction for it (`rex::ppc::fp_single_out_of_range_operand`). The key keeps its old name from when only denormal operands were checked.

| Manifest key | Default | Effect |
|---|---|---|
| `single_denormal_operand_quirk` | `true` | `false` drops the check: the instruction rounds its result to single as for any other operand. The title regenerates. |

- The denormal-only check cost about 18 instructions per instruction in the static count (1,232 checks in the unit: 299,401 instructions with the check, 276,836 without, -7.5 %); its hot path was 9 instructions for two operands and 17 for three (x86-64-v2). The range check (patch 0881) needs a second compare per operand: in a microbenchmark (clang `-O3 -march=x86-64-v2`, independent `fmuls` / `fmadds`, operands from -1000 to 1000) an instruction whose operands are all tested costs 24-45 % more throughput than with the denormal-only test (up to +77 % in single runs), latency about the same.
- Operands known to be inside the single range are not tested (xenia-edge `bb8bd54d1`): the code generator follows, from each label on, which FPRs were last set by `lfs`, `lfsx`, `lfsu`, `lfsux`, `frsp`, a single-precision add, subtract, multiply or multiply-add, `fdivs` / `fsqrts` of known operands, or `fmr`, `fneg`, `fabs`, `fnabs` of one; a call, a mid-asm hook, a label or any other write forgets it. Those operands go last in `fp_single_out_of_range_operand<N>(...)` (only the first N tested, every one still checked for the NaNs and infinities that take precedence), and with all known there is no test: in the same microbenchmark `fmuls` of two known operands is 46 % faster than with the denormal-only test, `fmadds` with one unknown operand of three about the same. How many checks go away depends on the title: count `fp_single_out_of_range_operand(` and `fp_single_out_of_range_operand<` in the generated sources, and compare frame times.
- Doubles outside the single range reach single-precision instructions rarely: a value computed in double precision and passed on without `frsp`. A title that never does this behaves the same either way. One that does gets an ordinary rounded result where the console gives a NaN, so check for picture or physics changes.
- Independent of the key: a NaN result keeps its whole double payload (`rex::ppc::fp_single_result`, `fp_single_madd_result`; only `frsp` rounds a NaN to single). The NaN test already there decides it, so this costs nothing.

## Link register as 32 bits

`PPCContext::lr` holds 32 bits, the width of a guest code address, in an 8-byte slot (the fields after it keep their offsets). Each `bl` stores its return address as one 32-bit immediate store; with a 64-bit field an address above 0x80000000 took `movabs` and `mov`. `mflr` zero-extends, `mtlr` drops the register's upper half. Always on, nothing to set: -2.1 % instructions and -3.4 % memory operands in an integer-heavy unit (`recomp.12.cpp`: 241,117 -> 236,009), no change on ARM64. Titles rebuild; regenerating is needed only for the `mtlr` form (`.u32`), older generated code still compiles.

## Instruction set of the generated code (x86-64)

CMake cache variable of the title's build (from `generated/rexglue.cmake`; a title gets it when codegen refreshes that file):

| Variable | Default | Effect |
|---|---|---|
| `REXGLUE_RECOMP_ISA` | empty | `fma`: the generated code gets AVX and FMA (`fp_fma` inline instead of a library call). `x86-64-v3`: AVX2, FMA, BMI1/2, MOVBE, LZCNT, F16C. Only the generated code: the runtime and the GPU plugins keep the baseline. |

| Unit (static count) | baseline (v2) | `fma` | `x86-64-v3` |
|---|---|---|---|
| `recomp.12.cpp` (integer) | 236,009 | 226,510 (-4.0 %) | 218,341 (-7.5 %) |
| `recomp.26.cpp` (FP) | 297,392 | 279,056 (-6.2 %) | 271,950 (-8.6 %) |

- Most of v3's extra gain over `fma` is MOVBE (a byte-swapped load or store in one instruction; still two micro-ops on large Intel cores, so the cycle gain is smaller than the count).
- Such an executable needs that CPU (x86-64-v3: Intel Haswell, AMD Excavator / Zen and later). At start it checks (`rex/host_isa.h`) and shows a message instead of stopping at the first unknown instruction. Ship it as a second build beside the baseline one, for example in a second build directory: `cmake --preset <preset> -B out/build/v3 -DREXGLUE_RECOMP_ISA=x86-64-v3`.

## Profile-guided optimization (clang)

| Variable | Default | Effect |
|---|---|---|
| `REXGLUE_RECOMP_PGO` | empty | `generate`: the generated code is instrumented, and when the game exits normally (through the menu or by closing the window; a killed process writes none) the executable writes one raw profile per module to `<title>/pgo/recomp-raw` (`REXGLUE_PGO_DIR/recomp-raw` below), merged across runs. A path to a `.profdata` file: the generated code is optimized with it (block layout, inlining, hot / cold splitting); a new profile file reconfigures and rebuilds the generated code. |

The title template's PGO presets turn this on together with the SDK's `REXGLUE_PGO` (steps in the next section): one play session profiles both, `win-amd64-pgo-merge` writes `pgo/recomp.profdata` beside the SDK's profile (the two are instrumented differently and cannot share a file), and `win-amd64-pgo-release` builds with both. By hand: configure a separate build directory with `-DREXGLUE_RECOMP_PGO=generate`, play, `llvm-profdata merge -output=recomp.profdata pgo/recomp-raw/*.profraw` (the compiler's LLVM version), then configure the release build with `-DREXGLUE_RECOMP_PGO=<path>/recomp.profdata`. `LLVM_PROFILE_FILE` overrides where every instrumented module writes, the SDK's included: leave it unset with the presets.

A profile goes stale as the generated code changes: take it after the last codegen or SDK change, right before the release build (functions changed since are optimized as without a profile; those warnings are silenced). Code no run reached is optimized as cold, for size: play every renderer, upscaler and mode players will use. The instrumented build is several times slower; it is for profiling only. The gain shows where the game waits for its guest CPU, not where it waits for the GPU.

## The SDK's own code: ThinLTO and PGO

These apply to the SDK's libraries and tools (`rexruntime`, `rexgpu-native`, `rexgpu-xenos`, `rexgpu-core`, `rexcodegen`, `rexglue`), not to the vendored third-party libraries or the title's generated code (`REXGLUE_RECOMP_PGO` above is that one). A title builds the SDK as its subdirectory, so the options reach every title through the SDK submodule. Clang's GNU driver only (the presets); off with sanitizers and fuzzers. They speed up the CPU side (the command processor's per-draw path, the kernel), not GPU time.

| Variable | Default | Effect |
|---|---|---|
| `REXGLUE_LTO` | `ON` | ThinLTO in `Release` and `RelWithDebInfo`: each SDK DLL is optimized as a whole at link (calls between its source files inline). The ThinLTO cache is `<build dir>/lto-cache`, so a relink recompiles only what changed. `OFF`: as before. |
| `REXGLUE_PGO` | `OFF` | `GENERATE`: the SDK is instrumented and each of its modules writes a raw profile to `REXGLUE_PGO_DIR/raw` when the game exits normally (through the menu or by closing the window; a killed process writes none). `USE`: the SDK is optimized with `REXGLUE_PGO_PROFILE`; a new profile file reconfigures and rebuilds the SDK. |
| `REXGLUE_PGO_DIR` | `<title>/pgo` | Raw profiles (`raw/`) and the merged one. |
| `REXGLUE_PGO_PROFILE` | `<title>/pgo/rexglue.profdata` | The merged profile `USE` reads. |
| `REXGLUE_PGO_ATOMIC_COUNTERS` | `OFF` | `ON`: the instrumented SDK and generated code (`REXGLUE_RECOMP_PGO=generate`) count with atomic increments (`-fprofile-update=atomic`). Plain increments lose counts in loops several threads run at once, so such loops look cheaper than they are; atomic ones are exact but slow the instrumented game further. For profiles read as analysis; not needed to train PGO. The generated code picks it up when codegen next writes `generated/rexglue.cmake`. |

Steps, from the title's root (the presets are in the title template's `CMakePresets.json`):

1. `cmake --preset win-amd64-pgo-instrument` and `cmake --build --preset win-amd64-pgo-instrument` (Release; the SDK instrumented without LTO, and the generated code instrumented through `REXGLUE_RECOMP_PGO=generate`).
2. Run the game from `out/build/win-amd64-pgo-instrument` and play its usual and heavy scenes for several minutes; exit normally. Several runs add up (one raw file per module, merged across runs); delete `pgo/raw` and `pgo/recomp-raw` to start over.
3. `cmake --build --preset win-amd64-pgo-merge` (llvm-profdata from the compiler's folder; `pgo/raw/*.profraw` -> `pgo/rexglue.profdata`, `pgo/recomp-raw/*.profraw` -> `pgo/recomp.profdata`).
4. `cmake --preset win-amd64-pgo-release` and `cmake --build --preset win-amd64-pgo-release` (both profiles).

The instrumented build runs the `rexglue` tool for codegen. Its profile, and that of the `rexruntime` it loads, goes to `pgo/codegen-raw`, which `pgo-merge` does not read: a codegen run is not the game's work. Each module writes its profile once at the game's exit.

What to train on. The profile decides which code is optimized for speed, so the session has to run the code players run:

- the settings the game ships with (its `settings/*.toml` defaults), not overrides left from an A/B test: a frame-rate unlock, `vsync`, a shared-memory or renderer option each switch which paths run every frame;
- after a default changes which path runs every frame, take a new profile: in the old one the new path never ran and is built as cold code;
- start from empty `pgo/raw` and `pgo/recomp-raw` (the runtime merges new runs into raw files that are already there, an older build's included).

Reading a profile. The counts are block executions, not time: a waiting loop or a background thread can top the list without costing the frame anything, and a loop several threads run at once is undercounted unless built with `REXGLUE_PGO_ATOMIC_COUNTERS`. Per-frame figures: divide by the swaps of the session (the entry count of `VdSwap_entry` in the SDK's profile, which equals the guest's own swap call count). Where the frame time goes is the thread sampler's job (Finding the hot code below), with `frame_stats_interval` lines for the frame and per-draw costs.

The profile goes stale as the SDK changes: functions changed since it was taken are optimized as without a profile (the mismatch warnings are silenced). Take a new one after larger SDK updates. Profiles of several titles can be merged into one (`llvm-profdata merge` of their raw folders) for an SDK profile shared by the titles.

## Unaligned vector stores (stvlx / stvrx)

`stvlx` and `stvrx` (and their `l` / `128` forms) write their part of the register with at most two overlapping stores (`rex::ppc::StoreVectorLeft` / `StoreVectorRight`), not a loop of up to 16 volatile byte stores. Like `stvx`, the stores are plain (not volatile). Always on; titles regenerate to get it. From upstream ReXGlue `55dd9b0b` (the store pair it also fuses into one 16-byte store is not taken: two plain stores each are close).

## Vector estimates (vrsqrtefp / vrefp / vlogefp / vexptefp)

`vrsqrtefp` and `vrefp` return the console's 12-bit table estimates (`rex/ppc/estimates.h`). When all four lanes are normal (positive for `vrsqrtefp`, biased exponent 1..252 for `vrefp`), `vec_estimate` computes them in SSE4.1 for the whole vector (`pmaddwd` interpolation); any other lane takes the scalar per-lane path. The original path was checked against the scalar code for all 2^32 inputs. Header only (titles rebuild, no regeneration).

Revised 0839 retains these table reads: scalar extraction on baseline x86, gather on AVX2 unless `REX_PPC_NO_GATHER` selects scalar extraction. Its initial byte-plane shuffle experiment was removed after the Fuse profile and static machine-code audit showed added instructions and Win64 register saves. Lookup tests cover all 32^4 index combinations, with opt-in full-input sweeps; execution of the revised C++ tests remains pending (see `memory/xenia_reports/2026-11-29-vector-hotpaths.md`).

`vlogefp` (all lanes positive normals) and `vexptefp` (all lanes below 128 in magnitude with a result of at least 2^-126) take the same kind of whole-vector path: table reads per lane, the exponent and the fixed-point input in integer SSE (a variable shift as a multiply's high half), no host floating-point flag raised. Also checked for all 2^32 inputs, on x86-64-v2 and v3.

In Fuse, whose hottest vector job kernel runs four `vrsqrtefp` and four `vrefp` per record (~330,000 records a frame), the scalar estimates were ~44 ms of CPU a frame; with this path gameplay went from ~27 to ~40-45 FPS (x86-64-v2).

### Host vector math in listed functions

| Setting | Default | Effect |
|---|---|---|
| `host_vector_math_functions` (manifest) | `[]` | Entry addresses of the functions whose vector float math may be the host's (below). Such a function reads the flag once on entry (`vhost`) and calls the helpers' `_or_host` forms with it. Every other function is generated as before, with the console's math, the flag notwithstanding. A listed address that is not a function entry is warned about. The title regenerates. |
| `vec_estimate_host` (cvar) | `true` | The switch for the listed functions; `false` gives them the console's math again (A/B runs). Applies while running. With no function listed it does nothing. The name dates from 0834, when it covered the estimates only. |

In a listed function, with the flag on:
- `vrsqrtefp` = `1 / sqrt(x)`, `vrefp` = `1 / x` (SSE `sqrtps` / `divps`); `vexptefp` and `vlogefp` stay the console's.
- `vmaddfp` / `vnmsubfp` (and `vmaddcfp128`, the `128` forms) are the fused multiply-add alone, without the check for a NaN or +-FLT_MIN result that sends the console's form to its NaN and tiny-result handling.
- `vaddfp` / `vsubfp` / `vmulfp128` keep x86's result, without the NaN fix of `vec_arith_result`.
- `vmaxfp` / `vminfp` are `maxps` / `minps`, without the console's denormal, equal-zero and NaN handling.

The arithmetic gives the console's bits except, per the AltiVec PEM (`docs/ppc/altivec_instructions.pdf`) and the upstream hardware samples:
- which NaN comes out (x86 takes the first source and its default NaN is negative; `vnmsubfp`'s negation flips a NaN's sign, the console's "QNaN result is not negated"; `maxps` / `minps` give their second operand, NaN or not, where the console gives a QNaN);
- a multiply-add whose exact result is below FLT_MIN but rounds to it: +-FLT_MIN, where the console flushes it to a zero (6 of the 367 `vmaddfp` and 7 of the 370 `vnmsubfp` hardware samples);
- `vmaxfp` / `vminfp`: a denormal operand's bits (later operations read it as a zero), and between equal zeros the second operand (the console: maximum +0, minimum -0).

For finite data the arithmetic is therefore bit-exact apart from those tiny multiply-add results and the max/min zero and denormal cases (unit test `Host forms of the vector float helpers differ only where documented`); the estimates are not. The estimates' difference:
- The console's estimates are off by up to 2^-12.3 relative, and are biased: they are above the exact value for 74 % (`vrsqrtefp`) and 79 % (`vrefp`) of inputs, by +4-5e-5 on average. `vrefp(1.0)` is 0.99988.
- The host's results are within 1 ulp; they match the console's in 0.03 % of inputs.
- Special values agree except for the NaN sign of `vrsqrtefp` of a negative number (console `0x7FC00000`, host `0xFFC00000`) and `vrefp` of 2^126.
- After a Newton step both forms agree to 1 ulp.
- Where a raw estimate reaches a compare or a float-to-integer conversion, a discrete result can change at a boundary. Example: x * `vrefp`(y) truncated at an exact integer quotient gives one less on the console.

A function belongs in the list when a profile shows its vector float math as a cost and reading it shows that its results only feed output that tolerates the difference, such as lighting or occlusion values.

Measured cost per vector (clang `-O3 -march=x86-64-v2`):
- `vrsqrtefp`: 4.5-6.9 ns for the console's estimate, 1.7-2.0 ns for the host form;
- `vrefp`: 2.6-3.8 ns, against 0.8-1.0 ns.

A byte-plane `pshufb` table lookup gives the console's bits exactly but is not faster than the lane-by-lane lookup (see above).

Fuse: list `0x82816FC8`, its per-vertex occlusion kernel (52 `vmaddfp128`, 40 `vmulfp128`, 9 `vsubfp128`, 4 `vnmsubfp128`, 4 `vmaxfp128`, 4 `vrsqrtefp128` and 4 `vrefp128` per record). It holds 97-98 % of the title's estimate time (14-16 ms a frame on the render thread in the 2026-11-28 profiles), and its 16 results per call are truncated to integers (`vctuxs`), so they change by ±1 at most. Measured 2026-12-03 (RelWithDebInfo, native 2x on an RTX 4080, heavy scenes, game thread normalised to 3000 draws): console math 25.0 ms; host estimates only 22.6 ms; host estimates and arithmetic 18.3 ms (about 40 → 54 FPS at that load). The kernel itself went from 29.4 to 21.5 to 10.0 ms of CPU a frame over its three threads (`vec_madd` 7.4 → 1.4 ms, `vec_arith_result` 2.1 → 0.01, `vec_max` 1.5 → 0.07); frames over 33 ms from 1.25 % to 0.29 % to 0.05 %. The other titles measured (Army of Two, GoldenEye, Perfect Dark, Perfect Dark Zero, Red Dead Redemption, Wet) spend 0.01-0.7 ms a frame on estimates, summed over threads, and list none.

## Vector integer instructions without a lane loop

`vsubsws`, `vpkuhus` / `vpkuhus128`, `vpkuwus` / `vpkuwus128`, `vrlw` / `vrlw128`, `vsrw` / `vsrw128` and `vsraw` / `vsraw128` used to be generated as one statement per lane (4 to 16). They are now one SSE helper each (`rex::ppc::simde_mm_subs_epi32`, `simde_mm_packus_epu16` / `_epu32`, `simde_mm_rolv_epi32`, simde's `srlv` / `srav`, native only under AVX2, as `vslw` already was), with the same results (unit tests against scalar references, PPC asm tests). Titles regenerate to get it. As before, none of them sets VSCR[SAT].

## Exact vector multiply-add, dot products and D3D field clamps

Revised 0839 retains the existing `vec_madd` / `vec_nmsub` NaN and +-FLT_MIN classifier. Its integer-only experiment was removed after Clang lowered it to a longer result-dependent comparison sequence. NaN priority and the tiny-before-rounding correction remain unchanged. Independent bit-classification checks cover the retained path.

The retained optimizations keep console arithmetic and exceptional-result paths:

- The finite `vmsum3fp128` / `vmsum4fp128` path normalizes its bounded fixed-point sum through an exact integer-to-double conversion. It still truncates the mantissa, preserves one's-complement sign handling and the special console overflow results. The reference path keeps the old integer normalization.
- `vpkd3d128` D3DCOLOR, NORMSHORT2/4 and NORMPACKED32/64 clamp their fields with integer SIMD. NaN field values, sticky VSCR[SAT], the two-field format's inactive lanes, destination masks and source/destination aliasing are preserved. FLOAT16_2/4 are unchanged.

The dot-product change and restored estimate/classifier paths require title rebuilds. The field clamps also change generated code: rebuild the SDK code generator and regenerate titles (delete `generated/default/codegen.build.stamp`), then rebuild them. No cache-format, plugin ABI or runtime-setting change. Correctness tests and qualification status are in the 0839 report; an overall FPS gain remains unqualified.

## Vector registers as locals in leaf functions

`vmx_leaf_as_local` (manifest, default `false`; see [codegen-registers.md](codegen-registers.md)): a function with no call or branch out, no trap or `sc`, no scalar floating point and no `mtvscr` keeps the vector registers it uses in C++ locals, copied from `ctx` at entry and back at every return. In Fuse 820 functions qualified and the title ran correctly, but the hot vector kernel was not faster (~95 ns per record either way): its cost is in the exact per-operation helpers, not in the register file in memory. Kept as an option to measure on other titles.

## Finding the hot code: thread sampler

A wall-clock sampler of the title's threads, built into the runtime (Windows x64). Every `thread_sampler_interval_us` it suspends each selected thread, walks its host stack and resumes it; waiting threads are sampled too, so a report shows where a thread's frame time goes, not just its CPU use. At the end it names the frames from the PDBs next to the executable (inlined frames expanded). Build with symbols (`RelWithDebInfo`).

| Setting | Default | Effect |
|---|---|---|
| `thread_sampler_delay` | `0` | Capture once this many seconds after start (0: only on request). |
| `thread_sampler_request` | `0` | Change to a new nonzero number while running to capture now. |
| `thread_sampler_seconds` | `20` | Length of a capture. |
| `thread_sampler_interval_us` | `1000` | Time between sampling rounds. |
| `thread_sampler_threads` | empty | Threads whose name contains this. Empty: guest threads (`"<name> (XXXXXXXX)"`) and the thread calling `VdSwap`; `*`: every thread. |
| `thread_sampler_dir` | empty | Report folder; empty: `logs/profile` next to the executable. |

Example: `title.exe --frame_stats_interval=5 --thread_sampler_delay=90`.

Each capture writes `sampler-<UTC time>/`:

- `report.txt`: per thread its CPU % and the % of samples blocked in a syscall (`Nt*` / `Zw*` on top); for the `VdSwap` thread and the 6 busiest threads three tables in % and ms per guest frame (frames counted at `VdSwap`), with the blocked part: *Guest self* (innermost `sub_XXXXXXXX` on the stack), *Guest inclusive* (any `sub_` on the stack), *Leaf* (any function on top).
- `stacks.folded`: folded stacks of all sampled threads, for speedscope or `flamegraph.pl`.

The sampler costs some FPS while it captures (each thread is stopped about once per interval). A title whose renderer does not call `VdSwap` calls `rex::perf::NoteGuestSwap()` from its own present hook to get per-frame numbers.
