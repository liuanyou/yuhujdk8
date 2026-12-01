#!/bin/bash
# Yuhu tier-6 per-loop-pass proof test (YuhuLoopOptimization).
#
# test_looptimization.sh proves the loop-pass GROUP is entered (LoopRotate's
# .lr.ph label on LoopOptTest).  This suite goes further: fixture
# LoopOptPassesTest gives each of the four tier-6 passes work it cannot
# refuse, and every pass is asserted INDIVIDUALLY on dumped RS4GC IR:
#
#   1. LoopRotate      run():    >=1 ".lr.ph:" label (rotated preheader,
#                                 e.g. bci_37.lr.ph) — absent in control.
#   2. IndVarSimplify  run():    "indvars.iv" SSA names appear — LLVM emits
#                                 them ONLY inside SimplifyIndVar; the Yuhu
#                                 builder never names anything indvars.*
#   3. LICM            run():    the invariant mul chain "base*base*3+base"
#                                 ("mul i32 %..., 3") sits in entry:/preheader
#                                 (line < loop header bci_37) in test, inside
#                                 the loop body (bci_37) in control.
#   4. LoopUnroll      runUnroll(): the constant-trip-4 j-loop disappears —
#                                 control keeps "icmp ... 4" + a loop-header
#                                 "phi i32"; test has 0 of each and 4 unrolled
#                                 statepoint tokens instead.
#
# runUnroll is a separate method ON PURPOSE: run() is OSR-compiled and an
# OSR-nested inner loop never gets a provable trip count (SCEV sees j coming
# from the OSR buffer).  runUnroll is promoted by invocation count, so the
# non-OSR tier-6 compile gives SCEV the exact trip count 4.
#
# Scenarios: [1] stock baseline, [2] control -YuhuLoopOptimization (no
# fingerprints), [3] test +YuhuLoopOptimization (all four fingerprints),
# [4] +DeoptimizeALot churn.
#
# NOTE: A former "[5] TieredStopAtLevel=5 negative control" scenario was
# removed intentionally.  The yuhu_comp_level(M)==6 gate in runGCPasses() is
# deliberately disabled so the loop-pass group fires at any tier, which makes
# the crash easier to reproduce (reaching tier-6 organically is slow).  Tier-5
# therefore shows the same fingerprints as tier-6 and cannot act as a
# suppression control.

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
rm -f com/example/LoopOptPassesTest*.class
"$JAVAC" com/example/LoopOptPassesTest.java || { echo "javac failed"; exit 1; }

TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"; find "$SCRIPT_DIR" -maxdepth 1 -name "_tmp_yuhu_ir_*LoopOptPasses*" -delete 2>/dev/null' EXIT

# ---------------------------------------------------------------------------
# Shared Yuhu flag set (same as test_looptimization.sh).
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

ir_glob() {
    local meth="$1"
    find "$SCRIPT_DIR" -maxdepth 1 -type f \
        -name "_tmp_yuhu_ir_RS4GC_*LoopOptPassesTest__${meth}_t*.ll" 2>/dev/null
}

wipe_ir() {
    while IFS= read -r f; do rm -f "$f"; done < <(ir_glob 'run')
    while IFS= read -r f; do rm -f "$f"; done < <(ir_glob 'runUnroll')
}

# grep -c prints "0" AND exits 1 on no match; swallow the exit, never append
# a second 0 via || echo (that yields "0\n0" and breaks -eq comparisons).
count_in() {
    local pat="$1"; local file="$2"
    if [ -z "$file" ] || [ ! -f "$file" ]; then
        echo "0"; return
    fi
    local result
    result=$(grep -cE "$pat" "$file" 2>/dev/null) || true
    echo "${result:-0}"
}

# The j-loop trip test as emitted by the builder: tier form varies —
#   "j+1 < 4"  ->  icmp slt i32 %j, 4
#   "j+1 > 3"  ->  icmp sgt i32 %j+1, 3   (seen at tier 5)
# Both prove the loop survived; LoopUnroll deletes it entirely.
LOOP_TEST='icmp (slt i32 %.+, 4|sgt i32 %.+, 3)$'

# First tier-6 (non-OSR, highest sequence suffix) IR file for a method,
# picked from a dump DIRECTORY (files are moved out of SCRIPT_DIR).
pick_dir_ir() {
    local dir="$1"; local meth="$2"
    find "$dir" -name "*__${meth}_t*.ll" 2>/dev/null | sort | tail -1
}

