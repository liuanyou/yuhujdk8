#!/bin/bash
# Yuhu tier-6 escape-analysis test (YuhuEscapeAnalysis, milestone M2).
#
# M2 is ANALYSIS-ONLY: YuhuEscapeAnalysisPass classifies every !yuhu.new-tagged
# allocation and reports under YuhuTraceEscapeAnalysis, but must not mutate IR.
# This script verifies:
#   1. The flag toggles (product flag effective both ways).
#   2. CONTROL (-YuhuEscapeAnalysis): no tags in IR, no trace, oracle OK.
#   3. TEST (+YuhuEscapeAnalysis +YuhuTraceEscapeAnalysis):
#        - do_new tagged the anchors (M1): !yuhu.new present in dumped IR.
#        - verdicts: localPrim -> NoEscape (primitives-only, confined; frame
#                    decache spills are recoverable-local, not escapes),
#                    escaping  -> GlobalEscape (putstatic sink),
#                    synchronizedHolder -> NOT NoEscape (runtime locker call).
#        - allocations still present: entry dumps keep the fast_object phi and
#          RS4GC dumps keep gc.statepoint calls -- classification changed nothing.
#   4. Semantics preserved under +DeoptimizeALot.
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
    for m in localPrim escaping synchronizedHolder; do
        while IFS= read -r f; do rm -f "$f"; done < <(ir_glob_for "$m")
    done
}

# Move this scenario's dumps into $dir, namespaced by scenario.
ir_collect() {
    local dir="$1" m i
    mkdir -p "$dir"
    i=0
    for m in localPrim escaping synchronizedHolder; do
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
echo "=== [1/4] Baseline (stock JVM, no Yuhu flags) ==="
ir_clean
"$JAVA" -cp . com.example.EscAnalysisTest > "$LOG1" 2>&1
rc=$?
pass_fail "baseline" "$LOG1" $rc || overall_rc=1
echo ""

# ===========================================================================
# Flag-effectiveness check.
# ===========================================================================
for want in false true; do
    [ "$want" = false ] && sign=- || sign=+
    "$JAVA" "${COMMON_YUHU_FLAGS[@]}" "-XX:${sign}YuhuEscapeAnalysis" \
        -XX:+PrintFlagsFinal -version 2>&1 \
        | grep -E 'YuhuEscapeAnalysis[[:space:]]+:?=' > "$TMP_DIR/flags_$want.log"
    if ! grep -qE "YuhuEscapeAnalysis[[:space:]]+:?=[[:space:]]+$want" "$TMP_DIR/flags_$want.log"; then
        echo "FAIL: YuhuEscapeAnalysis did not take effective value $want:"
        cat "$TMP_DIR/flags_$want.log"
        exit 1
    fi
done
echo "Flag check: YuhuEscapeAnalysis toggles confirmed effective"
echo ""

# ===========================================================================
# Scenario 2: CONTROL — -YuhuEscapeAnalysis.
# Expect: tier-6 compiles the methods; NO !yuhu.new tags in IR (do_new tagging
# is flag-gated), NO trace lines, allocations present, oracle OK.
# ===========================================================================
LOG2="$TMP_DIR/scenario2.log"
IR2_DIR="$TMP_DIR/ir_off"
echo "=== [2/4] CONTROL: -YuhuEscapeAnalysis ==="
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
echo "=== [3/4] TEST: +YuhuEscapeAnalysis +YuhuTraceEscapeAnalysis ==="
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
echo "=== [4/4] STRESS: +YuhuEscapeAnalysis +DeoptimizeALot ==="
ir_clean
"$JAVA" "${COMMON_YUHU_FLAGS[@]}" -XX:+YuhuEscapeAnalysis -XX:+DeoptimizeALot \
    -cp . com.example.EscAnalysisTest > "$LOG4" 2>&1
rc=$?
pass_fail "escape-analysis + DeoptimizeALot" "$LOG4" $rc || overall_rc=1
echo ""

# ===========================================================================
echo ""
if [ "$overall_rc" -eq 0 ]; then
    echo "test_escape_analysis.sh: ALL SCENARIOS PASSED"
else
    echo "test_escape_analysis.sh: FAILURES DETECTED (rc=$overall_rc)"
fi
exit "$overall_rc"
