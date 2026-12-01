# Activity 088: Tier-6 Interior-Pointer-As-Exact-Root Crashes — the IndVarSimplify (`%scevgep`) and LICM (Hoisted Field-Address GEP) Variants

## Date
2026-12-01

## Status
**Fixed and accepted as closed.** Both crash variants share one root cause (an
`addrspace(1)` *interior* / base+const address being recorded as an **exact** GC
root) and one general remedy: the post-LICM `YuhuSinkDerivedOopAddrPass`
(flag `YuhuSinkDerivedOopAddr`, default ON), which re-materializes every hoisted
`addrspace(1)` GEP at its in-loop uses *before* RS4GC runs, so no interior
pointer is ever live across a safepoint call. `IndVarSimplify` is left
**enabled** (`YuhuIndVarSimplify` default ON) precisely because the sink pass
covers the `%scevgep` value it forms. Runtime-verified on the
`macosx-aarch64-normal-server-slowdebug` image (see §8).

## Severity
**High when triggered** — a tier-6 mutator/GC-worker SIGSEGV from a moving
collector (G1) corrupting a bad root. Not a data race and not a miscompile of
program semantics: it is a GC-root *representation* defect at the
stackmap→`OopMap` boundary. Once the interior pointer enters a root set, any
collection during the loop's lifetime can crash the thread that later reloads it.

## Related activities
- [082](082_narrow_oop_encode_decode_fold_stale_oop.md) — same "stale/wrong oop
  in a root slot" family, different producer.
- [086](086_const_symbol_interior_pointer_internal_word_reloc.md) — another
  "interior pointer treated as exact" theme, on the code-cache/`__const` side
  rather than the GC-heap side.

---

## 1. Problem Summary

Under `-XX:+YuhuLoopOptimization`, tier-6 (comp-level 6) compiled Java loops
crashed with a `SIGSEGV` dereferencing a wild register that held packed raw
narrowOop / object-header words instead of a valid heap address. Two distinct
compiler passes could produce the crash, but the fault always had the same
shape: a **derived / interior pointer** (`object_start + small_const`) sitting in
a HotSpot `OopMap` slot marked `[off]=Oop`, i.e. rooted as if it were an exact
object start.

- **Variant A — IndVarSimplify.** A loop-carried canonical induction pointer
  `%scevgep = getelementptr i8, ptr addrspace(1) <base>, i64 <offset>` live
  across safepoints.
- **Variant B — LICM.** An ordinary loop-invariant field address, e.g. the
  `ArrayList` `elementData` array-length access
  `getelementptr i8, ptr addrspace(1) <decoded base>, i64 12`, hoisted from the
  loop body into the `LoopSimplify`-created `<header>.preheader`.

Both were reproduced on `java.util.ArrayList::forEach` (and Variant A additionally
on Spring `TypeMappedAnnotation::asMap`).

## 2. Shared Root Cause: Interior Pointer Rooted As Exact Oop

The mechanism is identical for both variants and has three links:

1. **A Java reference is always an object start.** An `addrspace(1)`
   `getelementptr` value is therefore never a real oop — it is an *interior* or
   *field* address (`base + const`).
2. **JDK8 `OopMap` has no derived-pointer concept.** The LLVM stackmap location
   enum (`llvm::StackMapParser::LocationKind` = `{Register, Direct, Indirect,
   Constant, ConstantIndex}`) likewise has **no** `Derived` kind. So once an
   interior address receives its own stackmap location, it is
   indistinguishable from an exact oop.
3. **The recorder roots it as exact.** `yuhuDebugInformationRecorder.cpp`
   (`generate_safepoint_and_describe_scope`, ~L565-597) handles only
   `Direct`/`Register`/`Indirect` locations and calls `oopmap->set_oop()` on each
   — there is no derived/interior branch. G1 then moves the real object, patches
   the genuine base, but leaves the interior slot pointing at
   `stale_base + const`. On reload the thread dereferences a wild address.

