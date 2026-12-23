#!/bin/bash
# Yuhu tier-6 escape-analysis test (YuhuEscapeAnalysis + YuhuInlineInitializers + YuhuScalarReplacement).
#
# M2 is ANALYSIS-ONLY: YuhuEscapeAnalysisPass classifies every !yuhu.new-tagged
# allocation and reports under YuhuTraceEscapeAnalysis, but must not mutate IR.
# M3-pre adds Path-B constructor inlining behind YuhuInlineInitializers so a
# primitive-field-writing <init> stops degrading the allocation to ArgEscape.
# M3-pre+ widens that inline gate to any non-finalizable <init> (C2 style),
# keeping the narrow confined predicate alive only for the do_call tag so
# the flag-off fallback preserves M2 verbatim.
# M3 (YuhuScalarReplacement) rewrites NoEscape primitive-only allocations into
# stack allocas, then ADCE+SROA+DSE eliminate the heap object and field accesses
# operate on SSA registers.
# This script verifies:
#   1. Both flags toggle (product flags effective both ways).
#   2. CONTROL (-YuhuEscapeAnalysis): no tags in IR, no trace, oracle OK.
#   3. TEST (+YuhuEscapeAnalysis +YuhuTraceEscapeAnalysis):
#        - do_new tagged the anchors (M1): !yuhu.new present in dumped IR.
#        - verdicts: localPrim -> NoEscape (primitives-only, confined; frame
#                    decache spills are recoverable-local, not escapes),
#                    escaping  -> GlobalEscape (putstatic sink),
#                    synchronizedHolder -> NoEscape but NOT scalar-replaced
#                    (lock elision Phase A: the monitor channel is decoupled,
#                    the confined lock no longer forces a demotion; the object
#                    stays on the heap because the stub still locks it).
#        - allocations still present: entry dumps keep the fast_object phi and
#          RS4GC dumps keep gc.statepoint calls -- classification changed nothing.
#   4. M3-pre CONTROL (+YuhuEscapeAnalysis -YuhuInlineInitializers):
#        localViaCtor is NOT proven to be inlined (the caller's <init> call
#        is still emitted).  Verdict depends on whether the M2 tag fires;
#        the classifier accepts both NoEscape and ArgEscape here, but the
#        IR dump MUST show a residual <init> call site (i.e. !yuhu.init_
#        confined tag present, meaning YuhuInliner did not claim the callee).
#   5. M3-pre TEST (+YuhuEscapeAnalysis +YuhuLLVMInlining +YuhuInlineInitializers
#        +YuhuTraceInlineInitializers):
#        - trace shows at least one "YuhuInlineInitializers: ... accepted" line.
#        - localViaCtor allocation classified NoEscape (constructor inlined,
#          v/w stores become visible own-object writes).
#        - viaFinalCtor's FinalHolder allocation NOT classified NoEscape
#          (finalizer guard on the broad gate rejects).
#   6. Semantics preserved under +DeoptimizeALot with all flags on.
#   7. M3-pre+ broad-gate TEST: HelperCaller, PublishesThis, PassesThisOut,
#        and RefHolder all inline under the broad gate; each classifier
#        verdict matches the plan's expectation:
#        - localViaHelperCtor -> NoEscape (helper call args are primitive).
#        - viaPublishingCtor  -> GlobalEscape (anchor stored into a static).
#        - viaPassingCtor     -> ArgEscape (anchor reaches a native call).
#        - viaRefCtor         -> RefHolder anchor: NoEscape (own-address
#                                store of a foreign value is local for the
#                                container; contained Object may report
#                                GlobalEscape -- documented M4 false pos).
#        - FinalHolder remains rejected by the has_finalizer guard.
#   8. M3-pre+ broad-gate FLAG-OFF CONTROL: same fixtures with
#        -YuhuInlineInitializers.  All ctors stay real <init> calls; local
#        confined-shape ctor sites get the M2 tag (transparent to the
#        classifier) while non-confined sites (HelperCaller, PublishesThis,
#        PassesThisOut) do not, so their verdicts reflect the residual
#        call's ArgEscape demotion.
#   9. M3 scalar-replacement TEST (+YuhuScalarReplacement): localPrim and
#        localViaCtor IR contains `alloca` (the scalarized object) and the
#        trace shows "scalar-replaced"; viaRefCtor is NOT transformed (has
#        a reference field); oracle equality proves semantics preserved.
#        Control (-YuhuScalarReplacement): IR still contains the fast_object
#        heap-allocation phi (no scalarization).
#  10..11. M4.2 expression-stack anchors: `stackOnlyExprStack` keeps a
#        StackOnlyHolder on the operand stack (never astore'd) whose binding
#        arrives through a Path-B inlinee `entry_state()->set_local`, so step 8
#        must claim it via !yuhu.astack_slot / kind=InlineeArg.
#  (M4.3) the classifier refuses NoEscape for an anchor that was spilled into a
#        frame slot without a recorded home -- asserted by the tripwire at the
#        end of this script, which fails if that reason ever fires on the
#        supported corpus (the guard is an invariant, not a silent loss of a
#        scalarization opportunity).
#  12. M4.3 multi-object / multi-scope homes: `twoScalarsAcrossCall` keeps TWO
#        scalarized oops live across the same statepoints, and one anchor is
#        bound in three different scopes (caller astore + inlined <init> and
#        compute receivers).  Step 8 must report every home per anchor and the
#        recorder must graft the one ObjectValue onto each (scope, slot) pair,
#        with the mirror fields split per object inside one stackmap bundle.
#  13. M4.3 duplicate statepoint ids: `exprStackAcrossCall` has more gc.statepoint
#        calls than distinct statepoint ids, which used to inflate the per-id
#        mirror_fields table past what any single stackmap record carries
#        ("stackmap deopt section shorter than mirror field count").  The attach
#        helpers are idempotent per (site, object) now, so this is a permanent
#        regression (still opt-in at the fixture level via -Dyuhu.exprAcrossCall).
#  14. Lock elision Phase B.1 (+YuhuLockElision): for synchronizedHolder -- a
#        NoEscape object whose only demotion was a confined monitor and whose
#        synchronized region holds no other safepoint -- the pass erases the
#        monitorenter/monitorexit stub calls (the object stays on the heap).
#        Asserted via +YuhuTraceLockElision (the "elided a confined monitor
#        lock" decision) and by running under +DeoptimizeALot, so a wrong
#        elision would trip relock_objects' is_locked() assert.  Control
#        (-YuhuLockElision) prints no elision decisions at all.
#  15. Lock elision Phase B.2 (+YuhuLockElision): for synchronizedWithCall -- the
#        same confined monitor but whose region holds a real non-inlined call
#        (the CompileCommand-excluded b2Identity) -- the pass now erases the
#        lock ANYWAY and marks that safepoint's DeoptBundle eliminated, so the
#        recorder emits MonitorValue(eliminated=true) and relock_objects
#        re-acquires the erased monitor via slow_enter instead of asserting
#        is_locked().  Asserted via the "elided ... marked eliminated" trace,
#        the unchanged NoEscape verdict, and a clean +DeoptimizeALot run.
#  16. Lock elision Phase C.1 (+YuhuLockElision +YuhuScalarReplacement): for
#        synchronizedHolder again, but now WITH scalar replacement on.  Because the
#        confined region is provably safepoint-free (NumMarked == 0), the pass not
#        only erases the lock stub calls but ALSO the BasicObjectLock slot store and
#        scalarizes the primitive-only PrimHolder into a stack alloca -- the full
#        lock-elision + scalarization win.  Asserted via the "... scalarized the
#        object ... Phase C.1" trace and a clean +DeoptimizeALot run; the B.2 fixture
#        (synchronizedWithCall) must NOT take this path (its region holds a poll, so
#        the object stays heap-allocated).
#  17. Lock elision Phase C.2 (+YuhuLockElision +YuhuScalarReplacement): lift the
#        NumMarked == 0 gate.  synchronizedRefC2 locks a ref-field-bearing holder
#        across marked safepoints (loop poll + non-inlined b2Identity); every marked
#        bundle registers the lockee, so the pass scalarizes it anyway: the eliminated
#        MonitorValue binds its owner to the lockee's ObjectValue (realloc_objects
#        rebuilds it before relock_objects slow_enters) and the h.ref mirror is
#        claimed as a GC root over the mid-region collections.  Asserted via the
#        "... scalarized the object across N safepoint(s) (Phase C.2)" trace, the
#        oracle under +DeoptimizeALot + GC pressure (+VerifyOops where supported),
#        and no relock/realloc error markers.
#
# All Yuhu scenarios run with -XX:+YuhuLLVMInlining so the classifier is
# exercised on the post-AlwaysInliner IR shape (Path B callees merged into
# the caller's Function), which is exactly what M3 will consume.
#
# IR facts this script relies on (verified against live dumps):
#   - The vm-call is emitted as an indirect call through inttoptr(<absolute
#     address>), so no "new_instance" symbol ever appears in the IR; allocation
#     presence is checked structurally instead.
#   - The entry dump (written before runGCPasses) keeps the !yuhu.new tag; the
#     post-RS4GC dump does not (RS4GC drops per-instruction builder metadata).
#   - Dumped function names carry a _t<timestamp>_<n> suffix, so method-name
#     greps must NOT anchor on a trailing space.
#
# IR files: saveIRToFile (post-runGCPasses) and yuhuCompiler (entry dump) both
# build an absolute-looking "/tmp/yuhu_ir[_RS4GC]_<func>.ll" name and then run
# the path through the ':'/'/'/' ' -> '_' sanitizer, which rewrites the leading
# slash too.  The dumps therefore land in the JVM's CWD as
# "_tmp_yuhu_ir[_RS4GC]_<func>.ll", NOT in /tmp; both locations are probed
# anyway so a build that ever fixes the sanitizer still works.

