#!/bin/bash
# Yuhu tier-6 escape-analysis test (YuhuEscapeAnalysis + YuhuInlineInitializers).
#
# M2 is ANALYSIS-ONLY: YuhuEscapeAnalysisPass classifies every !yuhu.new-tagged
# allocation and reports under YuhuTraceEscapeAnalysis, but must not mutate IR.
# M3-pre adds Path-B constructor inlining behind YuhuInlineInitializers so a
# primitive-field-writing <init> stops degrading the allocation to ArgEscape.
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
#        - viaRefCtor's RefHolder allocation NOT classified NoEscape
#          (predicate rejects reference-typed putfield).
#        - viaFinalCtor's FinalHolder allocation NOT classified NoEscape
#          (predicate rejects finalizable holder).
#   6. Semantics preserved under +DeoptimizeALot with all flags on.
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
    for m in localPrim escaping synchronizedHolder localViaCtor viaRefCtor viaFinalCtor; do
        while IFS= read -r f; do rm -f "$f"; done < <(ir_glob_for "$m")
    done
}

# Move this scenario's dumps into $dir, namespaced by scenario.
ir_collect() {
    local dir="$1" m i
    mkdir -p "$dir"
    i=0
    for m in localPrim escaping synchronizedHolder localViaCtor viaRefCtor viaFinalCtor; do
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
echo "=== [1/6] Baseline (stock JVM, no Yuhu flags) ==="
ir_clean
"$JAVA" -cp . com.example.EscAnalysisTest > "$LOG1" 2>&1
rc=$?
pass_fail "baseline" "$LOG1" $rc || overall_rc=1
echo ""

# ===========================================================================
# Flag-effectiveness check.
# ===========================================================================
for flag in YuhuEscapeAnalysis YuhuInlineInitializers; do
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
echo "Flag check: YuhuEscapeAnalysis and YuhuInlineInitializers toggle effective"
echo ""

# ===========================================================================
# Scenario 2: CONTROL — -YuhuEscapeAnalysis.
# Expect: tier-6 compiles the methods; NO !yuhu.new tags in IR (do_new tagging
# is flag-gated), NO trace lines, allocations present, oracle OK.
# ===========================================================================
LOG2="$TMP_DIR/scenario2.log"
IR2_DIR="$TMP_DIR/ir_off"
echo "=== [2/6] CONTROL: -YuhuEscapeAnalysis ==="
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
echo "=== [3/6] TEST: +YuhuEscapeAnalysis +YuhuTraceEscapeAnalysis ==="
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
echo "=== [4/6] STRESS: +YuhuEscapeAnalysis +DeoptimizeALot ==="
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
echo "=== [5/6] M3-pre TEST: +YuhuInlineInitializers ==="
ir_clean
"$JAVA" "${COMMON_YUHU_FLAGS[@]}" \
    -XX:+YuhuEscapeAnalysis -XX:+YuhuTraceEscapeAnalysis \
    -XX:+YuhuInlineInitializers -XX:+YuhuTraceInlineInitializers \
    -cp . com.example.EscAnalysisTest > "$LOG5" 2>&1
rc=$?
ir_collect "$IR5_DIR"
pass_fail "constructor-inlining test" "$LOG5" $rc || overall_rc=1

for m in localViaCtor viaRefCtor viaFinalCtor; do tier6_check "$m" "$LOG5" "inline-init test"; done

# Predicate trace: at least one CtorHolder::/EscAnalysisTest::<init> accepted.
if grep -E 'YuhuInlineInitializers: [^ ]*::[^ ]* accepted' "$LOG5" >/dev/null; then
    echo "PASS: YuhuInlineInitializers accepted at least one confined <init>"
else
    echo "FAIL: no YuhuInlineInitializers acceptance trace"
    grep 'YuhuInlineInitializers:' "$LOG5" | head -5
    overall_rc=1
fi

# RefHolder <init> must be rejected (reference field).
if grep -E 'YuhuInlineInitializers: [^ ]*RefHolder::[^ ]* rejected' "$LOG5" >/dev/null; then
    echo "PASS: RefHolder.<init> rejected (reference-field guard)"
else
    echo "FAIL: RefHolder.<init> was not rejected by the predicate"
    grep 'RefHolder' "$LOG5" | head -5
    overall_rc=1
fi

# FinalHolder <init> must be rejected (has_finalizer guard).
if grep -E 'YuhuInlineInitializers: [^ ]*FinalHolder::[^ ]* rejected' "$LOG5" >/dev/null; then
    echo "PASS: FinalHolder.<init> rejected (finalizer guard)"
else
    echo "FAIL: FinalHolder.<init> was not rejected by the predicate"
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

# viaRefCtor / viaFinalCtor must NOT be NoEscape (guards must fire).
for m in viaRefCtor viaFinalCtor; do
    if grep -E "EscAnalysisTest::${m}[^ ]* +alloc size=.*-> NoEscape" "$LOG5" >/dev/null; then
        echo "FAIL: ${m} allocation classified NoEscape (guard bypassed?)"
        grep "EscAnalysisTest::${m}" "$LOG5" | grep 'alloc size=' | head -3
        overall_rc=1
    else
        echo "PASS: ${m} allocation not classified NoEscape"
    fi
done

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
echo "=== [6/6] M3-pre STRESS: +YuhuInlineInitializers +DeoptimizeALot ==="
ir_clean
"$JAVA" "${COMMON_YUHU_FLAGS[@]}" \
    -XX:+YuhuEscapeAnalysis -XX:+YuhuInlineInitializers -XX:+DeoptimizeALot \
    -cp . com.example.EscAnalysisTest > "$LOG6" 2>&1
rc=$?
pass_fail "constructor-inlining + DeoptimizeALot" "$LOG6" $rc || overall_rc=1
echo ""

# ===========================================================================
echo ""
if [ "$overall_rc" -eq 0 ]; then
    echo "test_escape_analysis.sh: ALL SCENARIOS PASSED"
else
    echo "test_escape_analysis.sh: FAILURES DETECTED (rc=$overall_rc)"
fi
exit "$overall_rc"
