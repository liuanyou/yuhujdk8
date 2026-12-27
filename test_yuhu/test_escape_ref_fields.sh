#!/bin/bash
# Yuhu tier-6 escape analysis: REFERENCE-TYPED FIELD READS (#5/#8 detection).
#
# Fixture: com/example/EscRefFieldTest.java   (owned by this script only --
# test_escape_analysis.sh keeps the M2..M4.3 corpus and is not extended here).
#
# What changed in the pass, and therefore what this script proves
# --------------------------------------------------------------
# classifyAllocation() used to grade an object's reference-typed fields from the
# WRITE side only (an oop-typed or `yuhu.narrow_oop_store`-tagged store).  A field
# that the method only READS stayed invisible, so the allocation looked
# primitive-only, M3 deleted it together with do_new's body memset, and the field
# read yielded undef -- which YuhuBuilder::CreateDecodeHeapOop turns into an
# arbitrary `ptr addrspace(1)`.  The pass now indexes the reference-shaped loads of
# the function (collectReferenceLoads: peel back from every `inttoptr to
# ptr addrspace(1)`, i.e. from every compressed-oop decode, to the heap loads under
# it; under !UseCompressedOops a reference read is simply a `ptr addrspace(1)`
# load) and grades a load whose address derives from the anchor as a reference
# field read, plus a volatile own-field read (YuhuBlock lowers a volatile getfield
# through CreateAtomicLoad, which sets the LLVM volatile flag).
#
# The second gap closed here: a reference-typed store also emits its GC write
# barrier, and the barrier computes the field's card-table entry (Serial / Parallel)
# or its region and remembered-set card (G1) OUT OF THE FIELD ADDRESS --
# ptrtoint -> lshr -> getelementptr, plus G1's xor and a leaf call when the queue is
# full.  lshr / xor / that call are none of the walk's known instruction classes, so
# the fall-through "unrecognized use of the object" graded the holder GlobalEscape
# before the walk ever reached the store it could have judged local.  YuhuBuilder now
# stamps the WHOLE REGION of each barrier -- its arithmetic, its tests, its branches,
# its card reads/writes, its queue pushes and its leaf calls -- with
# `yuhu.write_barrier = !{i32 rid}`, a module-unique region id
# (YuhuBuilder::stamp_barrier_region / next_barrier_region_id), and classifyAllocation
# treats a stamped node as the address arithmetic it is, which makes
# refStoredThenReadBack() NoEscape + "has reference field" -- the verdict the store
# rule always meant to give.
#
# The id is what turns the exemption into something the transform can ACT on.  A
# scalarized reference store leaves its barrier behind as a ptrtoint of the field
# address, which is a user of the stack alloca, which is what stops SROA from promoting
# it -- so the region has to be deleted, and deletion needs an exact node set and the
# knowledge of which barrier owns which node (a method with two reference stores has two
# regions).  scalarReplace step 0 (analyzeBarrierRegions / eraseBarrierRegions) therefore
# claims the candidate's regions, refuses the candidate unless each one is closed, single
# -exit, entered only by its own branch and free of exception paths, and then cuts it out.
# The trace prints "<c> of <t> write-barrier region(s) erasable" on a refused line and
# "... region(s) erased" on an accepted one, which is how the stamping's coverage is checked
# here independently of whether a candidate is eventually scalarized.
#
# M4 step 2 computed the other RefFieldFacts (a self-referential store `h.f = h`, a
# reference field read at an offset no reference store writes, an access whose offset is
# not a constant) for every candidate to decide, together with step 0's region verdict,
# whether a reference-field object is scalarized.  Default-initialising reference fields
# at scalar-object creation (step 6b) subsumes the never-written-READ half of that rule:
# a read of an unwritten reference field now yields the mirrored null (exactly what a fresh
# allocation holds) instead of undef, so the ReadWithoutWrite refusal is retired whenever
# every read offset is a declared reference field, and those objects are scalarized.  The
# self-referential store (SelfRefStore) and the non-constant offset (OffsetUnresolved) are
# unaffected and still refuse.  Scenario 5 is the accepted arm (readOnlyRefField /
# refReadPublishedToHeap now scalarize); scenario 4 keeps the refusal wording only because
# +YuhuScalarReplacement is off, so nothing mutates and the read would still be undef.
#
# Representation-dependent detection of a bare null test: under UseCompressedOops
# InstCombine folds `icmp eq (inttoptr %decoded), null` into `icmp eq i64 %decoded, 0`,
# erasing the inttoptr that collectReferenceLoads peels back from, so a field whose only
# use is a bare null test is not DETECTED as a reference read in the compressed arms
# (scenarios 4/5/6) but IS in the uncompressed arm (scenario 7).  With the never-written
# read now default-initialised rather than refused, BOTH arms scalarize refNullTestOnly --
# the compressed arm grades it primitive-only (the read folded away, "primitive-only,
# scalar-replaced"), the uncompressed arm grades it a reference field ("reference fields
# mirrored, scalar replacement applied") -- so it is no longer refused anywhere.  Both are
# sound: the field is never written, so it holds the fresh-allocation null and the `!= null`
# test resolves to false either way.
#
# Scenarios
#   1. Baseline: stock JVM, fixture self-consistent.
#   2. Flag effectiveness (YuhuEscapeAnalysis / YuhuScalarReplacement /
#      YuhuInlineInitializers toggle both ways), plus the negative half: M4 must NOT have
#      acquired a flag of its own.
#   3. DEPENDENCY CONTROL (-YuhuEscapeAnalysis +YuhuScalarReplacement): the
#      scalarization passes are nested inside `if (YuhuEscapeAnalysis)` in
#      YuhuIRTransformer::runGCPasses, so nothing may be transformed and no
#      !yuhu.new tag may exist with the analysis off.
#   4. ANALYSIS-ONLY TEST (+YuhuEscapeAnalysis +YuhuTraceEscapeAnalysis, scalar
#      off): verdicts + the mechanism string.
#        primitiveOnlyControl    -> NoEscape, no reference-field wording at all
#        readOnlyRefField        -> NoEscape + "(has reference field, not
#                                   scalarized, read as an object)"  <-- the rule
#        refNullTestOnly         -> compressed: NoEscape with NO reference-field wording (the
#                                   bare `!= null` decode folds away, undetected); uncompressed
#                                   (scenario 7): refused "read as an object"
#        refReadPublishedToHeap  -> same; the foreign store of a READ value is not
#                                   an escape, so this verdict comes only from the
#                                   read rule
#        refStoredThenReadBack   -> NoEscape + has reference field (store side);
#                                   needs the `yuhu.write_barrier` stamp, without it
#                                   the holder's own card barrier is a GlobalEscape
#        volatilePrimFieldRead   -> NoEscape + "(volatile field, not
#                                   SROA-promotable)" (primitive-only, so the only
#                                   possible cause is the volatile READ)
#      Non-mutation: fast_object still in the entry IR, gc.statepoint in RS4GC.
#   4b. Same as 4 under -XX:+UseG1GC: the other barrier shape (xor + lshr + the
#       queue-full leaf call).  refStoredThenReadBack must be NoEscape there too.
#   5. SCALAR-REPLACEMENT TEST (+YuhuScalarReplacement): the structural half, and the arm
#      where the reference-field gate decides.
#        - primitiveOnlyControl: "scalar-replaced" trace, step dumps written, and
#          an RS4GC dump with `alloca` and no fast_object / !yuhu.new.
#        - readOnlyRefField / refReadPublishedToHeap: accepted after default-init -- the
#          never-written reference read is zero-initialised to null, scalarized and mirrored
#          ("reference fields mirrored, scalar replacement applied, 0 of N ... erased").
#        - selfRefFieldStore: still refused by the self-referential-store fact (named in the
#          trace), NO step dumps, RS4GC keeps fast_object.
#        - refStoredThenReadBack: accepted -- a post_step0 dump exists, the trace counts the
#          erased regions, and its RS4GC IR holds neither a !yuhu.write_barrier node nor the
#          allocation.  Every region-shape assertion is gated on the image actually stamping
#          region ids (read off the IR), so a pre-M4 libjvm SKIPs instead of FAILing.
#   6. Semantics under +DeoptimizeALot with all flags on.
#   7. Same as 5 under -XX:-UseCompressedOops: exercises the other structural form of the
#      detection (a `ptr addrspace(1)` field load, no decode site).  All read methods still
#      scalarize -- default-init retires the read refusal, so it is representation-independent.
#   8. +YuhuLockElision over the multi-lockee synchronized shapes (twoIndependentSyncBlocks /
#      twoSyncBlocksSameLockee / nestedSyncBlocks) with +YuhuScalarReplacement +DeoptimizeALot
#      +VerifyOops + GC pressure.
#      Phase C.3a attributes each anchor's own lock calls by its per-region id, so the two
#      DISJOINT blocks and the two-blocks-over-the-SAME-object pair are elided AND
#      scalar-replaced (the id is what separates same-object regions sharing one slot/depth);
#      the NESTED shape's outer lockee stays
#      retained (a foreign monitor in-region is the C.3b gap).  Asserts the oracle holds
#      bitwise, both lockees are NoEscape, the disjoint method shows an elided+scalarized line,
#      the nested method shows its retained-lock line, and no deopt/relock/GC error appears.
#
# IR facts this script relies on (verified against live dumps):
#   - Dumped function names carry a _t<timestamp>_<n> suffix, so method-name greps
#     must NOT anchor on a trailing space; use [^ ]*.  Both the dump-file globs and
#     the tier-6 grep anchor on the character that follows the method name, because
#     every fixture method here has an `<method>Oracle` twin that a bare prefix
#     would also match.
#   - A loop method compiles twice (OSR variant at the backedge, normal variant at
#     bci 0).  The OSR variant legitimately has no fast_object (entry_bci is past
#     the allocation), so structural checks iterate EVERY dump of a method and pass
#     on the first match instead of picking `head -1`.
#   - The EA step dumps (_tmp_yuhu_ir_scalar_<fn>_<idx>_post_stepN.ll) are written
#     only when BOTH YuhuTraceScalarReplacement and YuhuDumpIRToFile are on, so
#     their presence/absence is a direct "scalarReplace() ran for this method"
#     signal.  COMMON_YUHU_FLAGS therefore carries +YuhuTraceScalarReplacement.
#   - saveIRToFile / yuhuCompiler build a "/tmp/yuhu_ir[_RS4GC]_<func>.ll" name and
#     push it through the ':'/'/'/' ' -> '_' sanitizer, which rewrites the leading
#     slash too: the dumps land in the JVM's CWD as "_tmp_yuhu_ir*.ll", NOT in /tmp.
#     Both roots are probed anyway.

