#!/bin/bash
# Yuhu tier-6 LLVM loop-optimization test (YuhuLoopOptimization).
#
# Verifies that the loop-optimization passes:
#   1. Are gated on YuhuLoopOptimization (flag-ON/OFF discriminates).
#   2. Produce .lr.ph block labels in tier-6 IR when ON.
#      LoopRotatePass names the preheader it creates "<header>.lr.ph".
#      Yuhu's IR builder never produces .lr.ph labels, so their presence
#      label presence is the structural proof the passes ran.
#   3. Preserve numerical semantics (oracle equality).
#   4. Survive DeoptimizeALot churn.
#
# NOTE: A former "tier-5 negative control" scenario was removed intentionally.
# The yuhu_comp_level(M)==6 gate in runGCPasses() is deliberately disabled so
# the loop-pass group fires at any tier, which makes the crash far easier to
# reproduce (reaching tier-6 organically is slow).  Because of that, tier-5
# does NOT suppress loop passes by design and cannot serve as a negative
# control -- its IR legitimately shows .lr.ph labels just like tier-6.
#
# IR discriminator:
#   - Control (-YuhuLoopOptimization): tier-6 IR for run() has ZERO
#     ".lr.ph:" block labels (LoopRotate's preheader suffix).
#   - Test (+YuhuLoopOptimization): tier-6 IR for run() has >= 1
#     ".lr.ph:" labels.  LoopRotation in LLVM 20 names the preheader it
#     creates "<header>.lr.ph" (loop-rotate preheader).  Yuhu's IR builder
#     never produces ".lr.ph" labels, so their presence is structural proof
#     that the loop-pass group ran.

set -u

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

# ---------------------------------------------------------------------------
# Locate the compiled JDK image (same probe as test_nullcast_profile.sh).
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
rm -f com/example/LoopOptTest*.class
"$JAVAC" com/example/LoopOptTest.java || { echo "javac failed"; exit 1; }

TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"; find "$SCRIPT_DIR" -maxdepth 1 -name "_tmp_yuhu_ir_*LoopOpt*" -delete 2>/dev/null' EXIT

# ---------------------------------------------------------------------------
# Shared Yuhu flag set.
# -BackgroundCompilation: makes IR-dump existence deterministic.
# LoopOptTest does NOT depend on interpreter-produced MDO data (no profile
# gate), so foreground compilation is safe here.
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

# glob helper: RS4GC IR files for LoopOptTest.run
ir_glob() {
    find "$SCRIPT_DIR" -maxdepth 1 -type f \
        -name '_tmp_yuhu_ir_RS4GC_*LoopOptTest__run_*.ll' 2>/dev/null
}

wipe_ir() {
    while IFS= read -r f; do rm -f "$f"; done < <(ir_glob)
}

# Pick the first (and likely only) tier-6 RS4GC IR file for run().
pick_ir() {
    local files
    files=$(ir_glob)
    if [ -z "$files" ]; then
        echo ""
        return
    fi
    echo "$files" | sort | head -1
}

# Count ".lr.ph:" block labels in an IR file (LoopRotate's preheader suffix).
# grep -c emits "0" to stdout even when it exits 1 (no match); we must NOT
# append a second "0" via || echo, which would make the result non-numeric.
count_preheaders() {
    local ir="$1"
    if [ -z "$ir" ] || [ ! -f "$ir" ]; then
        echo "0"
        return
    fi
    local result
    result=$(grep -c '\.lr\.ph:' "$ir" 2>/dev/null) || true
    echo "${result:-0}"
}

pass_fail() {
    local tag="$1"; local log="$2"; local rc="$3"
    if grep -q "LoopOptTest: ALL OK" "$log" && [ "$rc" -eq 0 ]; then
        echo "PASS: $tag"
        return 0
    else
        echo "FAIL: $tag (exit=$rc)"
        tail -40 "$log"
        return 1
    fi
}

overall_rc=0

# ===========================================================================
# Scenario 1: stock JVM baseline — fixture oracle self-consistent.
# ===========================================================================
LOG1="$TMP_DIR/scenario1.log"
echo "=== [1/4] Baseline (stock JVM, no Yuhu flags) ==="
wipe_ir
"$JAVA" -cp . com.example.LoopOptTest > "$LOG1" 2>&1
rc=$?
pass_fail "baseline" "$LOG1" $rc || overall_rc=1
echo ""

# ===========================================================================
# Verify YuhuLoopOptimization flag toggles effectively.
# ===========================================================================
for want in false true; do
    [ "$want" = false ] && sign=- || sign=+
    "$JAVA" "${COMMON_YUHU_FLAGS[@]}" "-XX:${sign}YuhuLoopOptimization" \
        -XX:+PrintFlagsFinal -version 2>&1 \
        | grep -E 'YuhuLoopOptimization[[:space:]]+:?=' > "$TMP_DIR/flags_$want.log"
    if ! grep -qE "YuhuLoopOptimization[[:space:]]+:?=[[:space:]]+$want" "$TMP_DIR/flags_$want.log"; then
        echo "FAIL: YuhuLoopOptimization did not take effective value $want:"
        cat "$TMP_DIR/flags_$want.log"
        exit 1
    fi
done
echo "Flag check: YuhuLoopOptimization toggles confirmed effective"
echo ""