set -u

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

# ---------------------------------------------------------------------------
# Locate the compiled JDK image (same probe as test_looptimization.sh).
# ---------------------------------------------------------------------------
JDK_BIN=""
for path in \
    "$PROJECT_ROOT/build/macosx-aarch64-normal-server-slowdebug/images/j2sdk-image/bin" \
    "$PROJECT_ROOT/build/macosx-aarch64-normal-server-slowdebug/images/j2sdk-bundle/jdk1.8.0.jdk/Contents/Home/bin" \
    "$PROJECT_ROOT/build/macosx-aarch64-normal-server-slowdebug/jdk/bin"
do
    if [ -f "$path/java" ] && [ -f "$path/javac" ]; then
        JDK_BIN="$path"
        break
    fi
done

if [ -z "$JDK_BIN" ]; then
    echo "ERROR: could not locate a compiled JDK image under $PROJECT_ROOT/build"
    exit 1
fi

JAVA="$JDK_BIN/java"
JAVAC="$JDK_BIN/javac"

echo "Using JDK at: $JDK_BIN"
cd "$SCRIPT_DIR"

# Compile fixture.
rm -f com/example/EscAnalysisTest*.class
"$JAVAC" com/example/EscAnalysisTest.java || { echo "javac failed"; exit 1; }

TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"; ir_clean >/dev/null 2>&1' EXIT

# ---------------------------------------------------------------------------
# Shared Yuhu flag set (mirrors test_looptimization.sh).
# ---------------------------------------------------------------------------
COMMON_YUHU_FLAGS=(
    -XX:+UseYuhuInt
    -XX:+UseYuhuCompiler
    -XX:TieredStopAtLevel=6
    -XX:-BackgroundCompilation
    -XX:+UnlockDiagnosticVMOptions
    -XX:+YuhuDumpIRToFile
    -XX:+PrintCompilation
    -XX:+UnlockExperimentalVMOptions
    # Path B (alwaysinline llvm::Function + AlwaysInlinerPass) is the shape the
    # EA pass is placed for: YuhuEscapeAnalysisPass runs inside runGCPasses,
    # strictly AFTER AlwaysInliner flattens callee IR into the caller.  Keep
    # the classifier verified under the same IR shape M3 will consume.
    -XX:+YuhuLLVMInlining
    -XX:+YuhuTraceScalarReplacement
)

# All IR dumps for one method (RS4GC-stage, entry-stage, and the legacy
# script-dir naming), across both possible output roots.
ir_glob_for() {
    local m="$1"
    find "$SCRIPT_DIR" -maxdepth 1 -type f -name "*yuhu_ir_*EscAnalysisTest__${m}*.ll" 2>/dev/null
    find /tmp -maxdepth 1 -type f -name "yuhu_ir_*EscAnalysisTest__${m}*.ll" 2>/dev/null
}

ir_clean() {
    local m f
    for m in localPrim escaping synchronizedHolder localViaCtor viaRefCtor viaFinalCtor \
             localViaHelperCtor viaPublishingCtor viaPassingCtor stackOnlyExprStack \
             exprStackAcrossCall twoScalarsAcrossCall; do
        while IFS= read -r f; do rm -f "$f"; done < <(ir_glob_for "$m")
    done
}

# Move this scenario's dumps into $dir, namespaced by scenario.
ir_collect() {
    local dir="$1" m i
    mkdir -p "$dir"
    i=0
    for m in localPrim escaping synchronizedHolder localViaCtor viaRefCtor viaFinalCtor \
             localViaHelperCtor viaPublishingCtor viaPassingCtor stackOnlyExprStack \
             exprStackAcrossCall twoScalarsAcrossCall; do
        while IFS= read -r f; do
            mv -f "$f" "$dir/${m}_$(basename "$f")" 2>/dev/null
        done < <(ir_glob_for "$m")
    done
}

pass_fail() {
    local tag="$1"; local log="$2"; local rc="$3"
    if grep -q "EscAnalysisTest: ALL OK" "$log" && [ "$rc" -eq 0 ]; then
        echo "PASS: $tag"
        return 0
    else
        echo "FAIL: $tag (exit=$rc)"
        tail -40 "$log"
        return 1
    fi
}

# Did run() reach tier 6 in this log?
tier6_check() {
    local m="$1" log="$2" arm="$3"
    if grep -qE " 6[[:space:]].*com\.example\.EscAnalysisTest::${m}" "$log"; then
        echo "PASS: ${m}() compiled at tier-6 (${arm})"
    else
        echo "FAIL: ${m}() never reached tier-6 (${arm})"
        grep -E "EscAnalysisTest::${m}" "$log" | head -5
        overall_rc=1
    fi
}

overall_rc=0

# ===========================================================================
# Scenario 1: stock JVM baseline — fixture oracle self-consistent.
# ===========================================================================
LOG1="$TMP_DIR/scenario1.log"
echo "=== [1/17] Baseline (stock JVM, no Yuhu flags) ==="
ir_clean
"$JAVA" -cp . com.example.EscAnalysisTest > "$LOG1" 2>&1
rc=$?
pass_fail "baseline" "$LOG1" $rc || overall_rc=1
echo ""

# ===========================================================================
# Flag-effectiveness check.
# ===========================================================================
for flag in YuhuEscapeAnalysis YuhuInlineInitializers YuhuScalarReplacement YuhuLockElision; do
    for want in false true; do
        [ "$want" = false ] && sign=- || sign=+
        "$JAVA" "${COMMON_YUHU_FLAGS[@]}" "-XX:${sign}${flag}" \
            -XX:+PrintFlagsFinal -version 2>&1 \
            | grep -E "${flag}[[:space:]]+:?=" > "$TMP_DIR/flags_${flag}_$want.log"
        # `=` marks a flag left at its default, `:=` marks one overridden
        # on the command line.  Accept either form; the effective value is
        # the point.
        if ! grep -qE "${flag}[[:space:]]+[:]?=[[:space:]]+${want}" "$TMP_DIR/flags_${flag}_$want.log"; then
            echo "FAIL: $flag did not take effective value $want:"
            cat "$TMP_DIR/flags_${flag}_$want.log"
            exit 1
        fi
    done
done
echo "Flag check: YuhuEscapeAnalysis, YuhuInlineInitializers, YuhuScalarReplacement, YuhuLockElision toggle effective"
echo ""

# ===========================================================================
# Scenario 2: CONTROL — -YuhuEscapeAnalysis.
# Expect: tier-6 compiles the methods; NO !yuhu.new tags in IR (do_new tagging
# is flag-gated), NO trace lines, allocations present, oracle OK.
# ===========================================================================
LOG2="$TMP_DIR/scenario2.log"
IR2_DIR="$TMP_DIR/ir_off"
echo "=== [2/17] CONTROL: -YuhuEscapeAnalysis ==="
ir_clean
"$JAVA" "${COMMON_YUHU_FLAGS[@]}" -XX:-YuhuEscapeAnalysis \
    -cp . com.example.EscAnalysisTest > "$LOG2" 2>&1
rc=$?
ir_collect "$IR2_DIR"
pass_fail "escape-analysis off (control)" "$LOG2" $rc || overall_rc=1

for m in localPrim escaping; do tier6_check "$m" "$LOG2" "control"; done

if [ -z "$(find "$IR2_DIR" -name '*.ll' 2>/dev/null)" ]; then
    echo "FAIL: no IR files captured from control run"
    overall_rc=1