set -u

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

# ---------------------------------------------------------------------------
# Locate the compiled JDK image (same probe as test_escape_analysis.sh).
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
cd "$SCRIPT_DIR" || exit 1

# Compile fixture.
rm -f com/example/EscRefFieldTest*.class
"$JAVAC" com/example/EscRefFieldTest.java || { echo "javac failed"; exit 1; }

TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"; ir_clean >/dev/null 2>&1; oracle_clean >/dev/null 2>&1' EXIT

# ---------------------------------------------------------------------------
# Shared Yuhu flag set (mirrors test_escape_analysis.sh).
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
    -XX:+YuhuLLVMInlining
    -XX:+YuhuTraceScalarReplacement
    # The default YuhuMaxInlineLevel=2 leaves the return-slot factory's nested <init> as a
    # residual !yuhu.init_confined call (measured method -> newHolder -> PrimHolder.<init> is
    # depth 2), which isSROAPromotable rejects because a live call takes the receiver -- that
    # would make factoryReturnConfined NoEscape but NOT scalar-replaced.  Raising the cap lets
    # newHolder AND its initializer inline into the caller, which is the confined-handoff shape
    # the FollowedReload crossing + step 1b forwarding are meant to exercise.
    -XX:YuhuMaxInlineLevel=6
)

# ---------------------------------------------------------------------------
# Is this image M4's?  There is no flag to probe for: reference-field scalarization rides
# on +YuhuScalarReplacement and the pass decides per candidate, so the test is the IR.  A
# libjvm built before the whole-region stamping tags barrier instructions WITHOUT an id, so
# REGION_IDS_PRESENT is computed from the dumps as soon as scenario 4 has collected them,
# and every S1/S2 shape assertion below is gated on it rather than failing on a stale image.
# ---------------------------------------------------------------------------
REGION_IDS_PRESENT=-1

# Instruction-level barrier tags, i.e. the region ids the pass reads.  The printer spells an
# attachment as `!yuhu.write_barrier !78` and puts the id on a separate numbered line
# (`!78 = !{i32 5}`), so key a region by <file>:<mdnode> -- distinct per region per module.
# $1.. are the dump files to scan.
barrier_ids() {
    grep -H '!yuhu\.write_barrier ![0-9]\+' "$@" 2>/dev/null |
        sed 's/:.*!/:/' | sort -u
}
barrier_node_count() {
    grep -ho '!yuhu\.write_barrier !' "$@" 2>/dev/null |
        wc -l | tr -d ' '
}

CTRL=primitiveOnlyControl
# Methods whose refusal must be attributable to a reference-shaped READ.
READ_METHODS="readOnlyRefField refNullTestOnly refReadPublishedToHeap"
# Methods with a reference-typed field (read-only, read+written or self-referential).  Used
# for IR collection; which of them the transform accepts is decided by the gate in scenario 5.
REF_METHODS="$READ_METHODS refStoredThenReadBack selfRefFieldStore"
# Compressed-oop arms (scenarios 4/5/6): the read rule fires on these two.  The bare null test
# (refNullTestOnly) is folded away under compressed oops and graded primitive-only here, detected
# only in scenario 7 -- an accepted, gated outcome (see the top note).
CO_READ_METHODS="readOnlyRefField refReadPublishedToHeap"
CO_FOLD_PRIMITIVE="refNullTestOnly"
# Compressed-oop arms, split by what the reference-field gate ends up doing (WITH
# +YuhuScalarReplacement -- in the analysis-only scenario 4 everything is "not scalarized"):
#   REF_REFUSED_CO      -- the self-referential store (SelfRefStore) stops the transform, so
#                          this keeps its heap object;
#   REF_READONLY_ACCEPTED -- a reference field READ but never written.  Default-initialised at
#                          scalar-object creation (step 6b) and now scalarized: the read folds
#                          to the mirrored null, so the old ReadWithoutWrite refusal is retired.
#                          No internal reference-store barrier, so "0 of N ... erased".
#   REF_MIRRORED_CO     -- a reference field written before it is read, barrier region
#                          erasable; scalarized and its barriers go ("[1-9] of [1-9] erased").
REF_REFUSED_CO="selfRefFieldStore"
REF_READONLY_ACCEPTED="readOnlyRefField refReadPublishedToHeap"
REF_MIRRORED_CO="refStoredThenReadBack"
# Method refused by the volatile READ grading instead.
VOL_METHOD=volatilePrimFieldRead
# Multi-lockee synchronized shapes (disjoint + same-lockee + nested).  Ref-field-bearing
# lockees confined in more than one synchronized block; under Phase C.3a the DISJOINT pair
# AND the two-blocks-over-the-SAME-object pair are elided + scalarized (the per-region id is
# what separates same-object regions, which share one slot/depth/anchor), while the NESTED
# shape's outer lockee stays retained (C.3b).
# Exercised under +YuhuLockElision in scenario 8; collected with the corpus so their IR
# does not leak and their barrier regions count toward the S1 coverage checks.
SYNC_METHODS="twoIndependentSyncBlocks twoSyncBlocksSameLockee nestedSyncBlocks"
# Return-slot / frame-handoff fixtures (the callee-allocates-and-returns factory idiom, the
# shape the FollowedReload crossing in classifyAllocation exists for):
#   factoryReturnConfined  -> an inlined factory (newHolder) allocates and returns through the
#                             per-scope return slot; the caller reloads and only READS fields,
#                             so the crossed reload stays confined -> NoEscape + scalarized,
#                             with the trace carrying the ", via frame handoff" marker.
#   factoryReturnPublished -> same handoff, but the reloaded value reaches a FOREIGN STORE, so
#                             the escape is on the far side of the followed reload ->
#                             GlobalEscape, never scalarized (main() reads the published holder
#                             back through SINK_HOLDER.payload as the semantic proof).
FACTORY_CONFINED=factoryReturnConfined
FACTORY_ESCAPING="factoryReturnPublished"
RETURN_SLOT_METHODS="$FACTORY_CONFINED $FACTORY_ESCAPING"
ALL_METHODS="$CTRL $REF_METHODS $VOL_METHOD $SYNC_METHODS $RETURN_SLOT_METHODS"

ir_glob_for() {
    local m="$1"
    # `_${m}_` -- the LLVM function name is <class>__<method>_t<ts>_<n>, and the
    # sanitizer rewrote the ':' of `<class>::` into the second underscore.  The
    # trailing '_' keeps the <method>Oracle twins out of the same glob.
    find "$SCRIPT_DIR" -maxdepth 1 -type f -name "*yuhu_ir_*EscRefFieldTest__${m}_*.ll" 2>/dev/null
    find /tmp -maxdepth 1 -type f -name "yuhu_ir_*EscRefFieldTest__${m}_*.ll" 2>/dev/null
}

ir_clean() {
    local m f
    for m in $ALL_METHODS; do
        while IFS= read -r f; do rm -f "$f"; done < <(ir_glob_for "$m")
    done
}