pass_fail() {
    local tag="$1"; local log="$2"; local rc="$3"
    if grep -q "LoopOptPassesTest: ALL OK" "$log" && [ "$rc" -eq 0 ]; then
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
"$JAVA" -cp . com.example.LoopOptPassesTest > "$LOG1" 2>&1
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
# Expect: tier-6 compiles run() and runUnroll(); NO pass fingerprints.
# ===========================================================================
LOG2="$TMP_DIR/scenario2.log"
IR2_DIR="$TMP_DIR/ir_off"
mkdir -p "$IR2_DIR"
echo "=== [2/4] CONTROL: -YuhuLoopOptimization ==="
wipe_ir
"$JAVA" "${COMMON_YUHU_FLAGS[@]}" -XX:-YuhuLoopOptimization \
    -cp . com.example.LoopOptPassesTest > "$LOG2" 2>&1
rc=$?
while IFS= read -r f; do mv -f "$f" "$IR2_DIR/" 2>/dev/null; done < <(ir_glob 'run')
while IFS= read -r f; do mv -f "$f" "$IR2_DIR/" 2>/dev/null; done < <(ir_glob 'runUnroll')
pass_fail "loop passes off (control)" "$LOG2" $rc || overall_rc=1

for m in run runUnroll; do
    if grep -qE " 6[[:space:]].*com\.example\.LoopOptPassesTest::${m}( |\$|%)" "$LOG2"; then
        echo "PASS: ${m}() compiled at tier-6 (control)"
    else
        echo "FAIL: ${m}() never reached tier-6 (control)"
        grep -E "LoopOptPassesTest::${m}" "$LOG2" | head -5
        overall_rc=1
    fi
done

CTRL_RUN_IR=$(pick_dir_ir "$IR2_DIR" 'run')
CTRL_UNR_IR=$(pick_dir_ir "$IR2_DIR" 'runUnroll')
if [ -z "$CTRL_RUN_IR" ] || [ -z "$CTRL_UNR_IR" ]; then
    echo "FAIL: no run()/runUnroll() IR captured from control run"
    overall_rc=1
else
    C_LRPH=$(cat $(find "$IR2_DIR" -name "*__run_t*.ll") | grep -cE '\.lr\.ph:' || true)
    C_IV=$(count_in 'indvars\.iv' "$CTRL_RUN_IR")
    C_ICMP4=$(count_in "$LOOP_TEST" "$CTRL_UNR_IR")
    C_PHI=$(count_in 'phi i32' "$CTRL_UNR_IR")
    # Control keeps the invariant mul INSIDE the loop: line > bci_37: label.
    C_MUL_LINE=$(grep -nE 'mul i32 %.+, 3$' "$CTRL_RUN_IR" | head -1 | cut -d: -f1)
    C_HDR_LINE=$(grep -nE '^bci_37:' "$CTRL_RUN_IR" | head -1 | cut -d: -f1)
    C_LICM_OK=0
    if [ -n "$C_MUL_LINE" ] && [ -n "$C_HDR_LINE" ] && [ "$C_MUL_LINE" -gt "$C_HDR_LINE" ]; then
        C_LICM_OK=1
    fi
    # Control must KEEP the unroll-target loop: icmp-4 and header phi present.
    if [ "${C_LRPH:-0}" -eq 0 ] && [ "$C_IV" -eq 0 ] && [ "$C_ICMP4" -ge 1 ] && [ "$C_PHI" -ge 1 ] && [ "$C_LICM_OK" -eq 1 ]; then
        echo "PASS: control IR shows no fingerprints, j-loop intact (icmp4=$C_ICMP4, phi=$C_PHI), mul inside loop (line $C_MUL_LINE > hdr $C_HDR_LINE)"
    else
        echo "FAIL: control IR unexpected (lr.ph=$C_LRPH indvars=$C_IV icmp4=$C_ICMP4 phi=$C_PHI licm_ok=$C_LICM_OK mul=${C_MUL_LINE:-none}/hdr=${C_HDR_LINE:-none})"
        overall_rc=1
    fi
fi
echo ""

# ===========================================================================
# Scenario 3: TEST — +YuhuLoopOptimization.  All four per-pass assertions.
# ===========================================================================
LOG3="$TMP_DIR/scenario3.log"
IR3_DIR="$TMP_DIR/ir_on"
mkdir -p "$IR3_DIR"
echo "=== [3/4] TEST: +YuhuLoopOptimization ==="
wipe_ir
"$JAVA" "${COMMON_YUHU_FLAGS[@]}" -XX:+YuhuLoopOptimization \
    -cp . com.example.LoopOptPassesTest > "$LOG3" 2>&1
rc=$?
while IFS= read -r f; do mv -f "$f" "$IR3_DIR/" 2>/dev/null; done < <(ir_glob 'run')
while IFS= read -r f; do mv -f "$f" "$IR3_DIR/" 2>/dev/null; done < <(ir_glob 'runUnroll')
pass_fail "loop passes on (test)" "$LOG3" $rc || overall_rc=1

for m in run runUnroll; do
    if grep -qE " 6[[:space:]].*com\.example\.LoopOptPassesTest::${m}( |\$|%)" "$LOG3"; then
        echo "PASS: ${m}() compiled at tier-6 (test)"
    else
        echo "FAIL: ${m}() never reached tier-6 (test)"
        grep -E "LoopOptPassesTest::${m}" "$LOG3" | head -5
        overall_rc=1
    fi
done

TEST_RUN_IR=$(pick_dir_ir "$IR3_DIR" 'run')
TEST_UNR_IR=$(pick_dir_ir "$IR3_DIR" 'runUnroll')
if [ -z "$TEST_RUN_IR" ] || [ -z "$TEST_UNR_IR" ]; then
    echo "FAIL: no run()/runUnroll() IR captured from test run"
    overall_rc=1
else
    # --- Pass 1: LoopRotate — .lr.ph preheader label in run() IR ----------
    T_LRPH=$(cat $(find "$IR3_DIR" -name "*__run_t*.ll") | grep -cE '\.lr\.ph:' || true)
    if [ "${T_LRPH:-0}" -ge 1 ]; then
        echo "PASS: LoopRotate — $T_LRPH .lr.ph label(s) in run() IR"
        grep -h '\.lr\.ph:' $(find "$IR3_DIR" -name "*__run_t*.ll") | head -2
    else
        echo "FAIL: LoopRotate — no .lr.ph labels in run() IR"
        overall_rc=1
    fi

    # --- Pass 2: IndVarSimplify — indvars.iv SSA names in run() IR --------
    T_IV=$(count_in 'indvars\.iv' "$TEST_RUN_IR")
    if [ "$T_IV" -ge 1 ]; then
        echo "PASS: IndVarSimplify — $T_IV indvars.* SSA value(s) in run() IR"
        grep -E 'indvars\.iv' "$TEST_RUN_IR" | head -2
    else
        echo "FAIL: IndVarSimplify — no indvars.iv names in run() IR"
        overall_rc=1
    fi

    # --- Pass 3: LICM — invariant mul chain hoisted out of the loop -------
    # "mul i32 %..., 3" must appear BEFORE the loop header bci_37 (i.e. in
    # entry:/preheader — .lr.ph or LoopSimplify form, either is fine), while
    # control keeps it inside the body, i.e. AFTER the bci_37: label line.
    MUL_LINE=$(grep -nE 'mul i32 %.+, 3$' "$TEST_RUN_IR" | head -1 | cut -d: -f1)
    HDR_LINE=$(grep -nE '^bci_37:' "$TEST_RUN_IR" | head -1 | cut -d: -f1)
    if [ -n "$MUL_LINE" ] && [ -n "$HDR_LINE" ] && [ "$MUL_LINE" -lt "$HDR_LINE" ]; then
        echo "PASS: LICM — invariant 'mul ..., 3' at line $MUL_LINE, before loop header bci_37 (line $HDR_LINE)"
    else
        echo "FAIL: LICM — invariant mul not hoisted (mul_line=${MUL_LINE:-none}, hdr_line=${HDR_LINE:-none})"
        overall_rc=1
    fi

    # --- Pass 4: LoopUnroll — j-loop dismantled in runUnroll() IR ---------
    U_ICMP4=$(count_in "$LOOP_TEST" "$TEST_UNR_IR")
    U_PHI=$(count_in 'phi i32' "$TEST_UNR_IR")
    U_TOKENS=$(count_in 'statepoint_token' "$TEST_UNR_IR")
    if [ "$U_ICMP4" -eq 0 ] && [ "$U_PHI" -eq 0 ] && [ "$U_TOKENS" -ge 4 ]; then
        echo "PASS: LoopUnroll — j-loop gone from runUnroll() IR (no icmp-4, no header phi, $U_TOKENS unrolled statepoint tokens)"
    else
        echo "FAIL: LoopUnroll — runUnroll() IR still looped (icmp4=$U_ICMP4 phi=$U_PHI tokens=$U_TOKENS)"
        overall_rc=1
    fi
fi

# Oracle equality: both arms print ALL OK.
if grep -q "ALL OK" "$LOG2" && grep -q "ALL OK" "$LOG3"; then
    echo "PASS: oracle equality (both arms print LoopOptPassesTest: ALL OK)"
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
    -cp . com.example.LoopOptPassesTest > "$LOG4" 2>&1
rc=$?
pass_fail "loop passes + DeoptimizeALot" "$LOG4" $rc || overall_rc=1
echo ""

# ===========================================================================
echo ""
if [ "$overall_rc" -eq 0 ]; then
    echo "test_looptimization_passes.sh: ALL SCENARIOS PASSED"
else
    echo "test_looptimization_passes.sh: FAILURES DETECTED (rc=$overall_rc)"
fi
exit "$overall_rc"