# ===========================================================================
# Scenario 2: CONTROL — -YuhuLoopOptimization.
# Expect: tier-6 compiles run(); ZERO .lr.ph labels in IR.
# ===========================================================================
LOG2="$TMP_DIR/scenario2.log"
IR2_DIR="$TMP_DIR/ir_off"
mkdir -p "$IR2_DIR"
echo "=== [2/4] CONTROL: -YuhuLoopOptimization ==="
wipe_ir
"$JAVA" "${COMMON_YUHU_FLAGS[@]}" -XX:-YuhuLoopOptimization \
    -cp . com.example.LoopOptTest > "$LOG2" 2>&1
rc=$?
while IFS= read -r f; do mv -f "$f" "$IR2_DIR/" 2>/dev/null; done < <(ir_glob)
pass_fail "loop-optimization off (control)" "$LOG2" $rc || overall_rc=1

# Tier-6 non-vacuity: run() must have compiled at level 6.
if grep -qE ' 6[[:space:]].*com\.example\.LoopOptTest::run' "$LOG2"; then
    echo "PASS: run() compiled at tier-6 (control)"
else
    echo "FAIL: run() never reached tier-6 (control)"
    grep -E 'LoopOptTest::run' "$LOG2" | head -5
    overall_rc=1
fi

# Control IR: MUST have zero .lr.ph labels (loop passes disabled).
CTRL_IR=$(find "$IR2_DIR" -name '*.ll' | sort | head -1)
if [ -z "$CTRL_IR" ]; then
    echo "FAIL: no IR files captured from control run"
    overall_rc=1
else
    CTRL_PRE=$(count_preheaders "$CTRL_IR")
    if [ "$CTRL_PRE" -eq 0 ]; then
        echo "PASS: control IR has 0 .lr.ph labels (loop passes inactive)"
    else
        echo "FAIL: control IR unexpectedly has .lr.ph labels (count=$CTRL_PRE)"
        grep -n '\.lr\.ph:' "$CTRL_IR" | head -5
        overall_rc=1
    fi
fi
echo ""

# ===========================================================================
# Scenario 3: TEST — +YuhuLoopOptimization.
# Expect: tier-6 compiles run(); >=1 .lr.ph labels in IR.
# ===========================================================================
LOG3="$TMP_DIR/scenario3.log"
IR3_DIR="$TMP_DIR/ir_on"
mkdir -p "$IR3_DIR"
echo "=== [3/4] TEST: +YuhuLoopOptimization ==="
wipe_ir
"$JAVA" "${COMMON_YUHU_FLAGS[@]}" -XX:+YuhuLoopOptimization \
    -cp . com.example.LoopOptTest > "$LOG3" 2>&1
rc=$?
while IFS= read -r f; do mv -f "$f" "$IR3_DIR/" 2>/dev/null; done < <(ir_glob)
pass_fail "loop-optimization on (test)" "$LOG3" $rc || overall_rc=1

# Tier-6 non-vacuity.
if grep -qE ' 6[[:space:]].*com\.example\.LoopOptTest::run' "$LOG3"; then
    echo "PASS: run() compiled at tier-6 (test)"
else
    echo "FAIL: run() never reached tier-6 (test)"
    grep -E 'LoopOptTest::run' "$LOG3" | head -5
    overall_rc=1
fi

# Test IR: MUST have at least one .lr.ph label (LoopRotate fired).
TEST_IR=$(find "$IR3_DIR" -name '*.ll' | sort | head -1)
if [ -z "$TEST_IR" ]; then
    echo "FAIL: no IR files captured from test run"
    overall_rc=1
else
    TEST_PRE=$(count_preheaders "$TEST_IR")
    if [ "$TEST_PRE" -ge 1 ]; then
        echo "PASS: test IR has $TEST_PRE .lr.ph label(s) — loop passes fired"
        grep -n '\.lr\.ph:' "$TEST_IR"
    else
        echo "FAIL: test IR has 0 .lr.ph labels — loop passes did not fire"
        overall_rc=1
    fi
fi

# Oracle equality: both runs print ALL OK.
if grep -q "ALL OK" "$LOG2" && grep -q "ALL OK" "$LOG3"; then
    echo "PASS: oracle equality (both arms print LoopOptTest: ALL OK)"
else
    echo "FAIL: at least one arm did not print ALL OK"
    overall_rc=1
fi
echo ""

# ===========================================================================
# Scenario 4: +YuhuLoopOptimization +DeoptimizeALot stress.
# Loop passes must be semantically transparent under forced deopt churn.
# ===========================================================================
LOG4="$TMP_DIR/scenario4.log"
echo "=== [4/4] STRESS: +YuhuLoopOptimization +DeoptimizeALot ==="
wipe_ir
"$JAVA" "${COMMON_YUHU_FLAGS[@]}" -XX:+YuhuLoopOptimization -XX:+DeoptimizeALot \
    -cp . com.example.LoopOptTest > "$LOG4" 2>&1
rc=$?
pass_fail "loop-optimization + DeoptimizeALot" "$LOG4" $rc || overall_rc=1
echo ""

# ===========================================================================
echo ""
if [ "$overall_rc" -eq 0 ]; then
    echo "test_looptimization.sh: ALL SCENARIOS PASSED"
else
    echo "test_looptimization.sh: FAILURES DETECTED (rc=$overall_rc)"
fi
exit "$overall_rc"