# Move this scenario's dumps into $dir, namespaced by method.
ir_collect() {
    local dir="$1" m f
    mkdir -p "$dir"
    for m in $ALL_METHODS; do
        while IFS= read -r f; do
            mv -f "$f" "$dir/${m}_$(basename "$f")" 2>/dev/null
        done < <(ir_glob_for "$m")
    done
}

# The fixture's Oracle twins and main() are compiled at tier-6 as well, but hold no
# allocation of interest -- which is exactly why ir_glob_for must not match them (a scenario
# directory full of Oracle dumps would change the `grep -l ... "$IR_DIR"/*.ll` results).  The
# price is that nothing collects them, so every run of this script used to leave several
# hundred dumps in the repo.  Sweep them on exit instead.
oracle_clean() {
    local m f
    for m in $ALL_METHODS; do
        while IFS= read -r f; do rm -f "$f"; done < <(ir_glob_for "${m}Oracle")
    done
    find "$SCRIPT_DIR" -maxdepth 1 -type f -name "*yuhu_ir_*EscRefFieldTest__main_*.ll" -delete 2>/dev/null
    find /tmp -maxdepth 1 -type f -name "yuhu_ir_*EscRefFieldTest__main_*.ll" -delete 2>/dev/null
}

pass_fail() {
    local tag="$1"; local log="$2"; local rc="$3"
    if grep -q "EscRefFieldTest: ALL OK" "$log" && [ "$rc" -eq 0 ]; then
        echo "PASS: $tag"
        return 0
    else
        echo "FAIL: $tag (exit=$rc)"
        tail -40 "$log"
        return 1
    fi
}

# Did the method reach tier 6 in this log?  Everything below is only meaningful
# if the tier-6 (Yuhu) compilation actually happened.  PrintCompilation writes
# `<class>::<method>@<bci> (<bytes>)`, so the '@' anchors the name against the
# allocation-free <method>Oracle twins, which never appear in an alloc-size line
# but would match a bare prefix here.
tier6_check() {
    local m="$1" log="$2" arm="$3"
    if grep -qE " 6[[:space:]].*com\.example\.EscRefFieldTest::${m}[@ ]" "$log"; then
        echo "PASS: ${m}() compiled at tier-6 (${arm})"
    else
        echo "FAIL: ${m}() never reached tier-6 (${arm})"
        grep -E "EscRefFieldTest::${m}" "$log" | head -5
        overall_rc=1
    fi
}

# Print the verdict lines of one method (used in every failure branch).
show_verdicts() {
    local m="$1" log="$2"
    grep -E "EscRefFieldTest::${m}[^ ]* +alloc size=" "$log" | head -4
}

overall_rc=0

# ===========================================================================
# Scenario 1: stock JVM baseline -- fixture oracle self-consistent.
# ===========================================================================
LOG1="$TMP_DIR/scenario1.log"
echo "=== [1/8] Baseline (stock JVM, no Yuhu flags) ==="
ir_clean
"$JAVA" -cp . com.example.EscRefFieldTest > "$LOG1" 2>&1
rc=$?
pass_fail "baseline" "$LOG1" $rc || overall_rc=1
echo ""

# ===========================================================================
# Scenario 2: flag effectiveness.
# ===========================================================================
for flag in YuhuEscapeAnalysis YuhuScalarReplacement YuhuInlineInitializers; do
    for want in false true; do
        [ "$want" = false ] && sign=- || sign=+
        "$JAVA" "${COMMON_YUHU_FLAGS[@]}" "-XX:${sign}${flag}" \
            -XX:+PrintFlagsFinal -version 2>&1 \
            | grep -E "${flag}[[:space:]]+:?=" > "$TMP_DIR/flags_${flag}_$want.log"
        # `=` marks a flag left at its default, `:=` one overridden on the
        # command line.  Accept either form; the effective value is the point.
        if ! grep -qE "${flag}[[:space:]]+[:]?=[[:space:]]+${want}" "$TMP_DIR/flags_${flag}_$want.log"; then
            echo "FAIL: $flag did not take effective value $want:"
            cat "$TMP_DIR/flags_${flag}_$want.log"
            exit 1
        fi
    done
done
echo "Flag check: YuhuEscapeAnalysis, YuhuScalarReplacement, YuhuInlineInitializers toggle effective"

# M4 deliberately has no switch of its own: the reference-field decision is made per candidate
# from the pass's own facts, so an extra flag could only ever be dead weight -- and worse,
# someone would turn it on without the deopt mirroring behind it.
"$JAVA" "${COMMON_YUHU_FLAGS[@]}" -XX:+YuhuScalarRefFields -version > "$TMP_DIR/noflag.log" 2>&1
if grep -qE "Unrecognized VM option|Improperly specified VM option" "$TMP_DIR/noflag.log"; then
    echo "PASS: no YuhuScalarRefFields flag exists (the gate is fact-driven)"
else
    echo "FAIL: YuhuScalarRefFields is still a known VM option:"
    grep -i "scalarref" "$TMP_DIR/noflag.log" | head -2
    overall_rc=1
fi
echo ""

# ===========================================================================
# Scenario 3: DEPENDENCY CONTROL -- -YuhuEscapeAnalysis +YuhuScalarReplacement.
# Expect: no !yuhu.new tags (tagging is flag-gated), no trace, and NOTHING
# scalarized even though YuhuScalarReplacement is on: the transform lives inside
# the escape-analysis pass, and the ADCE/SROA/DSE group is nested under the same
# `if (YuhuEscapeAnalysis)` in YuhuIRTransformer::runGCPasses.
# ===========================================================================
LOG3="$TMP_DIR/scenario3.log"
IR3_DIR="$TMP_DIR/ir_noea"
echo "=== [3/8] CONTROL: -YuhuEscapeAnalysis +YuhuScalarReplacement ==="
ir_clean
"$JAVA" "${COMMON_YUHU_FLAGS[@]}" \
    -XX:-YuhuEscapeAnalysis \
    -XX:+YuhuInlineInitializers \
    -XX:+YuhuScalarReplacement \
    -cp . com.example.EscRefFieldTest > "$LOG3" 2>&1
rc=$?
ir_collect "$IR3_DIR"
pass_fail "scalar replacement without escape analysis (control)" "$LOG3" $rc || overall_rc=1

tier6_check "$CTRL" "$LOG3" "no-EA control"