**When does the interior value get its own root slot?** Only when it is *live
across a safepoint call as its own SSA value*. If RS4GC can re-materialize the
derived after the call (`relocated_base + const`), it stays out of `gc-live`,
gets no location, and is safe. Both crash variants are cases where a pass made
the derived value survive across the call, forcing RS4GC
(`yuhuRewriteStatepointsForGC.cpp`, `findBasePointer`) to keep it and emit a
`gc.relocate(token, baseIdx, derivedIdx)` with `baseIdx != derivedIdx`.

> Note on `gc.relocate`: the relocate instruction is *not* a root. The root is the
> bundle entry. A derived only becomes dangerous when **itself** appears in
> `"gc-live"(...)`. A `(base, base)` identity relocate — which is what a *fixed*
> method shows — means the derived was already re-materialized away.

## 3. Variant A — IndVarSimplify `%scevgep`

`IndVarSimplifyPass` (added to the tier-6 loop group) canonicalizes induction
variables and may materialize a Java field/GEP chain as a loop-invariant interior
address `%scevgep` in the preheader. That value stays live across the many
statepoints between the preheader and its use. Confirmed with the A/B dump:
`YuhuIndVarSimplify=ON` produced 27 `%scevgep` occurrences including the faulting
`load i32, ptr addrspace(1) %scevgep.relocated`; `OFF` produced 0 and only benign
LoopSimplify/LCSSA bookkeeping.

## 4. Variant B — LICM Hoisted Field-Address GEP

This variant **reproduces with `YuhuIndVarSimplify=false` and zero `%scevgep` in
both the pre-optimizer and post-RS4GC dumps**, so the IndVarSimplify gate alone
does not close it. The derived pointer is not an SCEV induction pointer at all:

- The front end lowers `ArrayList::forEach`'s bounds check as an ordinary
  loop-invariant field address
  `getelementptr i8, ptr addrspace(1) <decoded base>, i64 12` **inside the loop
  body**.
- `LICMPass` (runs unconditionally in the tier-6 group) hoists that
  pure-speculatable GEP into the `<header>.preheader`, while the dependent
  `load i32` stays in the body because the in-loop `invokeinterface` may write
  memory.
- The hoisted pointer value now straddles the `invokeinterface Consumer.accept`
  (bci 47). RS4GC keeps it live via `gc.relocate`, and the recorder roots the
  raw `base + 0xc` word as an exact oop.

Verified offline: replaying `-passes='function(loop-mssa(loop-rotate,licm))'` on
the pre-optimizer dump moves the `gep(base, 12)` into the preheader and leaves the
load in the body; `%scevgep` count is 0 in both dumps. The machine fault was the
`blr` whose `OopMap` at `off=448` claims `[64]=Oop` holding `elementData + 0xc`.

Without the hoist, the same GEP is recomputed per iteration, is dead when
`accept()` executes, never enters the root set, and only the proper exact array
base survives — which is why the crash is **hoist-dependent**, not
lowering-dependent.

## 5. Why One Crash Has Two Triggers

Both passes do the same *kind* of transformation to the IR: turn a value that was
dead across the loop's calls into one that spans them.

| | Variant A | Variant B |
|---|---|---|
| Producing pass | IndVarSimplify | LICM |
| Interior value | `%scevgep` induction pointer | plain field-address GEP (`+12` arraylength) |
| `%scevgep` present | yes | **no** |
| Closed by IVS gate alone | yes | **no** |
| Closed by sink pass | yes | yes |

This is why disabling `IndVarSimplify` "fixed" Variant A but a reviewer still hit
crashes: Variant B is invisible to that lever. The general fix must act on
"hoisted/formed `addrspace(1)` GEP that is live across a call," regardless of
which pass created it.

## 6. The Fix

**General remedy — `YuhuSinkDerivedOopAddrPass` (default ON).** A post-LICM loop
pass in `yuhuLICMSink.{hpp,cpp}`, wired immediately after `LICMPass` and before
RS4GC. Its mechanism is **re-materialization-at-uses** (clone the derived sub-DAG
before each in-loop *non-phi* use), not "move-to-header". This returns the
interior address to being call-dead, so RS4GC never has to keep it in `gc-live`
and it never receives a rooted location. It covers both Variant A's `%scevgep`
and Variant B's hoisted field GEP, which is why `IndVarSimplify` could be safely
re-enabled on top of it.

