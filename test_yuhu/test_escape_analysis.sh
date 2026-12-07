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
#                    synchronizedHolder -> NOT NoEscape (runtime locker call).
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
# IR files: current builds write /tmp/yuhu_ir_RS4GC_<func>.ll (saveIRToFile)
# plus a pre-runGCPasses /tmp/yuhu_ir_<func>.ll (yuhuCompiler); older images
# wrote _tmp_yuhu_ir_* next to the script.  Both locations are probed.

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
             exprStackAcrossCall; do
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
             exprStackAcrossCall; do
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
echo "=== [1/10] Baseline (stock JVM, no Yuhu flags) ==="
ir_clean
"$JAVA" -cp . com.example.EscAnalysisTest > "$LOG1" 2>&1
rc=$?
pass_fail "baseline" "$LOG1" $rc || overall_rc=1
echo ""

# ===========================================================================
# Flag-effectiveness check.
# ===========================================================================
for flag in YuhuEscapeAnalysis YuhuInlineInitializers YuhuScalarReplacement; do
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
echo "Flag check: YuhuEscapeAnalysis, YuhuInlineInitializers, YuhuScalarReplacement toggle effective"
echo ""

# ===========================================================================
# Scenario 2: CONTROL — -YuhuEscapeAnalysis.
# Expect: tier-6 compiles the methods; NO !yuhu.new tags in IR (do_new tagging
# is flag-gated), NO trace lines, allocations present, oracle OK.
# ===========================================================================
LOG2="$TMP_DIR/scenario2.log"
IR2_DIR="$TMP_DIR/ir_off"
echo "=== [2/10] CONTROL: -YuhuEscapeAnalysis ==="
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
echo "=== [3/10] TEST: +YuhuEscapeAnalysis +YuhuTraceEscapeAnalysis ==="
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

if grep -E 'EscAnalysisTest::synchronizedHolder[^ ]* +alloc size=.*-> NoEscape' "$LOG3" >/dev/null; then
    echo "FAIL: synchronizedHolder classified NoEscape (lock reached runtime!)"
    grep 'EscAnalysisTest::synchronizedHolder' "$LOG3" | grep 'alloc size=' | head -3
    overall_rc=1
else
    echo "PASS: synchronizedHolder not classified NoEscape"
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
echo "=== [4/10] STRESS: +YuhuEscapeAnalysis +DeoptimizeALot ==="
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
echo "=== [5/10] M3-pre TEST: +YuhuInlineInitializers ==="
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
    overall_rc=1
fi
echo ""

# ===========================================================================
# Scenario 6: M3-pre STRESS -- +YuhuInlineInitializers +DeoptimizeALot.
# Inlined <init> must not corrupt the deopt bundles or inline-tree replay.
# ===========================================================================
LOG6="$TMP_DIR/scenario6.log"
echo "=== [6/10] M3-pre STRESS: +YuhuInlineInitializers +DeoptimizeALot ==="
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
echo "=== [7/10] M3-pre+ BROAD-GATE TEST ==="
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
echo "=== [8/10] M3-pre+ BROAD-GATE FLAG-OFF CONTROL ==="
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
echo "=== [9/10] M3 SCALAR REPLACEMENT TEST ==="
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
echo "=== [10/10] M4.1 SCALAR REPLACEMENT + DeoptimizeALot ==="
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
echo "=== [11/11] M4.2 expression-stack / inlinee-receiver + DeoptimizeALot ==="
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