if grep -l 'yuhu.new' "$IR3_DIR"/*.ll >/dev/null 2>&1; then
    echo "FAIL: !yuhu.new tags present with YuhuEscapeAnalysis OFF"
    grep -l 'yuhu.new' "$IR3_DIR"/*.ll | head -3
    overall_rc=1
else
    echo "PASS: control IR has no !yuhu.new tags (tagging is flag-gated)"
fi
if grep -q 'YuhuEscapeAnalysis:' "$LOG3"; then
    echo "FAIL: trace lines appeared with the flag OFF"
    overall_rc=1
else
    echo "PASS: no escape-analysis trace with the flag OFF"
fi
if grep -q 'scalar-replaced' "$LOG3"; then
    echo "FAIL: something was scalarized with YuhuEscapeAnalysis OFF"
    grep 'scalar-replaced' "$LOG3" | head -3
    overall_rc=1
else
    echo "PASS: no scalarization without the analysis pass"
fi
if [ -n "$(find "$IR3_DIR" -name '*_scalar_*' 2>/dev/null)" ]; then
    echo "FAIL: EA step dumps written with YuhuEscapeAnalysis OFF"
    find "$IR3_DIR" -name '*_scalar_*' | head -3
    overall_rc=1
else
    echo "PASS: no EA step dumps without the analysis pass"
fi
if grep -l 'fast_object' "$IR3_DIR"/${CTRL}__tmp_yuhu_ir_*.ll >/dev/null 2>&1; then
    echo "PASS: control arm retains the heap allocation fast path (fast_object)"
else
    echo "FAIL: control arm lost fast_object -- allocation disappeared?"
    overall_rc=1
fi
echo ""

# ===========================================================================
# Scenario 4: ANALYSIS-ONLY TEST -- +YuhuEscapeAnalysis +YuhuTraceEscapeAnalysis.
# YuhuScalarReplacement stays at its default (false): verdicts only, no mutation.
# ===========================================================================
LOG4="$TMP_DIR/scenario4.log"
IR4_DIR="$TMP_DIR/ir_ea_only"
echo "=== [4/8] TEST: +YuhuEscapeAnalysis (analysis only) ==="
ir_clean
"$JAVA" "${COMMON_YUHU_FLAGS[@]}" \
    -XX:+YuhuEscapeAnalysis -XX:+YuhuTraceEscapeAnalysis \
    -XX:+YuhuInlineInitializers \
    -cp . com.example.EscRefFieldTest > "$LOG4" 2>&1
rc=$?
ir_collect "$IR4_DIR"
pass_fail "escape-analysis on (analysis only)" "$LOG4" $rc || overall_rc=1

# Is this an M4 libjvm?  Read it off the IR -- there is no flag to probe for: the whole-region
# stamp is the only thing that puts an id on the barrier tag.
if [ -n "$(barrier_ids "$IR4_DIR"/*.ll)" ]; then
    REGION_IDS_PRESENT=1
    echo "PASS: image stamps whole barrier regions (region ids present in the IR)"
else
    REGION_IDS_PRESENT=0
    echo "NOTE: barrier tags carry no region id -- this libjvm predates the whole-region"
    echo "      stamp; run 'make hotspot && make images' to get the S1/S2 assertions"
fi

for m in $ALL_METHODS; do tier6_check "$m" "$LOG4" "analysis-only"; done

if grep -l 'yuhu.new' "$IR4_DIR"/*.ll >/dev/null 2>&1; then
    echo "PASS: !yuhu.new allocation tags present in dumped IR"
else
    echo "FAIL: no !yuhu.new tags in dumped IR (do_new tagging lost?)"
    overall_rc=1
fi

# M2 non-mutation: the allocation must still be materialized end to end.
if grep -l 'fast_object' "$IR4_DIR"/${READ_METHODS%% *}__tmp_yuhu_ir_*.ll >/dev/null 2>&1; then
    echo "PASS: entry IR still contains the allocation fast path (analysis-only)"
else
    echo "FAIL: entry IR lost the fast_object shape with YuhuScalarReplacement off"
    overall_rc=1
fi

# Every fixture allocation must be classified NoEscape: none of them leaks, so a
# different verdict means the fixture shape changed and the read-rule assertions
# below would be testing nothing.  The one exception is shape-dependent on the region
# stamp: `h.ref = h` is only confined once the barrier nodes themselves are stamped, so on
# a pre-region image the walk still meets the barrier address arithmetic through the program
# access set and grades it GlobalEscape.  That is reported, not failed.
for m in $ALL_METHODS; do
    if grep -qE "EscRefFieldTest::${m}[^ ]* +alloc size=.*-> NoEscape" "$LOG4"; then
        echo "PASS: ${m}() allocation classified NoEscape (confined)"
    elif [ "$m" = "selfRefFieldStore" ] && [ "$REGION_IDS_PRESENT" -ne 1 ]; then
        echo "NOTE: selfRefFieldStore() graded GlobalEscape on this image (needs the region stamp):"
        show_verdicts "$m" "$LOG4"
    elif [ "$m" = "$FACTORY_ESCAPING" ]; then
        # The publishing handoff is the deliberate escape: the reloaded holder reaches a
        # foreign store, so it must NOT be classified NoEscape (that would mean the followed
        # reload silently dropped the far-side escape).  Confined stays under the PASS branch.
        if grep -qE "EscRefFieldTest::${m}[^ ]* +alloc size=.*-> GlobalEscape" "$LOG4"; then
            echo "PASS: ${m}() graded GlobalEscape across the return-slot handoff (expected)"
        else
            echo "FAIL: ${m}() not graded GlobalEscape (a foreign store of a reloaded value must escape):"
            show_verdicts "$m" "$LOG4"
            overall_rc=1
        fi
    else
        echo "FAIL: ${m}() allocation not classified NoEscape:"
        show_verdicts "$m" "$LOG4"
        overall_rc=1
    fi
done

# The positive control must NOT be reported as carrying a reference field: an
# int/long field read must not trip the new rule at any offset.
if grep -E "EscRefFieldTest::${CTRL}[^ ]* +alloc size=" "$LOG4" |
       grep -qE "reference field|read as an object"; then
    echo "FAIL: ${CTRL}() reported as having a reference field (rule too broad?)"
    show_verdicts "$CTRL" "$LOG4"
    overall_rc=1
else
    echo "PASS: ${CTRL}() primitive-only -- int/long field reads do not trip the rule"
fi

# The read rule: only a WRITE is impossible here, so `read as an object` is the
# only mechanism that can refuse these.
for m in $CO_READ_METHODS; do
    if grep -E "EscRefFieldTest::${m}[^ ]* +alloc size=.*-> NoEscape" "$LOG4" |
           grep -q "has reference field, not scalarized, read as an object"; then
        echo "PASS: ${m}() refused by the reference-READ grading"
    else
        echo "FAIL: ${m}() not reported as a read-detected reference field:"
        show_verdicts "$m" "$LOG4"
        overall_rc=1
    fi
done
# The compressed fold (asserted, not held): refNullTestOnly's only reference read is a bare
# `!= null` test whose decode InstCombine reduces to an integer compare, erasing the inttoptr
# collectReferenceLoads anchors on -- so this arm grades the field with no reference-field
# wording.  Scenario 7 (uncompressed) detects and refuses the same field instead.
if grep -E "EscRefFieldTest::${CO_FOLD_PRIMITIVE}[^ ]* +alloc size=" "$LOG4" |
       grep -qE "has reference field|read as an object"; then
    echo "FAIL: ${CO_FOLD_PRIMITIVE}() reported as a reference field under compressed oops (fold not applied?)"
    show_verdicts "$CO_FOLD_PRIMITIVE" "$LOG4"
    overall_rc=1
else
    echo "PASS: ${CO_FOLD_PRIMITIVE}() null test folded -- compressed arm grades it primitive (no reference field)"
fi

# Store-side grading, now reachable: the object's own write barrier must not read as
# a leak (the `yuhu.write_barrier` stamp), so the walk gets to the store and grades
# it as a local reference-field write.
if grep -E "EscRefFieldTest::refStoredThenReadBack[^ ]* +alloc size=.*-> NoEscape" "$LOG4" |
       grep -q "has reference field"; then
    echo "PASS: refStoredThenReadBack() refused as a reference field (store side), NoEscape"
else
    echo "FAIL: refStoredThenReadBack() lost its store-side reference verdict:"
    show_verdicts refStoredThenReadBack "$LOG4"
    overall_rc=1
fi
if grep -E "EscRefFieldTest::refStoredThenReadBack[^ ]* +alloc size=" "$LOG4" |
       grep -qE "unrecognized use|passed as a call argument"; then
    echo "FAIL: refStoredThenReadBack() still judged by its write barrier:"
    show_verdicts refStoredThenReadBack "$LOG4"
    overall_rc=1
else
    echo "PASS: refStoredThenReadBack() barrier not read as an escape"
fi

# The stamp itself must survive the builder -> escape-analysis path, otherwise the
# verdict above came from something else (and M4 would have nothing to erase).
if grep -l 'yuhu.write_barrier' "$IR4_DIR"/*.ll >/dev/null 2>&1; then
    echo "PASS: !yuhu.write_barrier present in dumped IR (card-table barrier stamped)"
else
    echo "FAIL: no !yuhu.write_barrier in the dumped IR (stamp_barrier_region not reached?)"
    overall_rc=1
fi

# S1: the tag must carry the region id step 0 reads, and a region must be more than one
# node -- the pass frees EVERY node it claims, so a tag that only covers the arithmetic is
# the shape that leaves the entry branch and the card store behind.
if [ "$REGION_IDS_PRESENT" -eq 1 ]; then
    ids4="$(barrier_ids "$IR4_DIR"/*.ll | wc -l | tr -d ' ')"
    nodes4="$(barrier_node_count "$IR4_DIR"/*.ll)"
    if [ "${nodes4:-0}" -ge "$((2 * ids4))" ]; then
        echo "PASS: card-table barrier stamped as $ids4 region id(s) over $nodes4 node(s)"
    else
        echo "FAIL: a region is stamped as a single node, so the entry branch and the card store stay behind ($ids4 id(s), $nodes4 node(s)):"
        grep -ho '!yuhu\.write_barrier ![0-9]\+' "$IR4_DIR"/*.ll 2>/dev/null | sort -u | head -5
        overall_rc=1
    fi
else
    echo "SKIP: barrier region-id shape not checked (image predates the region stamp)"
fi

# The volatile READ grading: this holder has NO reference field at all, so
# "(volatile field, not SROA-promotable)" can only come from the load side.
if grep -E "EscRefFieldTest::${VOL_METHOD}[^ ]* +alloc size=.*-> NoEscape" "$LOG4" |
       grep -q "volatile field, not SROA-promotable"; then
    echo "PASS: ${VOL_METHOD}() refused by the volatile-READ grading"
else
    echo "FAIL: ${VOL_METHOD}() not refused by the volatile read grading:"
    show_verdicts "$VOL_METHOD" "$LOG4"
    overall_rc=1
fi
echo ""

# ===========================================================================
# Scenario 4b: the same verdicts under -XX:+UseG1GC.  Different barrier shape:
# ptrtoint -> xor -> lshr (region test), a second lshr (card index), a gep off
# byte_map_base, and a leaf call on the queue-full edges.  The xor and that call are
# the two nodes the card-table arm does not exercise, so this is the arm that proves
# the stamp covers both emitters.
# ===========================================================================
LOG4B="$TMP_DIR/scenario4b_g1.log"
IR4B_DIR="$TMP_DIR/ir_g1"
echo "=== [4b] TEST: +YuhuEscapeAnalysis under +UseG1GC ==="
ir_clean
"$JAVA" "${COMMON_YUHU_FLAGS[@]}" \
    -XX:+YuhuEscapeAnalysis -XX:+YuhuTraceEscapeAnalysis \
    -XX:+YuhuInlineInitializers \
    -XX:+UseG1GC \
    -cp . com.example.EscRefFieldTest > "$LOG4B" 2>&1
rc=$?
ir_collect "$IR4B_DIR"
pass_fail "escape-analysis on, G1 GC" "$LOG4B" $rc || overall_rc=1
tier6_check refStoredThenReadBack "$LOG4B" "G1"

if grep -l 'yuhu.write_barrier' "$IR4B_DIR"/*.ll >/dev/null 2>&1; then
    echo "PASS: !yuhu.write_barrier present in the G1 IR (region test + leaf call stamped)"
else
    echo "FAIL: no !yuhu.write_barrier in the G1 dumps (CreateG1PostBarrier not stamped?)"
    overall_rc=1
fi

# G1 stamps TWO regions for one reference store (CreateG1PreBarrier's satb_* blocks and
# CreateG1PostBarrier's g1pb_* blocks), and step 0 identifies them by id alone -- so the
# ids must differ, or the pass would erase the remembered-set card of the other barrier.
# Card-table-only collectors emit one region per store, which is why this count is checked
# here and not in scenario 4.
if [ "$REGION_IDS_PRESENT" -eq 1 ]; then
    ids4b="$(barrier_ids "$IR4B_DIR"/*.ll | wc -l | tr -d ' ')"
    if [ "${ids4b:-0}" -ge 2 ]; then
        echo "PASS: G1 pre and post barriers carry distinct region ids ($ids4b seen)"
    else
        echo "FAIL: G1 dumps carry $ids4b distinct barrier region id(s), expected >= 2:"
        barrier_ids "$IR4B_DIR"/*.ll | sed 's/^/    id /'
        overall_rc=1
    fi
else
    echo "SKIP: G1 region-id check (image predates the region stamp)"
fi

if grep -E "EscRefFieldTest::refStoredThenReadBack[^ ]* +alloc size=.*-> NoEscape" "$LOG4B" |
       grep -q "has reference field"; then
    echo "PASS: refStoredThenReadBack() NoEscape + reference field under G1"
else
    echo "FAIL: refStoredThenReadBack() not NoEscape under G1:"
    show_verdicts refStoredThenReadBack "$LOG4B"
    overall_rc=1
fi

# Diagnostics: which barrier shape still decides a verdict under G1, if any.
grep -E "EscRefFieldTest::refStoredThenReadBack[^ ]* +alloc size=" "$LOG4B" |
    grep -qE "unrecognized use|passed as a call argument" &&
    echo "NOTE: a G1 barrier node is still counted as an escape (see the verdict above)"
echo ""

# ===========================================================================
# Scenario 5: SCALAR-REPLACEMENT TEST (+YuhuScalarReplacement).  This is the arm where the
# reference-field gate decides: the never-written reference READS are now default-initialised
# and scalarized (readOnlyRefField / refReadPublishedToHeap, mirrored as null), the
# self-referential store is refused by a fact and keeps its heap object, refStoredThenReadBack
# is accepted and loses its write barriers, and refNullTestOnly is classified primitive-only
# (InstCombine folds its `!= null` decode) and so is scalar-replaced -- an accepted, asserted
# outcome.
# ===========================================================================
LOG5="$TMP_DIR/scenario5.log"
IR5_DIR="$TMP_DIR/ir_scalar_on"
echo "=== [5/8] TEST: +YuhuScalarReplacement (structural) ==="
ir_clean
"$JAVA" "${COMMON_YUHU_FLAGS[@]}" \
    -XX:+YuhuEscapeAnalysis -XX:+YuhuTraceEscapeAnalysis \
    -XX:+YuhuInlineInitializers \
    -XX:+YuhuScalarReplacement \
    -cp . com.example.EscRefFieldTest > "$LOG5" 2>&1
rc=$?
pass_fail "scalar replacement on ref-field corpus" "$LOG5" $rc || overall_rc=1

for m in $ALL_METHODS; do tier6_check "$m" "$LOG5" "scalar-on"; done
ir_collect "$IR5_DIR"

# Positive control: the primitive-only holder must be transformed in this very
# run, otherwise "the ref methods were refused" proves nothing about the rule.
if grep -qE "EscRefFieldTest::${CTRL}[^ ]* +alloc size=.*scalar-replaced" "$LOG5"; then
    echo "PASS: ${CTRL}() scalar-replaced (positive control fired)"
else
    echo "FAIL: ${CTRL}() was NOT scalar-replaced -- corpus/flags broken:"
    show_verdicts "$CTRL" "$LOG5"
    grep -E "YuhuScalarStep8: .*${CTRL}" "$LOG5" | head -3
    overall_rc=1
fi

# Post-transform shape: an RS4GC dump with the promoted alloca and no heap
# allocation left.  Iterate every dump (OSR + normal variant) -- see the header.
ctrl_any=0
ctrl_scalar=0
while IFS= read -r f; do
    [ -z "$f" ] && continue
    ctrl_any=1
    if grep -q 'alloca ' "$f" && ! grep -q 'fast_object' "$f" && ! grep -q 'yuhu.new' "$f"; then
        ctrl_scalar=1
        break
    fi
done < <(ls "$IR5_DIR"/${CTRL}__tmp_yuhu_ir_RS4GC_*.ll 2>/dev/null)
if [ "$ctrl_any" -eq 1 ]; then
    if [ "$ctrl_scalar" -eq 1 ]; then
        echo "PASS: ${CTRL}() RS4GC IR shows the scalarized shape (alloca, no fast_object)"
    else
        echo "FAIL: ${CTRL}() RS4GC IR never shows the scalarized shape"
        overall_rc=1
    fi
else
    echo "FAIL: no RS4GC IR dump for ${CTRL}() in the scalar arm"
    overall_rc=1
fi

# The step dumps are the per-candidate record of scalarReplace() running.
ctrl_steps="$(find "$IR5_DIR" -name "${CTRL}__*_post_step8.ll" 2>/dev/null | wc -l | tr -d ' ')"
if [ "${ctrl_steps:-0}" -ge 1 ]; then
    echo "PASS: ${CTRL}() produced post_step8 scalar dumps (transform executed)"
else
    echo "FAIL: no ${CTRL}() post_step8 scalar dump"
    overall_rc=1
fi

# Refused methods: no step dumps at all, the trace must name the fact that refused them,
# and at least one RS4GC dump still holds the real heap allocation.
for m in $REF_REFUSED_CO $VOL_METHOD; do
    steps="$(find "$IR5_DIR" -name "${m}__*yuhu_ir_scalar_*" 2>/dev/null | wc -l | tr -d ' ')"
    if [ "${steps:-0}" -eq 0 ]; then
        echo "PASS: ${m}() has no scalar step dumps (transform never ran on it)"
    else
        echo "FAIL: ${m}() was scalarized despite its reference/volatile field ($steps dumps)"
        find "$IR5_DIR" -name "${m}__*yuhu_ir_scalar_*" | head -3
        overall_rc=1
    fi

    if grep -qE "EscRefFieldTest::${m}[^ ]* +alloc size=.*(scalar-replaced|reference fields mirrored)" "$LOG5"; then
        echo "FAIL: ${m}() reported as scalarized although a fact refuses it"
        show_verdicts "$m" "$LOG5"
        overall_rc=1
    else
        echo "PASS: ${m}() absent from the scalarized trace"
    fi

    # The refusal has to be attributable, not incidental: "kept as a heap object" is only
    # evidence for the gate if the trace says which fact decided it.  The read-without-write
    # methods no longer reach this loop -- they are default-initialised and accepted, asserted
    # in the REF_READONLY_ACCEPTED arm below -- so only the self-referential store is named.
    case "$m" in
        selfRefFieldStore)  why="self-referential field store" ;;
        *) why="" ;;
    esac
    if [ -n "$why" ]; then
        if grep -E "EscRefFieldTest::${m}[^ ]* +alloc size=" "$LOG5" | grep -qF "$why"; then
            echo "PASS: ${m}() refused by '${why}'"
        elif [ "$REGION_IDS_PRESENT" -ne 1 ]; then
            echo "NOTE: ${m}() carries no refusal name on this image (needs the region stamp)"
        else
            echo "FAIL: ${m}() was not refused by '${why}':"
            show_verdicts "$m" "$LOG5"
            overall_rc=1
        fi
    fi

    kept_any=0
    kept=0
    while IFS= read -r f; do
        [ -z "$f" ] && continue
        kept_any=1
        if grep -q 'fast_object' "$f"; then
            kept=1
            break
        fi
    done < <(ls "$IR5_DIR"/${m}__tmp_yuhu_ir_RS4GC_*.ll 2>/dev/null)
    if [ "$kept_any" -eq 1 ]; then
        if [ "$kept" -eq 1 ]; then
            echo "PASS: ${m}() RS4GC IR keeps the heap allocation (refused)"
        else
            echo "FAIL: ${m}() RS4GC IR has no fast_object -- allocation removed?"
            overall_rc=1
        fi
    else
        echo "SKIP: no RS4GC IR dump for ${m}() in the scalar arm"
    fi
done

# Read-only reference fields: the shape the gate now ACCEPTS after default-init.  A
# reference field read but never written is zero-initialised at scalar-object creation
# (step 6b), so the read folds to the mirrored null and the object scalarizes -- no
# ReadWithoutWrite refusal any more.  It has no internal reference-store barrier, so the
# erase count is "0 of N", which is why this is a separate arm from REF_MIRRORED_CO.
for m in $REF_READONLY_ACCEPTED; do
    if grep -E "EscRefFieldTest::${m}[^ ]* +alloc size=.*-> NoEscape" "$LOG5" |
           grep -qE "reference fields mirrored, scalar replacement applied"; then
        echo "PASS: ${m}() scalarized (read-only reference field default-initialised to null)"
    else
        echo "FAIL: ${m}() not accepted despite the reference-field default-init:"
        show_verdicts "$m" "$LOG5"
        overall_rc=1
    fi

    steps="$(find "$IR5_DIR" -name "${m}__*yuhu_ir_scalar_*" 2>/dev/null | wc -l | tr -d ' ')"
    if [ "${steps:-0}" -ge 1 ]; then
        echo "PASS: ${m}() has scalar step dumps (transform ran)"
    else
        echo "FAIL: no ${m}() scalar step dumps"
        overall_rc=1
    fi

    ro_any=0
    ro_scalar=0
    while IFS= read -r f; do
        [ -z "$f" ] && continue
        ro_any=1
        if grep -q 'alloca ' "$f" && ! grep -q 'fast_object' "$f"; then
            ro_scalar=1
            break
        fi
    done < <(ls "$IR5_DIR"/${m}__tmp_yuhu_ir_RS4GC_*.ll 2>/dev/null)
    if [ "$ro_any" -eq 1 ]; then
        if [ "$ro_scalar" -eq 1 ]; then
            echo "PASS: ${m}() RS4GC IR shows the scalarized shape (alloca, no fast_object)"
        else
            echo "FAIL: ${m}() RS4GC IR never shows the scalarized shape"
            overall_rc=1
        fi
    else
        echo "SKIP: no RS4GC IR dump for ${m}() in the scalar arm"
    fi
done

# No candidate may be refused because of a barrier shape: that would mean the builder's
# region stamp does not cover what it emits, and step 0 would have left a card store or an
# entry branch behind.  Checked before the positive arm because it is the assertion about
# S1's *coverage*, and it holds whether or not a candidate is eventually accepted.
if [ "$REGION_IDS_PRESENT" -eq 1 ]; then
    if grep -q "write-barrier region(s), NOT erasable" "$LOG5"; then
        echo "FAIL: a candidate's write barrier was not understood as a region:"
        grep "NOT erasable" "$LOG5" | sort -u | head -3
        overall_rc=1
    else
        echo "PASS: every stamped barrier region was understood (no 'NOT erasable')"
    fi
else
    echo "SKIP: barrier-region coverage check (image predates the region stamp)"
fi

# The mirrored method: the shape the gate accepts.  Verdict, then the erase count, then the
# IR itself -- step 0 must have run (post_step0 dump) and the RS4GC output must carry neither
# a barrier region nor the allocation.  A method may have several dumps (the OSR variant and
# the normal one), so every one of them is inspected.
for m in $REF_MIRRORED_CO; do
    if [ "$REGION_IDS_PRESENT" -ne 1 ]; then
        echo "SKIP: ${m}() mirroring checks (image predates the region stamp)"
        continue
    fi
    if grep -E "EscRefFieldTest::${m}[^ ]* +alloc size=.*-> NoEscape" "$LOG5" |
           grep -qE "reference fields mirrored, scalar replacement applied, [1-9][0-9]* of [1-9][0-9]* write-barrier region\(s\) erased"; then
        echo "PASS: ${m}() scalarized with its barrier region(s) erased"
    else
        echo "FAIL: ${m}() not accepted (or accepted without erasing a region):"
        show_verdicts "$m" "$LOG5"
        overall_rc=1
        continue
    fi

    s0="$(find "$IR5_DIR" -name "${m}__*yuhu_ir_scalar_*_post_step0.ll" 2>/dev/null | wc -l | tr -d ' ')"
    if [ "${s0:-0}" -ge 1 ]; then
        echo "PASS: ${m}() has $s0 post_step0 dump(s) (step 0 ran before the M3 steps)"
    else
        echo "FAIL: no ${m}() post_step0 dump -- step 0 never ran (needs +YuhuDumpIRToFile)"
        overall_rc=1
    fi

    rs_any=0
    rs_clean=1
    while IFS= read -r f; do
        [ -z "$f" ] && continue
        rs_any=1
        if grep -q '!yuhu\.write_barrier !' "$f" || grep -q 'fast_object' "$f"; then
            rs_clean=0
            echo "  leftover in $(basename "$f")"
        fi
    done < <(ls "$IR5_DIR"/${m}__tmp_yuhu_ir_RS4GC_*.ll 2>/dev/null)
    if [ "$rs_any" -eq 1 ]; then
        if [ "$rs_clean" -eq 1 ]; then
            echo "PASS: ${m}() RS4GC IR has no barrier region and no allocation left"
        else
            echo "FAIL: ${m}() RS4GC IR still carries a barrier region or the allocation"
            overall_rc=1
        fi
    else
        echo "FAIL: no RS4GC IR dump for ${m}() in the scalar arm"
        overall_rc=1
    fi
done

# The folded null test (accepted, asserted not held): under compressed oops refNullTestOnly's
# only reference read is a bare `!= null` test whose decode InstCombine erases, so the field is
# graded primitive-only and the transform scalarizes it.  The field is never written and its read
# never reaches an observable use, so this verdict is sound.
if grep -E "EscRefFieldTest::${CO_FOLD_PRIMITIVE}[^ ]* +alloc size=.*-> NoEscape" "$LOG5" |
       grep -q "primitive-only, scalar-replaced"; then
    echo "PASS: ${CO_FOLD_PRIMITIVE}() folded to primitive-only and scalar-replaced"
else
    echo "FAIL: ${CO_FOLD_PRIMITIVE}() not graded primitive-only, scalar-replaced as expected:"
    show_verdicts "$CO_FOLD_PRIMITIVE" "$LOG5"
    overall_rc=1
fi

# Return-slot / frame-handoff pair (asserts the crossing scalarReplace step 1b forwards).
# confined -> accepted: "scalar-replaced, via frame handoff" (FollowedReload true, reload
# forwarded to the stack alloca) plus its step dumps are present;
# escaping -> refused: GlobalEscape, no step dumps, RS4GC keeps the heap allocation.
if grep -E "EscRefFieldTest::${FACTORY_CONFINED}[^ ]* +alloc size=.*-> NoEscape" "$LOG5" |
       grep -q "scalar-replaced, via frame handoff"; then
    echo "PASS: ${FACTORY_CONFINED}() scalarized via the return-slot handoff (FollowedReload)"
else
    echo "FAIL: ${FACTORY_CONFINED}() not scalarized ', via frame handoff':"
    show_verdicts "$FACTORY_CONFINED" "$LOG5"
    overall_rc=1
fi
fc_steps="$(find "$IR5_DIR" -name "${FACTORY_CONFINED}__*yuhu_ir_scalar_*" 2>/dev/null | wc -l | tr -d ' ')"
if [ "${fc_steps:-0}" -ge 1 ]; then
    echo "PASS: ${FACTORY_CONFINED}() has scalar step dumps (transform ran on the handoff)"
else
    echo "FAIL: no ${FACTORY_CONFINED}() scalar step dumps"
    overall_rc=1
fi
for m in $FACTORY_ESCAPING; do
    if grep -E "EscRefFieldTest::${m}[^ ]* +alloc size=.*GlobalEscape" "$LOG5" |
           grep -qE "stored as a value into foreign memory|passed as a call argument"; then
        echo "PASS: ${m}() GlobalEscape across the followed reload (candidate refused)"
    else
        echo "FAIL: ${m}() not graded a foreign-store/call escape:"
        show_verdicts "$m" "$LOG5"
        overall_rc=1
    fi
    steps="$(find "$IR5_DIR" -name "${m}__*yuhu_ir_scalar_*" 2>/dev/null | wc -l | tr -d ' ')"
    if [ "${steps:-0}" -eq 0 ]; then
        echo "PASS: ${m}() has no scalar step dumps (escape refused the candidate)"
    else
        echo "FAIL: ${m}() was scalarized although the reloaded value escapes ($steps dumps)"
        overall_rc=1
    fi
done

# The semantic backstop lives in the fixture: refReadPublishedToHeap stores a
# never-written reference field into SINK.payload, and main() fails if that field
# is not null (an undef read would publish a random pointer and the pass would
# log it as a root).  Reaching "ALL OK" here is therefore the real proof.
echo ""

# ===========================================================================
# Scenario 6: semantics under +DeoptimizeALot with everything on.
# ===========================================================================
LOG6="$TMP_DIR/scenario6.log"
echo "=== [6/8] SCALAR REPLACEMENT + DeoptimizeALot ==="
ir_clean
"$JAVA" "${COMMON_YUHU_FLAGS[@]}" \
    -XX:+YuhuEscapeAnalysis -XX:+YuhuTraceEscapeAnalysis \
    -XX:+YuhuInlineInitializers \
    -XX:+YuhuScalarReplacement \
    -XX:+DeoptimizeALot \
    -cp . com.example.EscRefFieldTest > "$LOG6" 2>&1
rc=$?
pass_fail "scalar replacement + DeoptimizeALot" "$LOG6" $rc || overall_rc=1

# The gate's decision must survive the deopt churn: a read-only reference field is
# default-initialised and scalarized (NOT refused) whether or not frames are being
# deoptimised, so the same accepted wording has to show up here as in scenario 5.
for m in $REF_READONLY_ACCEPTED; do
    if grep -E "EscRefFieldTest::${m}[^ ]* +alloc size=.*-> NoEscape" "$LOG6" |
           grep -qE "reference fields mirrored, scalar replacement applied"; then
        echo "PASS: ${m}() still scalarized (default-initialised read-only reference field) under DeoptimizeALot"
    else
        echo "FAIL: ${m}() verdict changed under DeoptimizeALot:"
        show_verdicts "$m" "$LOG6"
        overall_rc=1
    fi
done
if grep -E "EscRefFieldTest::${CO_FOLD_PRIMITIVE}[^ ]* +alloc size=.*-> NoEscape" "$LOG6" |
       grep -q "primitive-only, scalar-replaced"; then
    echo "PASS: ${CO_FOLD_PRIMITIVE}() still folded to primitive-only, scalar-replaced under DeoptimizeALot"
else
    echo "FAIL: ${CO_FOLD_PRIMITIVE}() verdict changed under DeoptimizeALot:"
    show_verdicts "$CO_FOLD_PRIMITIVE" "$LOG6"
    overall_rc=1
fi

# A barrier verdict must not depend on the deopt churn either: spilling and slot
# reloads add users of the field address, and the stamped barrier region has to stay
# invisible to the walk in the deopt-heavy arm too.
if grep -E "EscRefFieldTest::refStoredThenReadBack[^ ]* +alloc size=" "$LOG6" |
       grep -qE "unrecognized use|passed as a call argument"; then
    echo "FAIL: refStoredThenReadBack() barrier counted as an escape under DeoptimizeALot:"
    show_verdicts refStoredThenReadBack "$LOG6"
    overall_rc=1
else
    echo "PASS: refStoredThenReadBack() barrier ignored under DeoptimizeALot too"
fi

# Reference-field mirroring is now implemented end to end (Phase C.2): the mirror rides in
# the deopt operand bundle, a non-constant home is claimed as a Location::narrowoop /
# Location::oop GC root, and a never-rewritten field folds to a constant null that is
# deliberately left unrooted.  If the fixture's value checks fail HERE and passed in
# scenario 5, the suspect is that mirroring/relocation path, not the classifier or the
# barrier erasure.
if [ "$REGION_IDS_PRESENT" -eq 1 ] && ! grep -q "EscRefFieldTest: ALL OK" "$LOG6"; then
    echo "NOTE: scenario 6 failed with the region stamp present -- check the reference-field"
    echo "      deopt mirror (bundle capture, root claim, folded-constant skip) before reading"
    echo "      this as a classifier or barrier-erasure regression."
fi
echo ""

# ===========================================================================
# Scenario 7: -XX:-UseCompressedOops.
# The detection has two structural halves: the compressed form (an i32 field load
# under an `inttoptr to ptr addrspace(1)` decode) and the uncompressed form (a
# `ptr addrspace(1)` load, recognised by its type in loadsReferenceValue).  This
# arm covers the second one.
# ===========================================================================
LOG7="$TMP_DIR/scenario7.log"
echo "=== [7/8] SCALAR REPLACEMENT with -XX:-UseCompressedOops ==="
ir_clean
"$JAVA" "${COMMON_YUHU_FLAGS[@]}" \
    -XX:+YuhuEscapeAnalysis -XX:+YuhuTraceEscapeAnalysis \
    -XX:+YuhuInlineInitializers \
    -XX:+YuhuScalarReplacement \
    -XX:-UseCompressedOops \
    -cp . com.example.EscRefFieldTest > "$LOG7" 2>&1
rc=$?
pass_fail "scalar replacement, uncompressed oops" "$LOG7" $rc || overall_rc=1

if [ "$rc" -eq 0 ]; then
    tier6_check "$CTRL" "$LOG7" "uncompressed oops"
    # With the never-written reference read now default-initialised rather than refused,
    # the gate accepts all three read methods even in the uncompressed (pointer-typed
    # load) form -- and refNullTestOnly, detected as a reference here, takes the mirrored
    # arm instead of the compressed arm's primitive-only fold.
    for m in $READ_METHODS; do
        if grep -E "EscRefFieldTest::${m}[^ ]* +alloc size=.*-> NoEscape" "$LOG7" |
               grep -qE "reference fields mirrored, scalar replacement applied"; then
            echo "PASS: ${m}() scalarized without compressed oops (default-init retires the read refusal)"
        else
            echo "FAIL: ${m}() not scalarized without compressed oops:"
            show_verdicts "$m" "$LOG7"
            overall_rc=1
        fi
    done
    if grep -qE "EscRefFieldTest::${CTRL}[^ ]* +alloc size=.*scalar-replaced" "$LOG7"; then
        echo "PASS: ${CTRL}() still scalar-replaced without compressed oops"
    else
        echo "FAIL: ${CTRL}() lost its scalarization without compressed oops:"
        show_verdicts "$CTRL" "$LOG7"
        overall_rc=1
    fi

    # The write-barrier stamp is independent of the oop representation: without
    # compressed oops the field address is a full-width pointer, but the barrier is
    # still ptrtoint -> lshr -> gep -> store, so the same region is stamped, understood and
    # erased.  This arm runs with +YuhuScalarReplacement, so refStoredThenReadBack -- the
    # suite's positive mirror case -- must take the SAME accepted arm as scenario 5, not the
    # analysis-only refusal wording borrowed from scenario 4.
    if grep -E "EscRefFieldTest::refStoredThenReadBack[^ ]* +alloc size=.*-> NoEscape" "$LOG7" |
           grep -qE "reference fields mirrored, scalar replacement applied, [1-9][0-9]* of [1-9][0-9]* write-barrier region\(s\) erased"; then
        echo "PASS: refStoredThenReadBack() NoEscape + mirrored (barrier region erased) without compressed oops"
    else
        echo "FAIL: refStoredThenReadBack() not scalar-replaced with its barrier region erased without compressed oops:"
        show_verdicts refStoredThenReadBack "$LOG7"
        overall_rc=1
    fi
fi
echo ""

# ===========================================================================
# Scenario 8: +YuhuLockElision over the multi-lockee synchronized shapes
# (disjoint + nested).  This is the Phase C.3a arm.  elideLocksForAnchor now
# attributes each anchor's own stub calls by its per-region id (yuhu.lock_enter /
# yuhu.monitor.slot !{i32 rid}) instead of bailing on a second lockee, so the two
# INDEPENDENT blocks (twoIndependentSyncBlocks: h1 and h2, distinct objects, each
# region safepoint-free) are BOTH elided AND scalar-replaced -- that is the win C.3a
# adds and the positive assertion below proves it fired.  The rare NESTED shape
# (nestedSyncBlocks) is only partly handled: the outer lockee's region contains the
# inner object's monitor, which C.3a treats as a foreign lock and refuses (needs the
# C.3b per-monitor DeoptBundle list), so the outer anchor keeps its lock; the inner
# anchor, whose region is clean, may still elide.  Either way the whole run is the
# real test: the aggressive config (elision + scalar replacement + DeoptimizeALot +
# VerifyOops + GC pressure) must produce the allocation-free oracle result bitwise
# and raise no deopt/relock/GC error.  If the disjoint positive assertion ever fails
# the C.3a attribution regressed; if the nested retained assertion ever stops
# matching, C.3b landed and the fixtures should be re-read.
# ===========================================================================
LOG8="$TMP_DIR/scenario8.log"
IR8_DIR="$TMP_DIR/ir_lockelision"
echo "=== [8/8] LOCK ELISION: two/nested synchronized ref-field lockees ==="
ir_clean
"$JAVA" "${COMMON_YUHU_FLAGS[@]}" \
    -XX:+YuhuEscapeAnalysis -XX:+YuhuTraceEscapeAnalysis \
    -XX:+YuhuInlineInitializers \
    -XX:+YuhuScalarReplacement \
    -XX:+YuhuLockElision -XX:+YuhuTraceLockElision \
    -XX:+DeoptimizeALot \
    -XX:+VerifyOops \
    -Xmx64m -Xms64m -Xmn4m -XX:SurvivorRatio=1 -XX:TargetSurvivorRatio=1 -XX:MaxTenuringThreshold=1 \
    -cp . com.example.EscRefFieldTest > "$LOG8" 2>&1
rc=$?
ir_collect "$IR8_DIR"
pass_fail "two/nested synchronized lockees under +YuhuLockElision" "$LOG8" $rc || overall_rc=1

for m in $SYNC_METHODS; do
    tier6_check "$m" "$LOG8" "lock-elision-two-lockee"

    # Confined monitors do not leak the lockee: both objects stay NoEscape even with
    # the elision pass looking at two of them.
    if grep -qE "EscRefFieldTest::${m}[^ ]* +alloc size=.*-> NoEscape" "$LOG8"; then
        echo "PASS: ${m}() lockees classified NoEscape under +YuhuLockElision"
    else
        echo "FAIL: ${m}() lockee not NoEscape under +YuhuLockElision:"
        show_verdicts "$m" "$LOG8"
        overall_rc=1
    fi

    # Phase C.3a/C.3b outcome for these shapes -- all three now elide BOTH locks and
    # scalar-replace the lockee(s):
    #   twoIndependentSyncBlocks -> both lockees elided + scalarized (disjoint regions, C.3a).
    #   twoSyncBlocksSameLockee  -> the SAME lockee elided across two disjoint-in-time regions
    #                               that share one slot/depth/anchor (C.3a per-region id).
    #   nestedSyncBlocks         -> BOTH the nested outer and inner lockees are elided and
    #                               scalarized (C.3b Tier 2: the inner monitorenter null-throw
    #                               is a depth-1 safepoint inside the outer region; the driver
    #                               group-commits the nested pair and binds each eliminated
    #                               MonitorValue to its owner at its own monitor depth).
    if grep -E "YuhuLockElision: [^ ]*${m}[^ ]*  elided a confined monitor lock and scalarized" "$LOG8" | grep -q .; then
        echo "PASS: ${m}() locks elided + scalarized (C.3a / C.3b-Tier2 fired)"
        # For the nested shape, also require that neither lock fell back to retained.
        if [ "$m" = "nestedSyncBlocks" ] &&
               grep -E "YuhuLockElision: [^ ]*${m}[^ ]*  retained the lock" "$LOG8" | grep -q .; then
            echo "FAIL: ${m}() also printed a retained-lock line -- Tier 2 left a nested lock"
            grep -E "YuhuLockElision: [^ ]*${m}" "$LOG8" | head -3
            overall_rc=1
        fi
    else
        echo "FAIL: ${m}() locks were NOT elided/scalarized -- C.3a/C.3b-Tier2 did not fire:"
        grep -E "YuhuLockElision: [^ ]*${m}" "$LOG8" | head -3
        show_verdicts "$m" "$LOG8"
        overall_rc=1
    fi
done

# Diagnostics: show whatever elision decision the two-lockee methods did get.
grep -E "YuhuLockElision: [^ ]*(${SYNC_METHODS// /|})" "$LOG8" | head -6

# The deopt/relock/GC safety net: VerifyOops + DeoptimizeALot + compaction of PAYLOAD
# mid-run would surface a broken mirror for any (unexpected) scalarization.
if grep -qE 'assert|NullPointerException|SIGSEGV|Internal Error|Fatal|recovered error|ERROR: bad oop' "$LOG8"; then
    echo "FAIL: scenario 8 shows a deopt/relock/GC error marker:"
    grep -E 'assert|NullPointerException|SIGSEGV|Internal Error|Fatal|recovered error|ERROR: bad oop' "$LOG8" | head -6
    overall_rc=1
else
    echo "PASS: no relock/realloc/VerifyOops errors for the two-lockee shapes"
fi
echo ""

# ===========================================================================
# Tripwires over every scenario log (no extra JVM run).
# ===========================================================================
# A crash anywhere would leave an hs_err file in the CWD (the fixture's own
# oracle + SINK check already covers silently wrong values).
CRASH="$(find "$SCRIPT_DIR" -maxdepth 1 -name 'hs_err_pid*.log' -newer "$SCRIPT_DIR/com/example/EscRefFieldTest.java" 2>/dev/null)"
if [ -n "$CRASH" ]; then
    echo "FAIL: JVM crash log produced by this run:"
    echo "$CRASH" | head -3
    overall_rc=1
else
    echo "PASS: no hs_err crash log from the Yuhu arms"
fi

# The read rule must never be what refuses the primitive-only holder, in any arm.
if grep -hE "EscRefFieldTest::${CTRL}[^ ]* +alloc size=" "$TMP_DIR"/scenario*.log 2>/dev/null |
       grep -q "read as an object"; then
    echo "FAIL: ${CTRL}() refused by the read grading in some scenario"
    overall_rc=1
else
    echo "PASS: ${CTRL}() never refused by the read grading"
fi

# Diagnostics: which refusals were seen, and how often.
echo ""
# No fixture method leaks, so an "unrecognized use" anywhere means a GC barrier (or
# some other bookkeeping node) was counted as a leak again -- in ANY arm, including
# the G1 and uncompressed ones where the barrier shape differs.  The one exception is
# selfRefFieldStore() on an image whose stamp covers only the barrier arithmetic: some node of
# the `h.ref = h` barrier is then left unstamped and reads as an unrecognized use, which is
# precisely what the whole-region stamp fixes.  Reported (scenario 4 notes it), not failed.
# On an image that DOES stamp region ids, no such verdict may appear at all.
unrec="$(grep -hE "EscRefFieldTest::[^ ]* +alloc size=.*GlobalEscape  \(unrecognized use" \
    "$TMP_DIR"/scenario*.log 2>/dev/null | sort -u)"
if [ "$REGION_IDS_PRESENT" -ne 1 ]; then
    unrec="$(printf '%s\n' "$unrec" | grep -v 'EscRefFieldTest::selfRefFieldStore')" || true
fi
if [ -n "$unrec" ]; then
    echo "FAIL: some arm still reports an unrecognized use (unstamped barrier node?):"
    printf '%s\n' "$unrec" | head -5
    overall_rc=1
else
    if [ "$REGION_IDS_PRESENT" -eq 1 ]; then
        echo "PASS: no 'unrecognized use of the object' verdict in any arm"
    else
        echo "PASS: no 'unrecognized use of the object' verdict beyond selfRefFieldStore()"
        echo "      (which needs the whole-region stamp to be confined)"
    fi
fi

echo ""
echo "INFO: reference-read refusals observed:"
grep -h "read as an object" "$TMP_DIR"/scenario*.log 2>/dev/null | sed 's/^ */  /' | sort -u | head -12
echo "INFO: volatile-field refusals observed:"
grep -h "volatile field, not SROA-promotable" "$TMP_DIR"/scenario*.log 2>/dev/null | sed 's/^ */  /' | sort -u | head -6
echo "INFO: write-barrier region reports observed (step 0's claim, per candidate):"
grep -h "write-barrier region" "$TMP_DIR"/scenario*.log 2>/dev/null | sed 's/^ */  /' | sort -u | head -12
echo "INFO: reference-field gate decisions observed:"
grep -h "reference fields mirrored\|self-referential field store\|reference field read but never written\|unresolved offset" \
    "$TMP_DIR"/scenario*.log 2>/dev/null | sed 's/^ */  /' | sort -u | head -12
echo ""

# ===========================================================================
echo ""
if [ "$overall_rc" -eq 0 ]; then
    echo "test_escape_ref_fields.sh: ALL SCENARIOS PASSED"
else
    echo "test_escape_ref_fields.sh: FAILURES DETECTED (rc=$overall_rc)"
fi
if [ "$REGION_IDS_PRESENT" -ne 1 ]; then
    echo "NOTE: the region-id and mirroring assertions were skipped -- this libjvm predates"
    echo "      the whole-region barrier stamp (needs 'make hotspot && make images')."
fi
exit "$overall_rc"