**Supporting lever — `YuhuIndVarSimplify` (default ON).** Kept on because the sink
pass absorbs the `%scevgep` it forms. Retained as a flag only to A/B against the
pre-fix pipeline.

**Known coverage gap (documented, not fixed).** The sink pass iterates only GEPs
located in the preheader and requires all users to be in-loop non-phi
instructions; a phi-carried GEP or an `!is_base_value` interior *local* (formed by
RS4GC `findBasePointer` conflict resolution around plain JVM-local phis) is not a
textual GEP and is out of scope. The authoritative relocate-based detector flagged
**48 methods** with a derived operand live across an `OopMap`-type call — an IR-level
*upper bound*. The truly general remedy is the recorder boundary (never
`set_oop` a relocate-derived location, root only the base), optionally paired with
backend recompute or derived-aware `OopMap` patching. See §10.

## 7. Pass Ordering (verified from `yuhuIRTransformer.cpp`)

```
if (YuhuLoopOptimization) {                 // product flag, default OFF
  LoopPassManager LPM;
  LPM.addPass(LoopRotatePass());            // needs preheader for LICM
  if (YuhuIndVarSimplify)                   // default ON; %scevgep producer
    LPM.addPass(IndVarSimplifyPass());
  LPM.addPass(LICMPass(LICMOptions()));     // hoists the field-address GEP
  LPM.addPass(YuhuSinkDerivedOopAddrPass());// re-materializes interior GEPs at uses
  FPM.addPass(createFunctionToLoopPassAdaptor<LoopPassManager>(
      std::move(LPM), /*UseMemorySSA=*/true, ...));
}
// ... RS4GC (rewriteStatepointsForGC) runs after this group, seeing final IR
```

The sink pass must run **after** both `IndVarSimplify` and `LICM` (so everything
they hoist/formed is eligible to be sunk back) and **before** RS4GC (so the
statepoint pass sees the interior values as call-dead).

## 8. Verification

- IndVarSimplify re-enabled with the sink pass active: the `forEach` family ran
  **10/10 clean**, `%scevgep = 0` survivors and 0 preheader survivors.
- The `TypeMappedAnnotation::asMap` repro that crashed in the IVS-on era ran past
  the crash window with no `hs_err`.
- Build gotchas resolved during implementation: the `LoopPassManager` created with
  `UseMemorySSA=true` needs `PA.preserve<MemorySSAAnalysis>()`; the new
  `yuhuLICMSink.cpp` was added to `hotspot/make/bsd/makefiles/yuhu.make` with
  `-std=c++17` and `NO_PCH`; LLVM references require `llvm::Instruction`.

## 9. Machine-Level Confirmation of the Residual Upper Bound

To establish whether the 48 IR-flagged methods actually root an interior pointer
at the machine level, the paired disassembly (`debug/yuhu_new_code.txt`, produced
via `+YuhuTraceMachineCode`) was swept across the flagged methods:

- 44 of 49 flagged methods present in the dump; 5 absent.
- **25,658** OopMap-rooted stack slots analyzed by CFG-agnostic backward
  single-def of the storing register.
- Rooted slots fed by a **genuine heap-base+const interior**: **0**. The single
  auto-flag was a 32-bit `w`-register `+1` counter (`add w19, w11, #0x1`)
  mis-attributed across a branch, in a slot not even in the adjacent `OopMap`.
- The backend takes the **recompute** branch: AArch64 reads heap fields via
  `ldr xD,[xBase,#off]` displacement, so base+offset rarely materializes as a
  standalone rooted value; derived addresses appear only as short-lived register
  temps consumed inline.

Conclusion: the residual 48-method population is machine-inert with today's
register allocator — the remaining exposure is a latent risk, not an active
crash.