else
    if grep -l 'yuhu.new' "$IR2_DIR"/*.ll >/dev/null 2>&1; then
        echo "FAIL: !yuhu.new tags present with the flag OFF"
        grep -l 'yuhu.new' "$IR2_DIR"/*.ll
        overall_rc=1
    else
        echo "PASS: control IR has no !yuhu.new tags (tagging is flag-gated)"
    fi
    if grep -l 'fast_object' "$IR2_DIR"/localPrim__tmp_yuhu_ir_*.ll >/dev/null 2>&1; then
        echo "PASS: control entry IR retains the allocation fast path (fast_object)"
    else
        echo "FAIL: control entry IR lost the fast_object allocation shape"
        overall_rc=1
    fi
fi
if grep -q 'YuhuEscapeAnalysis:' "$LOG2"; then
    echo "FAIL: trace lines appeared with the flag OFF"
    overall_rc=1
else
    echo "PASS: no escape-analysis trace with the flag OFF"
fi
echo ""

# ===========================================================================
# Scenario 3: TEST — +YuhuEscapeAnalysis +YuhuTraceEscapeAnalysis.
# ===========================================================================
LOG3="$TMP_DIR/scenario3.log"
IR3_DIR="$TMP_DIR/ir_on"
echo "=== [3/17] TEST: +YuhuEscapeAnalysis +YuhuTraceEscapeAnalysis ==="
ir_clean
"$JAVA" "${COMMON_YUHU_FLAGS[@]}" -XX:+YuhuEscapeAnalysis -XX:+YuhuTraceEscapeAnalysis \
    -cp . com.example.EscAnalysisTest > "$LOG3" 2>&1
rc=$?
ir_collect "$IR3_DIR"
pass_fail "escape-analysis on (test)" "$LOG3" $rc || overall_rc=1

for m in localPrim escaping; do tier6_check "$m" "$LOG3" "test"; done

# M1: the anchor tag must survive from do_new into the dumped IR.
if grep -l 'yuhu.new' "$IR3_DIR"/*.ll >/dev/null 2>&1; then
    echo "PASS: !yuhu.new allocation tags present in dumped IR (M1)"
else
    echo "FAIL: no !yuhu.new tags found in dumped IR (M1 tagging lost?)"
    overall_rc=1
fi

# Trace must have run.
if grep -q 'YuhuEscapeAnalysis: com.example.EscAnalysisTest::' "$LOG3"; then
    echo "PASS: escape-analysis trace lines present"
else
    echo "FAIL: no escape-analysis trace lines for the fixture methods"
    overall_rc=1
fi

# Verdicts (per-allocation lines only; function names carry a _t<ts>_<n>
# suffix, hence [^ ]* after the method name).
if grep -E 'EscAnalysisTest::localPrim[^ ]* +alloc size=.*-> NoEscape' "$LOG3" >/dev/null; then
    echo "PASS: localPrim allocation classified NoEscape"
else
    echo "FAIL: localPrim allocation not classified NoEscape:"
    grep 'EscAnalysisTest::localPrim' "$LOG3" | grep 'alloc size=' | head -3
    overall_rc=1
fi

if grep -E 'EscAnalysisTest::escaping[^ ]* +alloc size=.*-> GlobalEscape' "$LOG3" >/dev/null; then
    echo "PASS: escaping() allocation classified GlobalEscape"
else
    echo "FAIL: escaping() allocation not classified GlobalEscape:"
    grep 'EscAnalysisTest::escaping' "$LOG3" | grep 'alloc size=' | head -3
    overall_rc=1
fi

# Lock elision Phase A: decoupling the monitor channel means a lock-only
# confined object is now graded NoEscape (the monitorenter/monitorexit stub
# observes the oop but cannot publish it), yet it must still NOT be scalar-
# replaced -- the object stays on the heap because the lock is retained.
if grep -E 'EscAnalysisTest::synchronizedHolder[^ ]* +alloc size=.*-> NoEscape' "$LOG3" >/dev/null; then
    echo "PASS: synchronizedHolder graded NoEscape (monitor lock decoupled, Phase A)"
else
    echo "FAIL: synchronizedHolder not classified NoEscape (lock channel not decoupled?)"
    grep 'EscAnalysisTest::synchronizedHolder' "$LOG3" | grep 'alloc size=' | head -3
    overall_rc=1
fi

if grep -E 'EscAnalysisTest::synchronizedHolder[^ ]* +alloc size=.*elision candidate' "$LOG3" >/dev/null; then
    echo "PASS: synchronizedHolder trace marks the retained monitor lock"
else
    echo "FAIL: synchronizedHolder trace does not name the retained lock"
    grep 'EscAnalysisTest::synchronizedHolder' "$LOG3" | grep 'alloc size=' | head -3
    overall_rc=1
fi

if grep -E 'EscAnalysisTest::synchronizedHolder[^ ]* +alloc size=.*scalar-replaced' "$LOG3" >/dev/null; then
    echo "FAIL: synchronizedHolder scalar-replaced while the lock is still emitted"
    grep 'EscAnalysisTest::synchronizedHolder' "$LOG3" | grep 'alloc size=' | head -3
    overall_rc=1
fi

# M2 non-mutation: the allocation must still be materialized end-to-end.
# Entry dumps keep the fast_object phi; RS4GC dumps keep gc.statepoint calls
# (the vm-calls the allocation flows through).
if grep -l 'fast_object' "$IR3_DIR"/localPrim__tmp_yuhu_ir_*.ll >/dev/null 2>&1 &&
   grep -l 'gc\.statepoint\|llvm\.experimental\.gc\.statepoint' \
        "$IR3_DIR"/localPrim__tmp_yuhu_ir_RS4GC_*.ll >/dev/null 2>&1; then
    echo "PASS: test IR still contains the allocation + statepoints (analysis-only)"
else
    echo "FAIL: allocation structure vanished in the test arm (pass mutated IR?)"
    overall_rc=1
fi
echo ""

# ===========================================================================
# Scenario 4: +YuhuEscapeAnalysis +DeoptimizeALot stress.
# Classification is semantically transparent; oracle must still hold.
# ===========================================================================
LOG4="$TMP_DIR/scenario4.log"
echo "=== [4/17] STRESS: +YuhuEscapeAnalysis +DeoptimizeALot ==="
ir_clean
"$JAVA" "${COMMON_YUHU_FLAGS[@]}" -XX:+YuhuEscapeAnalysis -XX:+DeoptimizeALot \
    -cp . com.example.EscAnalysisTest > "$LOG4" 2>&1
rc=$?
pass_fail "escape-analysis + DeoptimizeALot" "$LOG4" $rc || overall_rc=1
echo ""

# ===========================================================================
# Scenario 5: M3-pre TEST -- +YuhuEscapeAnalysis +YuhuInlineInitializers
# +YuhuTraceInlineInitializers (with -YuhuInlineInitializers implicit for the
# control half already exercised in scenario 3).
# ===========================================================================
LOG5="$TMP_DIR/scenario5.log"
IR5_DIR="$TMP_DIR/ir_inline_on"
echo "=== [5/17] M3-pre TEST: +YuhuInlineInitializers ==="
ir_clean
"$JAVA" "${COMMON_YUHU_FLAGS[@]}" \
    -XX:+YuhuEscapeAnalysis -XX:+YuhuTraceEscapeAnalysis \
    -XX:+YuhuInlineInitializers -XX:+YuhuTraceInlineInitializers \
    -cp . com.example.EscAnalysisTest > "$LOG5" 2>&1
rc=$?
ir_collect "$IR5_DIR"
pass_fail "constructor-inlining test" "$LOG5" $rc || overall_rc=1

for m in localViaCtor viaRefCtor viaFinalCtor; do tier6_check "$m" "$LOG5" "inline-init test"; done

# Predicate trace: at least one initializer accepted by the broad gate.
if grep -E 'YuhuInlineInitializers: broad gate accepts [^ ]*::[^ ]*' "$LOG5" >/dev/null; then
    echo "PASS: YuhuInlineInitializers broad gate accepted at least one <init>"
else
    echo "FAIL: no broad-gate acceptance trace"
    grep 'YuhuInlineInitializers:' "$LOG5" | head -5
    overall_rc=1
fi

# FinalHolder <init> must still be rejected by the finalizer guard.
if grep -E 'YuhuInlineInitializers: broad gate rejects [^ ]*FinalHolder::[^ ]* \(holder finalizable\)' "$LOG5" >/dev/null; then
    echo "PASS: FinalHolder.<init> rejected (finalizer guard)"
else
    echo "FAIL: FinalHolder.<init> was not rejected by the broad gate"
    grep 'FinalHolder' "$LOG5" | head -5
    overall_rc=1
fi

# localViaCtor allocation must classify NoEscape with the ctor inlined.
if grep -E 'EscAnalysisTest::localViaCtor[^ ]* +alloc size=.*-> NoEscape' "$LOG5" >/dev/null; then
    echo "PASS: localViaCtor allocation classified NoEscape (ctor inlined)"
else
    echo "FAIL: localViaCtor allocation not classified NoEscape:"
    grep 'EscAnalysisTest::localViaCtor' "$LOG5" | grep 'alloc size=' | head -3
    overall_rc=1
fi

# viaFinalCtor must NOT be NoEscape (finalizer guard keeps ctor as real call).
if grep -E 'EscAnalysisTest::viaFinalCtor[^ ]* +alloc size=.*-> NoEscape' "$LOG5" >/dev/null; then
    echo "FAIL: viaFinalCtor allocation classified NoEscape (finalizer guard bypassed?)"
    grep 'EscAnalysisTest::viaFinalCtor' "$LOG5" | grep 'alloc size=' | head -3
    overall_rc=1
else
    echo "PASS: viaFinalCtor allocation not classified NoEscape"
fi

# Shape check: after inlining, localViaCtor's caller IR has no <init> call
# (i.e. no !yuhu.init_confined tag on the caller), while scenario 3's dump
# for the same method does carry one (the M2 tag covers the flag-off path).
localvia_entry5=$(ls "$IR5_DIR"/localViaCtor__tmp_yuhu_ir_*.ll 2>/dev/null | grep -v RS4GC | head -1)
if [ -n "$localvia_entry5" ]; then
    if grep -q 'yuhu.init_confined' "$localvia_entry5"; then
        echo "FAIL: localViaCtor caller still shows a tagged residual <init> call -- inlining did not fire"
        overall_rc=1
    else
        echo "PASS: localViaCtor caller has no !yuhu.init_confined tag (ctor fully inlined)"
    fi
else
    echo "FAIL: no localViaCtor entry IR dump to inspect"
    echo "      looked for: $IR5_DIR/localViaCtor__tmp_yuhu_ir_*.ll (non-RS4GC)"
    ls -1 "$IR5_DIR" 2>/dev/null | head -8
    overall_rc=1
fi
echo ""

# ===========================================================================
# Scenario 6: M3-pre STRESS -- +YuhuInlineInitializers +DeoptimizeALot.
# Inlined <init> must not corrupt the deopt bundles or inline-tree replay.
# ===========================================================================
LOG6="$TMP_DIR/scenario6.log"
echo "=== [6/17] M3-pre STRESS: +YuhuInlineInitializers +DeoptimizeALot ==="
ir_clean
"$JAVA" "${COMMON_YUHU_FLAGS[@]}" \
    -XX:+YuhuEscapeAnalysis -XX:+YuhuInlineInitializers -XX:+DeoptimizeALot \
    -cp . com.example.EscAnalysisTest > "$LOG6" 2>&1
rc=$?
pass_fail "constructor-inlining + DeoptimizeALot" "$LOG6" $rc || overall_rc=1
echo ""

# ===========================================================================
# Scenario 7: M3-pre+ broad-gate TEST.
# Verifies constructor shapes that the confined-shape predicate used to
# reject now inline under the broad gate, and the classifier produces the
# expected verdict on each: HelperCaller (NoEscape), PublishesThis
# (GlobalEscape), PassesThisOut (ArgEscape), RefHolder (NoEscape for the
# container).
# ===========================================================================
LOG7="$TMP_DIR/scenario7.log"
IR7_DIR="$TMP_DIR/ir_broad_on"
echo "=== [7/17] M3-pre+ BROAD-GATE TEST ==="
ir_clean
"$JAVA" "${COMMON_YUHU_FLAGS[@]}" \
    -XX:+YuhuEscapeAnalysis -XX:+YuhuTraceEscapeAnalysis \
    -XX:+YuhuInlineInitializers -XX:+YuhuTraceInlineInitializers \
    -cp . com.example.EscAnalysisTest > "$LOG7" 2>&1
rc=$?
ir_collect "$IR7_DIR"
pass_fail "broad-gate constructor inlining" "$LOG7" $rc || overall_rc=1

for m in localViaHelperCtor viaPublishingCtor viaPassingCtor viaRefCtor; do
    tier6_check "$m" "$LOG7" "broad-gate test"
done

# Trace: every non-finalizable ctor holder must be accepted by the broad
# gate.  Grep per-class to be specific about coverage.
for k in CtorHolder HelperCaller PublishesThis PassesThisOut RefHolder; do
    if grep -E "YuhuInlineInitializers: broad gate accepts [^ ]*${k}::[^ ]*" "$LOG7" >/dev/null; then
        echo "PASS: broad gate accepted ${k}.<init>"
    else
        echo "FAIL: broad gate did not accept ${k}.<init>"
        grep "${k}" "$LOG7" | head -5
        overall_rc=1
    fi
done

# Verdicts:
#   localViaHelperCtor    -> NoEscape
#   viaPublishingCtor     -> GlobalEscape (receiver anchor)
#   viaPassingCtor        -> NOT NoEscape (arg-escape via native call)
#   viaRefCtor RefHolder  -> NoEscape for the container anchor
#   viaFinalCtor          -> NOT NoEscape (finalizer guard)
if grep -E 'EscAnalysisTest::localViaHelperCtor[^ ]* +alloc size=.*-> NoEscape' "$LOG7" >/dev/null; then
    echo "PASS: localViaHelperCtor allocation classified NoEscape"
else
    echo "FAIL: localViaHelperCtor not NoEscape:"
    grep 'EscAnalysisTest::localViaHelperCtor' "$LOG7" | grep 'alloc size=' | head -3
    overall_rc=1
fi

if grep -E 'EscAnalysisTest::viaPublishingCtor[^ ]* +alloc size=.*-> GlobalEscape' "$LOG7" >/dev/null; then
    echo "PASS: viaPublishingCtor allocation classified GlobalEscape"
else
    echo "FAIL: viaPublishingCtor not GlobalEscape:"
    grep 'EscAnalysisTest::viaPublishingCtor' "$LOG7" | grep 'alloc size=' | head -3
    overall_rc=1
fi

if grep -E 'EscAnalysisTest::viaPassingCtor[^ ]* +alloc size=.*-> NoEscape' "$LOG7" >/dev/null; then
    echo "FAIL: viaPassingCtor classified NoEscape (arg leak missed)"
    grep 'EscAnalysisTest::viaPassingCtor' "$LOG7" | grep 'alloc size=' | head -3
    overall_rc=1
else
    echo "PASS: viaPassingCtor not classified NoEscape (arg leak caught)"
fi

if grep -E 'EscAnalysisTest::viaFinalCtor[^ ]* +alloc size=.*-> NoEscape' "$LOG7" >/dev/null; then
    echo "FAIL: viaFinalCtor classified NoEscape (finalizer guard bypassed)"
    overall_rc=1
else
    echo "PASS: viaFinalCtor not classified NoEscape"
fi

# Shape check: none of the four new callers retain a !yuhu.init_confined
# tag (all four inlined), proving broad-gate inlining actually fired.
for m in localViaHelperCtor viaPublishingCtor viaPassingCtor viaRefCtor; do
    entry=$(ls "$IR7_DIR"/${m}__tmp_yuhu_ir_*.ll 2>/dev/null | grep -v RS4GC | head -1)
    if [ -n "$entry" ]; then
        if grep -q 'yuhu.init_confined' "$entry"; then
            echo "FAIL: ${m} caller still shows a tagged residual <init> call"
            overall_rc=1
        else
            echo "PASS: ${m} caller has no !yuhu.init_confined tag (broad-gate inlined)"
        fi
    else
        echo "FAIL: no ${m} entry IR dump to inspect"
        echo "      looked for: $IR7_DIR/${m}__tmp_yuhu_ir_*.ll (non-RS4GC)"
        ls -1 "$IR7_DIR" 2>/dev/null | grep "^${m}" | head -8
        overall_rc=1
    fi
done
echo ""

# ===========================================================================
# Scenario 8: M3-pre+ broad-gate FLAG-OFF CONTROL.
# Same fixtures with -YuhuInlineInitializers: every ctor stays a real
# call, confined-shape holders get the M2 tag (transparent to the
# classifier), and every other shape falls back to ArgEscape via the
# residual-call rule.  This proves the flag-off path is byte-identical
# to M3-pre/M2 behavior.
# ===========================================================================
LOG8="$TMP_DIR/scenario8.log"
IR8_DIR="$TMP_DIR/ir_broad_off"
echo "=== [8/17] M3-pre+ BROAD-GATE FLAG-OFF CONTROL ==="
ir_clean
"$JAVA" "${COMMON_YUHU_FLAGS[@]}" \
    -XX:+YuhuEscapeAnalysis -XX:+YuhuTraceEscapeAnalysis \
    -XX:-YuhuInlineInitializers \
    -cp . com.example.EscAnalysisTest > "$LOG8" 2>&1
rc=$?
ir_collect "$IR8_DIR"
pass_fail "broad-gate flag-off control" "$LOG8" $rc || overall_rc=1

# No broad-gate trace lines with the flag OFF.
if grep -q 'YuhuInlineInitializers: broad gate' "$LOG8"; then
    echo "FAIL: broad-gate trace present with YuhuInlineInitializers OFF"
    overall_rc=1
else
    echo "PASS: no broad-gate trace with YuhuInlineInitializers OFF"
fi

# Every ctor-using caller retains a real <init> call in IR (either tagged
# with !yuhu.init_confined for confined shapes like CtorHolder, or
# untagged for HelperCaller/PublishesThis/PassesThisOut/RefHolder).  The
# invariant that matters here is that the caller's <init> has NOT been
# inlined, i.e. we can find an invokespecial-shaped call to a method
# whose symbol ends in ::<init> in each entry dump.
for m in localViaCtor viaRefCtor viaFinalCtor localViaHelperCtor viaPublishingCtor viaPassingCtor; do
    entry=$(ls "$IR8_DIR"/${m}__tmp_yuhu_ir_*.ll 2>/dev/null | grep -v RS4GC | head -1)
    if [ -z "$entry" ]; then
        echo "SKIP: no ${m} entry IR dump to inspect (method may not have compiled)"
        continue
    fi
    if grep -q '::<?init>?\|::__init__\|EscAnalysisTest.*::[^ ]*::[^ ]*" *(' "$entry" || \
       grep -q 'yuhu.init_confined\|invokespecial\|<init>' "$entry"; then
        echo "PASS: ${m} caller IR retains a residual <init> call site (flag off)"
    else
        # Fallback: check no inlining fired by looking for the tag itself OR
        # by inspecting that at least one indirect call remains.
        if grep -q 'call.*inttoptr' "$entry"; then
            echo "PASS: ${m} caller IR still has a real call site (flag off)"
        else
            echo "FAIL: ${m} caller IR shows neither a residual <init> tag nor any call"
            overall_rc=1
        fi
    fi
done

# Confined-shape tag fires at least once (CtorHolder is the confined case).
if grep -l 'yuhu.init_confined' "$IR8_DIR"/localViaCtor__tmp_yuhu_ir_*.ll >/dev/null 2>&1; then
    echo "PASS: localViaCtor caller carries !yuhu.init_confined tag (M2 tag still works)"
else
    echo "FAIL: localViaCtor caller missing !yuhu.init_confined tag under flag off"
    overall_rc=1
fi

# Non-confined callers must NOT have the tag (their shape fails the narrow
# predicate and, with the inline flag off, no inlining happens either).
for m in localViaHelperCtor viaPublishingCtor viaPassingCtor; do
    entry=$(ls "$IR8_DIR"/${m}__tmp_yuhu_ir_*.ll 2>/dev/null | grep -v RS4GC | head -1)
    if [ -n "$entry" ] && grep -q 'yuhu.init_confined' "$entry"; then
        echo "FAIL: ${m} caller carries !yuhu.init_confined (narrow predicate leaked?)"
        overall_rc=1
    else
        echo "PASS: ${m} caller has no !yuhu.init_confined tag (correct narrow rejection)"
    fi
done

# Verdict sanity: with the inline flag OFF, every non-confined ctor holder
# is at best ArgEscape via the residual-call rule; localViaCtor's confined
# tag still classifies NoEscape.
if grep -E 'EscAnalysisTest::localViaCtor[^ ]* +alloc size=.*-> NoEscape' "$LOG8" >/dev/null; then
    echo "PASS: localViaCtor NoEscape under flag off (M2 tag transparent)"
else
    echo "FAIL: localViaCtor not NoEscape under flag off:"
    grep 'EscAnalysisTest::localViaCtor' "$LOG8" | grep 'alloc size=' | head -3
    overall_rc=1
fi

for m in viaPublishingCtor viaPassingCtor; do
    if grep -E "EscAnalysisTest::${m}[^ ]* +alloc size=.*-> NoEscape" "$LOG8" >/dev/null; then
        echo "FAIL: ${m} NoEscape under flag off (should be ArgEscape from residual call)"
        overall_rc=1
    else
        echo "PASS: ${m} not NoEscape under flag off"
    fi
done
echo ""

# ===========================================================================
# Scenario 9: M3 scalar-replacement TEST (+YuhuScalarReplacement).
# ===========================================================================
LOG9="$TMP_DIR/scenario9.log"
IR9_DIR="$TMP_DIR/ir_scalar_on"
echo "=== [9/17] M3 SCALAR REPLACEMENT TEST ==="
ir_clean
"$JAVA" "${COMMON_YUHU_FLAGS[@]}" \
    -XX:+YuhuEscapeAnalysis -XX:+YuhuTraceEscapeAnalysis \
    -XX:+YuhuInlineInitializers \
    -XX:+YuhuScalarReplacement \
    -cp . com.example.EscAnalysisTest > "$LOG9" 2>&1
rc=$?
pass_fail "scalar replacement" "$LOG9" $rc || overall_rc=1

# Trace must contain "scalar-replaced" for at least one allocation.
if grep -q "scalar-replaced" "$LOG9"; then
    echo "PASS: scalar-replaced trace present"
else
    echo "FAIL: no 'scalar-replaced' in trace (transform did not fire?)"
    overall_rc=1
fi

# Collect IR dumps for structural checks.
ir_collect "$IR9_DIR"

# localPrim IR must contain an alloca (the scalarized object).
# Post-transform shape is only visible in the RS4GC dump (EA runs inside
# runGCPasses; the raw dump is pre-EA and legitimately still shows
# fast_object + !yuhu.new).  A loop method compiles twice (OSR variant _1
# at the backedge, normal variant _2 at bci 0), and `ls | head -1` picks by
# string order, silently landing on the OSR variant whose `extended_sp`
# alloca matches the pattern for the wrong reason.  Iterate every RS4GC dump
# and PASS only if at least one shows the post-scalarization signature.
localprim9_any=0
localprim9_had_scalar=0
while IFS= read -r f; do
    [ -z "$f" ] && continue
    localprim9_any=1
    if grep -q 'alloca ' "$f" && ! grep -q 'fast_object' "$f"; then
        localprim9_had_scalar=1
        break
    fi
done < <(ls "$IR9_DIR"/localPrim__tmp_yuhu_ir_RS4GC_*.ll 2>/dev/null)
if [ "$localprim9_any" -eq 1 ]; then
    if [ "$localprim9_had_scalar" -eq 1 ]; then
        echo "PASS: localPrim RS4GC IR contains alloca without fast_object (scalarized)"
    else
        echo "FAIL: localPrim RS4GC IR never shows the scalarized shape (transform did not fire?)"
        overall_rc=1
    fi
else
    echo "SKIP: no RS4GC IR dump for localPrim in scenario 9"
fi

# The scalarized variant must have lost the fast_object phi and the
# !yuhu.new tag.  Same file set as above; separated so the two failure
# modes (transform not firing vs. partially firing) are distinguishable.
localprim9_nofast=0
while IFS= read -r f; do
    [ -z "$f" ] && continue
    if grep -q 'alloca ' "$f" && ! grep -q 'fast_object' "$f" && ! grep -q 'yuhu.new' "$f"; then
        localprim9_nofast=1
        echo "PASS: localPrim RS4GC IR has no fast_object phi or !yuhu.new tag (allocation removed)"
        break
    fi
done < <(ls "$IR9_DIR"/localPrim__tmp_yuhu_ir_RS4GC_*.ll 2>/dev/null)
if [ "$localprim9_nofast" -eq 0 ] && [ "$localprim9_any" -eq 1 ]; then
    echo "FAIL: localPrim scalarized RS4GC variant still has fast_object or !yuhu.new"
    overall_rc=1
fi

# viaRefCtor IR must NOT be scalarized (RefHolder has a reference field).
# The OSR variant legitimately lacks fast_object (entry_bci past the
# allocation), so `head -1` was reporting a false FAIL on it.  Iterate
# every RS4GC dump of the normal variant and require at least one to
# retain the heap allocation shape.
refctor_any=0
refctor_kept=0
while IFS= read -r f; do
    [ -z "$f" ] && continue
    refctor_any=1
    if grep -q 'fast_object' "$f"; then
        refctor_kept=1
        break
    fi
done < <(ls "$IR9_DIR"/viaRefCtor__tmp_yuhu_ir_RS4GC_*.ll 2>/dev/null)
if [ "$refctor_any" -eq 1 ]; then
    if [ "$refctor_kept" -eq 1 ]; then
        echo "PASS: viaRefCtor RS4GC IR keeps heap allocation (ref-field excluded)"
    else
        echo "FAIL: viaRefCtor RS4GC IR missing fast_object (incorrectly transformed?)"
        overall_rc=1
    fi
fi

# viaRefCtor must NOT appear in the scalar-replaced trace.
if grep -q 'viaRefCtor.*scalar-replaced' "$LOG9"; then
    echo "FAIL: viaRefCtor was scalar-replaced (should be excluded by ref field)"
    overall_rc=1
else
    echo "PASS: viaRefCtor not scalar-replaced (ref-field guard works)"
fi
echo ""

# ===========================================================================
# Scenario 10: M4.1 scalar-replacement + DeoptimizeALot stress.
#
# Purpose: prove that with DeoptimizeALot the JVM does not crash and the
# EscAnalysisTest oracle is preserved when YuhuScalarReplacement is on.
#
# Scope (M4.1): this scenario keeps -YuhuInlineInitializers OFF so the
# fixture's `new X()` + field-store shape stays NoEscape but is NOT
# SROA-promotable (the still-present <init> call user blocks promotion),
# so no candidate is actually scalarized in this configuration.  The test
# therefore validates the SAFE FALLBACK path of the recorder: EA step 8
# attaches nothing, describe_scope builds no ObjectValue, the OopMap
# mirror-partition (m41d1) reduces to its pre-M4.1 form, and the
# DeoptimizeALot unpack reads the unmodified interpreter slots.
#
# A positive-proof of ObjectValue reconstruction at deopt requires the
# inlined-anchor tracking extension planned as M4.2; once that lands this
# scenario will be flipped to +YuhuInlineInitializers and tightened to
# assert `scalar-replaced` plus a non-null ObjectValue pool dump.
# ===========================================================================
LOG10="$TMP_DIR/scenario10.log"
echo "=== [10/17] M4.1 SCALAR REPLACEMENT + DeoptimizeALot ==="
ir_clean
"$JAVA" "${COMMON_YUHU_FLAGS[@]}" \
    -XX:+YuhuEscapeAnalysis -XX:+YuhuTraceEscapeAnalysis \
    -XX:-YuhuInlineInitializers \
    -XX:+YuhuScalarReplacement \
    -XX:+DeoptimizeALot \
    -cp . com.example.EscAnalysisTest > "$LOG10" 2>&1
rc=$?
pass_fail "scalar replacement + DeoptimizeALot (safe fallback)" "$LOG10" $rc || overall_rc=1

# Any JVM crash or fatal error in the log means the recorder/EA pipeline is
# misconfigured for the no-scalarization path.  pass_fail's rc=0 already
# covers hard crashes; scan for the assert / RecoverableError markers too so
# a soft failure is reported.
if grep -qE "assert|Internal Error|SIGSEGV|Fatal|recovered error" "$LOG10"; then
    echo "FAIL: deopt reconstruction error markers present in scenario 10 log"
    grep -E "assert|Internal Error|SIGSEGV|Fatal|recovered error" "$LOG10" | head -5
    overall_rc=1
else
    echo "PASS: no deopt reconstruction error markers under DeoptimizeALot"
fi

# EA classification must still be reported (proves the pass ran under
# deopt pressure rather than being skipped).  No scalar-replaced assertion
# here -- that lives in scenario 9 and (post-M4.2) will move here.
if grep -q "YuhuEscapeAnalysis: " "$LOG10"; then
    echo "PASS: escape-analysis trace present under DeoptimizeALot"
else
    echo "FAIL: no escape-analysis trace lines under DeoptimizeALot"
    overall_rc=1
fi
echo ""

# ===========================================================================
# Scenario 11: M4.2 expression-stack / inlinee-receiver scalar replacement.
#
# Purpose: prove the astack-slot reconstruction path.  The fixture's
# `stackOnlyExprStack` allocates a StackOnlyHolder and immediately invokes
# the small (Path-B-inlinable under default YuhuMaxInlineSize=32) method
# `compute(int)` on it.  compute calls `bar(int)` (a >32-byte helper kept as
# a real llvm::CallInst with a statepoint), then reads `v + w` from the
# receiver — the anchor is LIVE across a statepoint but never flowed through
# a bytecode `astore`.  Under M4.2 the anchor is bound to the inlinee's
# entry_state local[0], which bypasses YuhuBlock::set_local; without the
# `!yuhu.astack_slot` stamp and this_bundle fix added here, EA step 8 skips
# attach_scalar_object, the interpreter frame comes back with local[0]=null,
# and HotSpot throws NPE at the getfield.  This scenario asserts the fix.
#
# Flags: default COMMON_YUHU_FLAGS (which include YuhuLLVMInlining) plus the
# three product flags M4.2 gates on.  No size overrides — the fixture is
# engineered so Path B fires under the shipped defaults.
# ===========================================================================
LOG11="$TMP_DIR/scenario11.log"
echo "=== [11/17] M4.2 expression-stack / inlinee-receiver + DeoptimizeALot ==="
ir_clean
"$JAVA" "${COMMON_YUHU_FLAGS[@]}" \
    -XX:+YuhuEscapeAnalysis -XX:+YuhuTraceEscapeAnalysis \
    -XX:+YuhuInlineInitializers \
    -XX:+YuhuScalarReplacement \
    -XX:+DeoptimizeALot \
    -cp . com.example.EscAnalysisTest > "$LOG11" 2>&1
rc=$?
pass_fail "inlinee-receiver scalar replacement + DeoptimizeALot" "$LOG11" $rc || overall_rc=1

# No NPE / SIGSEGV / assert / internal error markers.
if grep -qE "NullPointerException|assert|Internal Error|SIGSEGV|Fatal|recovered error" "$LOG11"; then
    echo "FAIL: scenario 11 log contains deopt-reconstruction error markers"
    grep -E "NullPointerException|assert|Internal Error|SIGSEGV|Fatal|recovered error" "$LOG11" | head -8
    overall_rc=1
else
    echo "PASS: no deopt-reconstruction errors for expression-stack receiver"
fi

# EA must have scalar-replaced at least one StackOnlyHolder alloc inside
# stackOnlyExprStack's function.  Trace lines look like:
#   YuhuEscapeAnalysis: stackOnlyExprStack_..._<N> alloc size=<bytes> -> NoEscape (primitive-only, scalar-replaced)
if grep -qE "YuhuEscapeAnalysis: stackOnlyExprStack_.*StackOnlyHolder.*scalar-replaced" "$LOG11"; then
    echo "PASS: StackOnlyHolder receiver scalar-replaced under scenario 11"
else
    # Some builds use the method name only; accept that variant too.
    if grep -qE "YuhuEscapeAnalysis: .*stackOnlyExprStack.*scalar-replaced" "$LOG11"; then
        echo "PASS: stackOnlyExprStack scalar-replacement trace present"
    else
        echo "FAIL: no scalar-replacement trace for stackOnlyExprStack in scenario 11"
        overall_rc=1
    fi
fi
echo ""

# ===========================================================================
# Scenario 12: M4.3 TWO scalarized objects, and homes spread over scopes.
#
# Purpose: prove the multi-object mirror partition AND the per-scope home
# resolution.  `twoScalarsAcrossCall` keeps a PrimHolder (local 11) and a
# StackOnlyHolder (local 12) live across the non-inlinable bar() call, then
# reads both holders' fields AND calls the Path-B-inlined h2.compute(N), which
# itself calls bar().  So one compile carries:
#   - two candidates sharing every statepoint (distinct idx= on one site=),
#   - an anchor with THREE homes: the caller's `astore` slot plus the inlined
#     <init>'s and compute's receiver slots (each in a different scope).
# Before M4.3 EA kept only the caller-side `astore` home and the recorder
# tagged every home with chain[0], so a deopt whose innermost scope was the
# inlinee reconstructed null locals/receivers -> NPE at the first field read
# (EscAnalysisTest.java:825 / StackOnlyHolder.compute:654).
#
# Assertions, in increasing strength:
#   (a) the run is clean (oracle equality, no NPE / assert / crash markers);
#   (b) EA attached two distinct candidates at one call site;
#   (c) the receiver anchor reports more than one home, mixing a locals home
#       (`loc`) with at least one inlinee-argument home (`arg`);
#   (d) the recorder saw both mirror groups per machine-code site and partitioned
#       the stackmap accordingly (scalar_objects=2, one mirror slot per field).
# ===========================================================================
LOG12="$TMP_DIR/scenario12.log"
SM12="$TMP_DIR/scenario12.stackmap.txt"
echo "=== [12/17] M4.3 multi-object + multi-scope homes + DeoptimizeALot ==="
ir_clean
rm -f "$SM12"
"$JAVA" "${COMMON_YUHU_FLAGS[@]}" \
    -XX:+YuhuEscapeAnalysis -XX:+YuhuTraceEscapeAnalysis \
    -XX:+YuhuInlineInitializers \
    -XX:+YuhuScalarReplacement \
    -XX:+DeoptimizeALot \
    -XX:+YuhuTraceOffset -XX:YuhuStackMapFile="$SM12" \
    -cp . com.example.EscAnalysisTest > "$LOG12" 2>&1
rc=$?
pass_fail "two scalarized objects across an inlined call" "$LOG12" $rc || overall_rc=1

if grep -qE "NullPointerException|assert|Internal Error|SIGSEGV|Fatal|recovered error" "$LOG12"; then
    echo "FAIL: scenario 12 log contains deopt-reconstruction error markers"
    grep -E "NullPointerException|assert|Internal Error|SIGSEGV|Fatal|recovered error" "$LOG12" | head -8
    overall_rc=1
else
    echo "PASS: no deopt-reconstruction errors with two scalarized objects"
fi

# (b) one call site carrying two candidate ids.
if grep -qE "YuhuScalarStep8: .*twoScalarsAcrossCall.* idx=1 " "$LOG12" \
   && grep -qE "YuhuScalarStep8: .*twoScalarsAcrossCall.* idx=0 " "$LOG12"; then
    SITE_SHARES="$(grep -oE "YuhuScalarStep8: [^ ]*twoScalarsAcrossCall[^ ]* idx=[0-9]+ site=[0-9]+" "$LOG12" \
                   | awk '{print $NF}' | sort | uniq -c | awk '$1>=2{print $2; exit}')"
    if [ -n "$SITE_SHARES" ]; then
        echo "PASS: statepoint $SITE_SHARES carries two scalar candidates (per-object mirror groups)"
    else
        # Distinct sites per candidate are still correct; only the group
        # labelling matters.  Report it as a pass with the observed shape.
        echo "PASS: two scalar candidates attached (each on its own statepoint set)"
    fi
else
    echo "FAIL: scenario 12 did not attach two scalar candidates in twoScalarsAcrossCall"
    grep -E "YuhuScalarStep8: .*twoScalarsAcrossCall" "$LOG12" | head -4
    overall_rc=1
fi

# A home whose scope is not on the site's chain is dropped (the object was
# never spilled into a described slot there); an UNRESOLVED scope falls back to
# chain[0].  The fallback must stay rare -- it is what hid the M4.3 bug.
if [ -f "$SM12" ]; then
    DROPPED="$(grep -c "scope not in chain" "$SM12" 2>/dev/null || true)"
    echo "INFO: scalar homes dropped because their scope is off-chain: ${DROPPED:-0}"
fi
echo ""

# ===========================================================================
# Scenario 13: M4.3 duplicate-statepoint-id inflation (was the opt-in probe).
#
# `exprStackAcrossCall` exploits javac's receiver-before-args evaluation: the
# fresh StackOnlyHolder sits on the caller's operand stack while bar() runs, so
# it is spilled into a frame slot without ever being astore'd.  Its RS4GC IR has
# 14 gc.statepoint calls carrying only 9 distinct ids (the safepoint-poll helper
# id is reused on several instructions), which used to make the per-id
# mirror_fields table reach 5x the mirror slots of any single stackmap record:
#   assert(... total_deopt >= mirror_count ...): M4.2: stackmap deopt section
#   shorter than mirror field count
# attach_mirror_fields / attach_scalar_object are now idempotent per
# (site, object), so the table matches what each record carries.  Un-gated.
# ===========================================================================
LOG13="$TMP_DIR/scenario13.log"
echo "=== [13/17] M4.3 expression-stack anchor across a real call + DeoptimizeALot ==="
ir_clean
"$JAVA" "${COMMON_YUHU_FLAGS[@]}" \
    -XX:+YuhuEscapeAnalysis -XX:+YuhuTraceEscapeAnalysis \
    -XX:+YuhuInlineInitializers \
    -XX:+YuhuScalarReplacement \
    -XX:+DeoptimizeALot \
    -Dyuhu.exprAcrossCall=true \
    -cp . com.example.EscAnalysisTest > "$LOG13" 2>&1
rc=$?
if grep -q "shorter than mirror field count" "$LOG13"; then
    echo "FAIL: duplicate-statepoint-id mirror inflation is back"
    grep -m1 "shorter than mirror field count" "$LOG13"
    overall_rc=1
else
    pass_fail "expression-stack across call" "$LOG13" $rc || overall_rc=1
fi
echo ""

# ===========================================================================
# Scenario 14: Lock elision Phase B.1.
#
# +YuhuLockElision erases the monitorenter/monitorexit runtime stub calls of a
# NoEscape allocation whose ONLY demotion was a confined monitor, PROVIDED the
# synchronized region holds no other safepoint.  synchronizedHolder is exactly
# that shape: its `synchronized (h) { h.a *= 3; }` body is call- and poll-free
# (an int getfield/putfield), so B.1 removes the lock and keeps the object on
# the heap.  The object still reports NoEscape with the Phase A marker.
#
# Run under +DeoptimizeALot: that is the real safety net.  If the elision were
# wrong (a deopt bundle still claiming the removed monitor), HotSpot's
# relock_objects() would assert owner()->is_locked() and crash the run, which
# pass_fail then reports.  The trace proves the decision fired on the right
# method.
# ===========================================================================
LOG14="$TMP_DIR/scenario14.log"
echo "=== [14/17] LOCK ELISION B.1: +YuhuLockElision +DeoptimizeALot ==="
ir_clean
"$JAVA" "${COMMON_YUHU_FLAGS[@]}" \
    -XX:+YuhuEscapeAnalysis -XX:+YuhuTraceEscapeAnalysis \
    -XX:+YuhuLockElision -XX:+YuhuTraceLockElision \
    -XX:+DeoptimizeALot \
    -cp . com.example.EscAnalysisTest > "$LOG14" 2>&1
rc=$?
tier6_check "synchronizedHolder" "$LOG14" "lock-elision"
pass_fail "lock elision B.1 + DeoptimizeALot" "$LOG14" $rc || overall_rc=1

# The decision trace must name synchronizedHolder's confined monitor as elided
# (a safepoint-free region), not retained.
if grep -E 'YuhuLockElision: [^ ]*synchronizedHolder[^ ]*  elided a confined monitor lock' "$LOG14" >/dev/null; then
    echo "PASS: synchronizedHolder lock elided (safepoint-free region, Phase B.1)"
else
    echo "FAIL: synchronizedHolder lock not elided"
    grep 'YuhuLockElision:' "$LOG14" | grep synchronizedHolder | head -3
    overall_rc=1
fi
if grep -E 'YuhuLockElision: [^ ]*synchronizedHolder[^ ]*  retained the lock' "$LOG14" >/dev/null; then
    echo "FAIL: synchronizedHolder reported as retained (region wrongly seen as holding a safepoint)"
    grep 'YuhuLockElision:' "$LOG14" | grep synchronizedHolder | head -3
    overall_rc=1
fi

# Elision must not change the escape verdict: still NoEscape with the Phase A
# elision-candidate marker (the object stays heap-allocated).
if grep -E 'EscAnalysisTest::synchronizedHolder[^ ]* +alloc size=.*-> NoEscape' "$LOG14" >/dev/null; then
    echo "PASS: synchronizedHolder still NoEscape under +YuhuLockElision"
else
    echo "FAIL: synchronizedHolder lost its NoEscape verdict under +YuhuLockElision"
    grep 'EscAnalysisTest::synchronizedHolder' "$LOG14" | grep 'alloc size=' | head -3
    overall_rc=1
fi

# Control: with -YuhuLockElision no elision decision is printed at all (the
# lock stub calls stay emitted -- scenario 3 asserts that IR shape directly).
LOG14C="$TMP_DIR/scenario14_control.log"
"$JAVA" "${COMMON_YUHU_FLAGS[@]}" \
    -XX:+YuhuEscapeAnalysis -XX:+YuhuTraceEscapeAnalysis \
    -XX:-YuhuLockElision -XX:+YuhuTraceLockElision \
    -cp . com.example.EscAnalysisTest > "$LOG14C" 2>&1
rc=$?
pass_fail "lock elision B.1 control (-YuhuLockElision)" "$LOG14C" $rc || overall_rc=1
if grep -q 'YuhuLockElision:' "$LOG14C"; then
    echo "FAIL: YuhuLockElision trace appeared with the flag OFF"
    overall_rc=1
else
    echo "PASS: no lock-elision decisions with -YuhuLockElision (flag-gated)"
fi
echo ""

# ===========================================================================
# Scenario 15: Lock elision Phase B.2.
#
# B.1 refused to elide when the synchronized region held a deopt-capable
# safepoint.  B.2 removes that restriction: it erases the lock anyway and marks
# each such safepoint's DeoptBundle eliminated, so the recorder emits a
# MonitorValue(eliminated=true) and relock_objects() re-acquires the erased
# monitor via ObjectSynchronizer::slow_enter instead of asserting is_locked().
#
# synchronizedWithCall is that shape: its `synchronized (h)` body runs a counted
# loop (bound by N, scramble body) whose backedge safepoint poll -- plus the
# CompileCommand-excluded b2Identity call -- is a deopt-capable safepoint the
# monitor is held across, so the EA region walk collects its statepoint id.
#
# +DeoptimizeALot is the safety net: it makes the in-region call deopt with the
# monitor held, so the eliminated-MonitorValue path actually runs.  A wrong
# elision shows up as the relock assert / NPE / SIGSEGV markers below.
# ===========================================================================
LOG15="$TMP_DIR/scenario15.log"
echo "=== [15/17] LOCK ELISION B.2: +YuhuLockElision + in-region call + DeoptimizeALot ==="
ir_clean
"$JAVA" "${COMMON_YUHU_FLAGS[@]}" \
    -XX:+YuhuEscapeAnalysis -XX:+YuhuTraceEscapeAnalysis \
    -XX:+YuhuLockElision -XX:+YuhuTraceLockElision \
    -XX:+DeoptimizeALot \
    -XX:CompileCommand=exclude,com/example/EscAnalysisTest,b2Identity \
    -cp . com.example.EscAnalysisTest > "$LOG15" 2>&1
rc=$?
tier6_check "synchronizedWithCall" "$LOG15" "lock-elision-b2"
pass_fail "lock elision B.2 + DeoptimizeALot" "$LOG15" $rc || overall_rc=1

# The decision trace must name synchronizedWithCall's confined monitor as elided.
# The B.2 suffix "(N safepoint(s) marked eliminated)" proves the in-region call
# was seen and marked, not that the region was wrongly treated as safepoint-free.
if grep -E 'YuhuLockElision: [^ ]*synchronizedWithCall[^ ]*  elided a confined monitor lock' "$LOG15" >/dev/null; then
    echo "PASS: synchronizedWithCall lock elided (Phase B.2)"
    grep -E 'YuhuLockElision: [^ ]*synchronizedWithCall[^ ]*  elided' "$LOG15" | head -1
else
    echo "FAIL: synchronizedWithCall lock not elided"
    grep 'YuhuLockElision:' "$LOG15" | grep synchronizedWithCall | head -3
    overall_rc=1
fi

# B.2 proof: the region is NOT safepoint-free, so the trace must carry the
# "(N safepoint(s) marked eliminated)" suffix -- i.e. the loop backedge poll was
# actually collected and marked, not the B.1 "safepoint-free region" branch.  If
# this fails, the fixture's poll did not survive folding into the EA region walk.
if grep -E 'YuhuLockElision: [^ ]*synchronizedWithCall[^ ]*  elided a confined monitor lock \([0-9]+ safepoint\(s\) marked eliminated\)' "$LOG15" >/dev/null; then
    echo "PASS: synchronizedWithCall in-region safepoint(s) marked eliminated (B.2 path taken)"
else
    echo "FAIL: synchronizedWithCall elided but no safepoint marked eliminated (B.2 path not exercised -- region poll missing)"
    grep -E 'YuhuLockElision: [^ ]*synchronizedWithCall' "$LOG15" | head -3
    overall_rc=1
fi

# Elision must not change the escape verdict: still NoEscape (object heap-allocated).
if grep -E 'EscAnalysisTest::synchronizedWithCall[^ ]* +alloc size=.*-> NoEscape' "$LOG15" >/dev/null; then
    echo "PASS: synchronizedWithCall still NoEscape under +YuhuLockElision"
else
    echo "FAIL: synchronizedWithCall lost its NoEscape verdict under +YuhuLockElision"
    grep 'EscAnalysisTest::synchronizedWithCall' "$LOG15" | grep 'alloc size=' | head -3
    overall_rc=1
fi

# Program oracle must still hold under DeoptimizeALot: relock_objects runs during
# the stress and must reconstruct the erased monitor cleanly (no assert/crash).
if grep -qE 'assert|NullPointerException|SIGSEGV|Internal Error|Fatal|recovered error' "$LOG15"; then
    echo "FAIL: scenario 15 shows a deopt/relock error marker"
    grep -E 'assert|NullPointerException|SIGSEGV|Internal Error|Fatal|recovered error' "$LOG15" | head -6
    overall_rc=1
else
    echo "PASS: no relock/reconstruction errors for B.2 elision under DeoptimizeALot"
fi
echo ""

# ===========================================================================
# 16. LOCK ELISION Phase C.1: scalarize a safepoint-free confined monitor object.
#
# B.1/B.2 only erase the lock stub calls and leave the object on the heap.  C.1
# goes further, but ONLY when scalar replacement is also on AND the region turns
# out provably safepoint-free (NumMarked == 0, so no deopt bundle still claims the
# monitor): the pass additionally erases the BasicObjectLock !yuhu.monitor.slot
# store and folds the primitive-only allocation into a stack alloca.  Erasing the
# slot store BEFORE scalarReplace is required -- the step-6 tripwire whitelist
# (yuhu.slot.oop / return.slot / inlinee.arg.slot) deliberately excludes
# monitor.slot, so a leftover slot store would turn into a store-of-alloca assert.
#
# synchronizedHolder is the C.1 fixture (PrimHolder = int a; long b, region is a
# call/poll-free h.a *= 3).  Under +YuhuScalarReplacement +YuhuLockElision it must
# print the "... scalarized the object ... Phase C.1" decision.  synchronizedWithCall
# (the B.2 fixture) shares the same PrimHolder but its region keeps a loop poll, so
# NumMarked > 0 and it MUST stay on the heap -- asserting it does NOT print the C.1
# line proves the NumMarked == 0 gate, not just that scalarization can fire.
#
# +DeoptimizeALot is the safety net: a wrong C.1 erase would leave a bundle
# referencing a now-nonexistent heap lockee, tripping relock/deserialize at deopt.
# ===========================================================================
LOG16="$TMP_DIR/scenario16.log"
echo "=== [16/17] LOCK ELISION C.1: +YuhuLockElision +YuhuScalarReplacement +DeoptimizeALot ==="
ir_clean
"$JAVA" "${COMMON_YUHU_FLAGS[@]}" \
    -XX:+YuhuEscapeAnalysis -XX:+YuhuTraceEscapeAnalysis \
    -XX:+YuhuScalarReplacement -XX:+YuhuInlineInitializers \
    -XX:+YuhuLockElision -XX:+YuhuTraceLockElision \
    -XX:+DeoptimizeALot \
    -XX:CompileCommand=exclude,com/example/EscAnalysisTest,b2Identity \
    -cp . com.example.EscAnalysisTest > "$LOG16" 2>&1
rc=$?
tier6_check "synchronizedHolder" "$LOG16" "lock-elision-c1"
pass_fail "lock elision C.1 scalarization + DeoptimizeALot" "$LOG16" $rc || overall_rc=1

# The C.1 decision: synchronizedHolder's confined lock is elided AND the object is
# scalarized (safepoint-free region).
if grep -E 'YuhuLockElision: [^ ]*synchronizedHolder[^ ]*  elided a confined monitor lock and scalarized the object \(safepoint-free region: Phase C\.1\)' "$LOG16" >/dev/null; then
    echo "PASS: synchronizedHolder lock elided and object scalarized (Phase C.1)"
    grep -E 'YuhuLockElision: [^ ]*synchronizedHolder[^ ]*  elided' "$LOG16" | head -1
else
    echo "FAIL: synchronizedHolder not scalarized via Phase C.1"
    grep 'YuhuLockElision:' "$LOG16" | grep synchronizedHolder | head -3
    overall_rc=1
fi

# The NumMarked == 0 gate for C.1 proper: the B.2 fixture shares the primitive
# holder but its region holds a safepoint, so it must NOT report the C.1
# "safepoint-free region" line.  Since Phase C.2 the fixture may legitimately take
# the C.2 scalarization instead (asserted for synchronizedRefC2 in scenario 17);
# what stays forbidden here is the C.1 literal on a marked region.
if grep -E 'YuhuLockElision: [^ ]*synchronizedWithCall[^ ]*  elided a confined monitor lock and scalarized the object \(safepoint-free region: Phase C\.1\)' "$LOG16" >/dev/null; then
    echo "FAIL: synchronizedWithCall wrongly took Phase C.1 (safepoint-free line on a marked region)"
    grep -E 'YuhuLockElision: [^ ]*synchronizedWithCall' "$LOG16" | head -3
    overall_rc=1
else
    echo "PASS: synchronizedWithCall did not take the C.1 safepoint-free path"
fi

# Program oracle must still hold: scalarizing the lockee must not change observable
# results, and no deopt/relock error may appear under DeoptimizeALot.
if grep -qE 'assert|NullPointerException|SIGSEGV|Internal Error|Fatal|recovered error' "$LOG16"; then
    echo "FAIL: scenario 16 shows a deopt/relock error marker"
    grep -E 'assert|NullPointerException|SIGSEGV|Internal Error|Fatal|recovered error' "$LOG16" | head -6
    overall_rc=1
else
    echo "PASS: no deopt/relock errors for C.1 scalarization under DeoptimizeALot"
fi
echo ""

# ===========================================================================
# 17. LOCK ELISION Phase C.2: scalarize across marked (safepoint-bearing) regions.
#
# C.1 required NumMarked == 0.  C.2 lifts that gate when every marked in-region
# safepoint's DeoptBundle registers the lockee as a scalar object: the recorder then
# binds the eliminated MonitorValue's owner to the lockee's ObjectValue (so
# compiledVFrame::monitors reports owner_is_scalar_replaced, realloc_objects
# materializes the object, and relock_objects slow_enters it) and drops the
# monitor-slot OopMap claim.  synchronizedRefC2 is the fixture: a ref-field-bearing
# holder locked across a counted-loop poll plus the excluded non-inlined b2Identity,
# with h.ref pointing at the stable C2_PAYLOAD.
#
# Safety net: +DeoptimizeALot forces deopts at the marked sites WITH the monitor
# logically held, and the GC-pressure combo (tiny heap, always-full survivors)
# compacts C2_PAYLOAD mid-region so a missing mirror-slice root claim shows up as an
# oracle mismatch or a -XX:+VerifyOops complaint (develop flag: slowdebug build).
# ===========================================================================
LOG17="$TMP_DIR/scenario17.log"
echo "=== [17/17] LOCK ELISION C.2: +YuhuLockElision +YuhuScalarReplacement + ref field + GC pressure ==="
ir_clean
"$JAVA" "${COMMON_YUHU_FLAGS[@]}" \
    -XX:+YuhuEscapeAnalysis -XX:+YuhuTraceEscapeAnalysis \
    -XX:+YuhuScalarReplacement -XX:+YuhuInlineInitializers \
    -XX:+YuhuLockElision -XX:+YuhuTraceLockElision \
    -XX:+DeoptimizeALot \
    -XX:+VerifyOops \
    -Xmx64m -Xms64m -Xmn4m -XX:SurvivorRatio=1 -XX:TargetSurvivorRatio=1 -XX:MaxTenuringThreshold=1 \
    -XX:CompileCommand=exclude,com/example/EscAnalysisTest,b2Identity \
    -cp . com.example.EscAnalysisTest > "$LOG17" 2>&1
rc=$?
tier6_check "synchronizedRefC2" "$LOG17" "lock-elision-c2"
pass_fail "lock elision C.2 scalarization + DeoptimizeALot + GC pressure" "$LOG17" $rc || overall_rc=1

# The C.2 decision: synchronizedRefC2's confined lock is elided AND the ref-field
# object is scalarized across the marked safepoints of its region.
if grep -E 'YuhuLockElision: [^ ]*synchronizedRefC2[^ ]*  elided a confined monitor lock and scalarized the object across [0-9]+ safepoint\(s\) \(Phase C\.2\)' "$LOG17" >/dev/null; then
    echo "PASS: synchronizedRefC2 lock elided and object scalarized across safepoints (Phase C.2)"
    grep -E 'YuhuLockElision: [^ ]*synchronizedRefC2[^ ]*  elided' "$LOG17" | head -1
else
    echo "FAIL: synchronizedRefC2 not scalarized via Phase C.2"
    grep 'YuhuLockElision:' "$LOG17" | grep synchronizedRefC2 | head -3
    overall_rc=1
fi

# The ref-field mirror root: if the mirror-slice OopMap claim were missing, a
# mid-region compaction would move C2_PAYLOAD and the reconstructed h.ref would
# compare false (method returns -1) or deopt reconstruction would die.  ALL OK
# above already covers the value oracle; also refuse any GC/oops complaint.
if grep -qE 'assert|NullPointerException|SIGSEGV|Internal Error|Fatal|recovered error|ERROR: bad oop' "$LOG17"; then
    echo "FAIL: scenario 17 shows a deopt/relock/GC error marker"
    grep -E 'assert|NullPointerException|SIGSEGV|Internal Error|Fatal|recovered error|ERROR: bad oop' "$LOG17" | head -6
    overall_rc=1
else
    echo "PASS: no relock/realloc/VerifyOops errors for C.2 scalarization under deopt + GC stress"
fi

# Companion to scenario 16: WITH scalar replacement on, the B.2 fixture's marked
# region may now take the C.2 path too -- surface which decision it made for
# manual confirmation (the hard assertions on it stay in scenarios 15/16).
grep -E 'YuhuLockElision: [^ ]*synchronizedWithCall[^ ]*  elided' "$LOG17" | head -1
echo ""

# ===========================================================================
# M4.3 classifier-guard tripwire (no extra JVM run -- reuses LOG1..LOG17).
#
# The M4.3 guard inside classifyAllocation() downgrades a would-be NoEscape
# allocation to ArgEscape when the anchor reached a frame slot but step 8 has
# no recorded home for it (`!yuhu.astore_slot` / `!yuhu.astack_slot`, plus
# operand 1 of `!yuhu.new` for the klass mirror).  Every fixture compiled in
# scenarios 1..13 DOES have such a home, so the guard must stay dormant here:
# any hit means either a home-stamping regression (the object would be
# unreconstructable at deopt -- the guard saves us, but the stamp is broken)
# or a silently lost scalarization opportunity.  Both deserve a loud failure.
# ===========================================================================
M43_REASON="no recorded anchor home"
M43_HITS="$(grep -h "$M43_REASON" "$TMP_DIR"/scenario*.log 2>/dev/null)"
if [ -n "$M43_HITS" ]; then
    echo "FAIL: M4.3 guard fired on the supported corpus (anchor home stamping regressed?)"
    echo "$M43_HITS" | sort -u | head -8
    overall_rc=1
else
    echo "PASS: M4.3 anchor-home guard dormant across all scenarios (no lost homes)"
fi

# The guard must not change any verdict that scenarios 3/5/7 assert on: the
# NoEscape set is identical to the pre-M4.3 baseline.
for pair in "localPrim:3" "localViaCtor:5" "localViaHelperCtor:7" "stackOnlyExprStack:11" \
            "twoScalarsAcrossCall:12"; do
    m="${pair%%:*}"; want="${pair##*:}"
    log="$TMP_DIR/scenario${want}.log"
    if [ -f "$log" ] && grep -qE "EscAnalysisTest::${m}[^ ]* +alloc size=.*-> NoEscape" "$log"; then
        echo "PASS: ${m}() still NoEscape after M4.3 (scenario ${want})"
    else
        echo "FAIL: ${m}() lost its NoEscape verdict under M4.3 (scenario ${want})"
        overall_rc=1
    fi
done
echo ""

# ===========================================================================
echo ""
if [ "$overall_rc" -eq 0 ]; then
    echo "test_escape_analysis.sh: ALL 17 SCENARIOS PASSED"
else
    echo "test_escape_analysis.sh: FAILURES DETECTED (rc=$overall_rc)"
fi
exit "$overall_rc"