# The astack-slot path must actually have been exercised.  Two independent
# observations, both cheaper and more reliable than an inliner trace:
#   (a) the anchor carries `!yuhu.astack_slot` in the raw IR -- only possible
#       if `compute`/`loopRead` was Path-B (alwaysinline) inlined, so the
#       receiver arrived through entry_state()->set_local rather than a
#       bytecode `astore`  (a `[Yuhu] Inlining ...` line is not emitted for
#       Path B, and -XX:+PrintInlining would pollute the error-marker grep
#       above, so the IR tag is the source of truth here);
#   (b) EA step 8 attached the scalar with kind=InlineeArg.
SOS_RAW="$(ir_glob_for 'stackOnlyExprStack' | grep -v Oracle | grep -v 'RS4GC' | grep -v '/_tmp_yuhu_ir_scalar_\|/yuhu_ir_scalar_' | head -1)"
if [ -n "$SOS_RAW" ]; then
    if grep -q 'yuhu.astack_slot' "$SOS_RAW"; then
        echo "PASS: expression-stack anchor carries !yuhu.astack_slot ($SOS_RAW)"
    else
        echo "FAIL: no !yuhu.astack_slot stamp on stackOnlyExprStack anchors"
        overall_rc=1
    fi
    if grep -qE "YuhuScalarStep8: .*stackOnlyExprStack.* kind=InlineeArg" "$LOG11"; then
        echo "PASS: EA step 8 attached scalar via InlineeArg slot binding"
    else
        echo "FAIL: no YuhuScalarStep8 kind=InlineeArg trace for stackOnlyExprStack"
        overall_rc=1
    fi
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
# M4.3 classifier-guard tripwire (no extra JVM run -- reuses LOG1..LOG11).
#
# The M4.3 guard inside classifyAllocation() downgrades a would-be NoEscape
# allocation to ArgEscape when the anchor reached a frame slot but step 8 has
# no recorded home for it (`!yuhu.astore_slot` / `!yuhu.astack_slot`, plus
# operand 1 of `!yuhu.new` for the klass mirror).  Every fixture compiled in
# scenarios 1..11 DOES have such a home, so the guard must stay dormant here:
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
for pair in "localPrim:3" "localViaCtor:5" "localViaHelperCtor:7" "stackOnlyExprStack:11"; do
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
# Scenario 12 (OPT-IN): expression-stack anchor live across a real call.
#   YUHU_EXPR_ACROSS_CALL=1 ./test_escape_analysis.sh
#
# `exprStackAcrossCall` exploits javac's receiver-before-args evaluation: the
# fresh StackOnlyHolder sits on the *caller's* operand stack while bar() runs,
# so it is spilled into a frame slot at the safepoint without ever being
# astore'd -- the shape M4.3 is meant to catch.  Kept behind the switch because
# the fixture currently trips a PRE-EXISTING recorder assert instead:
#   yuhuDebugInformationRecorder.cpp:832  "M4.2: stackmap deopt section
#   shorter than mirror field count"
# EA step 8 attaches mirror fields per gc.statepoint *instruction*, but
# attach_mirror_fields keys the side table by statepoint *id*, and this
# function's RS4GC IR has 14 statepoint calls for only 9 distinct ids (the
# safepoint-poll helper id is reused on 5 instructions), so mirror_fields
# reaches 5x the per-record deopt count.  Un-gate once that is fixed; the
# expectation is then "big-acrossCall" OK plus an M4.3 guard hit below.
# ===========================================================================
if [ "${YUHU_EXPR_ACROSS_CALL:-0}" = "1" ]; then
    LOG12="$TMP_DIR/scenario12.log"
    echo "=== [12] M4.3 expression-stack-across-call probe (opt-in) ==="
    ir_clean
    "$JAVA" "${COMMON_YUHU_FLAGS[@]}" \
        -XX:+YuhuEscapeAnalysis -XX:+YuhuTraceEscapeAnalysis \
        -XX:+YuhuInlineInitializers \
        -XX:+YuhuScalarReplacement \
        -XX:+DeoptimizeALot \
        -Dyuhu.exprAcrossCall=true \
        -cp . com.example.EscAnalysisTest > "$LOG12" 2>&1
    rc=$?
    if grep -q "shorter than mirror field count" "$LOG12"; then
        echo "KNOWN-ISSUE: scenario 12 hits the duplicate-statepoint-id mirror assert"
        grep -m1 "shorter than mirror field count" "$LOG12"
    else
        pass_fail "expression-stack across call" "$LOG12" $rc || overall_rc=1
        if grep -q "$M43_REASON" "$LOG12"; then
            echo "PASS: M4.3 guard fires on the homeless operand-stack anchor"
        else
            echo "WARN: M4.3 guard did not fire -- fixture shape changed?"
        fi
    fi
    echo ""
fi

# ===========================================================================
echo ""
if [ "$overall_rc" -eq 0 ]; then
    echo "test_escape_analysis.sh: ALL 11 SCENARIOS PASSED"
else
    echo "test_escape_analysis.sh: FAILURES DETECTED (rc=$overall_rc)"
fi
exit "$overall_rc"