## 10. Scope and Residual Risk

The sink pass is a *pipeline-shaping* fix, not a representation fix. It is
correct today but depends on RA/codegen behavior:

- If a future LLVM bump, higher register pressure, or a different tier causes the
  backend to **spill** a relocated derived into its own stack slot (rather than
  recompute it), that slot becomes `Direct`/`Indirect` and is rooted as exact
  again. A recorder-only skip would then introduce a *stale-root* crash (base is
  moved, derived slot unpatched), so any recorder change must be paired with
  backend recompute or derived-aware `OopMap` patching.
- The `nostore` (~34%) and 5-absent-methods coverage gaps mean textual analysis
  bounded but did not prove absence across the whole corpus.

Durable hardening (not scheduled): the recorder-boundary fix — never `set_oop` a
location known to be a derived relocate — is the general remedy, and it does not
regress the currently-safe recompute sites.

## 11. Why This Is a Typical Issue — Rules to Carry Forward

1. **Do not attribute every Yuhu interior-pointer bad root to SCEV induction
   pointers.** Constant-offset field-address GEPs are formed by plain bytecode
   lowering and made safepoint-live by **LICM** even with `IndVarSimplify` off.
2. **"Live across a call" means "appears in that safepoint's `OopMap`."**
   HotSpot treats every call as a GC observation point, so any pass that extends a
   pointer value's live range over a call can silently turn it into a root.
3. **A `(base, base)` identity relocate is the fingerprint of a *fixed* method**;
   a `(base, derived)` relocate with different indices is the IR-level danger
   signal — but the danger is only realized if the derived lands in `gc-live`.
4. **A "0" from a textual detector is guilty until proven innocent.** Validate any
   detector with a positive-control histogram before trusting the zero (an
   `add reg,reg,#imm`-keyed scan is silently inert on AArch64, which folds field
   offsets into `ldr` displacement).
5. **IR dumps set an upper bound; the paired machine stackmap settles the root
   class.** `StackMapParser::LocationKind` has no `Derived` kind, so IR alone
   cannot tell "recomputed" from "spilled-and-rooted."

## 12. Files and Artifacts

**Source (flags / passes):**
- `hotspot/src/share/vm/yuhu/yuhu_globals.hpp` — `YuhuLoopOptimization` (L88),
  `YuhuIndVarSimplify` (L95), `YuhuSinkDerivedOopAddr` (L105).
- `hotspot/src/share/vm/yuhu/yuhuIRTransformer.cpp` — tier-6 loop pass group
  (~L204-262), `IndVarSimplifyPass` / `LICMPass` / `YuhuSinkDerivedOopAddrPass`.
- `hotspot/src/share/vm/yuhu/yuhuLICMSink.{hpp,cpp}` — the sink pass.
- `hotspot/src/share/vm/yuhu/yuhuRewriteStatepointsForGC.cpp` — RS4GC,
  `findBasePointer` (~L1140-1158).
- `hotspot/src/share/vm/yuhu/yuhuDebugInformationRecorder.cpp` — stackmap→`OopMap`,
  `set_oop` (~L565-597).

**IR dumps (post-fix, for reference):**
- `test_yuhu/_tmp_yuhu_ir_java.util.ArrayList__forEach_t1796030378995_1827.ll`
  (entering RS4GC) and
  `test_yuhu/_tmp_yuhu_ir_RS4GC_java.util.ArrayList__forEach_t1796030378995_1827.ll`
  (after RS4GC — 9 relocates, all identity, 0 base≠derived → the fixed shape).

**Machine dump used in §9:**
- `debug/yuhu_new_code.txt` (825,754 lines, `+YuhuTraceMachineCode` AArch64
  disassembly with inline `; OopMap{...}` comments).

**Repro drivers:**
- `test_yuhu/mhdcrm-app.jar` (with
  `-Dlogging.config=file:.../test_yuhu/logback-console.xml`).
- `test_yuhu/build_test_yuhu_orc_jit.sh` and the `test_yuhu/test_*.sh` suites.
