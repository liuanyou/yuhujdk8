package com.example;

/**
 * Fixture for the reference-typed-field-READ detection (#5/#8) in
 * YuhuEscapeAnalysisPass (hotspot/src/share/vm/yuhu/yuhuEscapeAnalysis.cpp:
 * collectReferenceLoads / loadsReferenceValue and the LoadInst branch of
 * classifyAllocation).  Runner script: test_escape_ref_fields.sh.
 *
 * What is under test
 * ------------------
 * M3's transform deletes a NoEscape allocation together with do_new's body
 * memset, so a reference field that this method never WRITES has no defined
 * value any more.  Until the read side was graded, such a field was invisible:
 * the only reference evidence in the classifier was the WRITE side (an oop-
 * typed or `yuhu.narrow_oop_store`-tagged store), so an object whose ref field
 * is only READ looked primitive-only, got scalarized, and its read yielded an
 * undef word that YuhuBlock's CreateDecodeHeapOop materialises into an
 * arbitrary `ptr addrspace(1)` -- which the fixture then either compares
 * (harmless, but a wrong verdict) or, in refReadPublishedToHeap, PUBLISHES into
 * a real heap field through a write barrier (logs garbage as a GC root).
 *
 * The detection is structural, not layout-based.  With UseCompressedOops a
 * reference getfield is the only kind of i32 field read that ends up under an
 * `inttoptr to ptr addrspace(1)`: do_field_access expands every non-primitive
 * getfield through CreateDecodeHeapOop when compressed oops are on -- even one
 * whose value is only compared -- and with them off the field load is already a
 * `ptr addrspace(1)` load.  Either shape marks Out_HasRefField and excludes the
 * object from the primitive-only transform.
 *
 * Expected verdicts (+YuhuScalarReplacement, +YuhuInlineInitializers):
 *   primitiveOnlyControl   -> NoEscape, primitive-only, SCALAR-REPLACED.
 *                            Positive control: reads int/long fields at two
 *                            different offsets and must keep scalarizing, so
 *                            the new rule cannot be satisfied by a plain
 *                            primitive field read.
 *   readOnlyRefField       -> NoEscape, has reference field (READ ONLY: `ref`
 *                            is never stored here, so the old store-side
 *                            grading could not see it), not scalarized.
 *   refNullTestOnly        -> same, and the reference value is used ONLY in an
 *                            icmp: proves the decode site -- and therefore the
 *                            detection -- does not depend on the oop surviving.
 *                            HELD under UseCompressedOops (issue #1, open): there
 *                            InstCombine folds `icmp eq (inttoptr %decoded), null`
 *                            into an integer compare, which erases the inttoptr the
 *                            detector peels back from, so this verdict is only
 *                            asserted in the -UseCompressedOops arm.
 *   refReadPublishedToHeap -> the read value is stored into a foreign heap
 *                            field.  That store is neither anchor-derived in
 *                            its address nor in its value, so it does NOT
 *                            escape the holder: the refusal must come from the
 *                            read rule alone.  Also the sharp semantic probe --
 *                            SINK.payload must still be null at exit; an undef
 *                            read would publish a random pointer.
 *   refStoredThenReadBack  -> NoEscape, has reference field, not scalarized.
 *                            Written AND read: graded on both sides, kept as a
 *                            regression guard for the pre-existing rule.  It is also
 *                            the write-barrier case: the putfield emits
 *                            ptrtoint -> lshr -> getelementptr -> store i8 off
 *                            byte_map_base (Serial / Parallel), or xor/lshr plus a
 *                            queue-full leaf call under G1.  The WHOLE REGION of that
 *                            barrier -- arithmetic, tests, branches, card reads and
 *                            writes, queue pushes, leaf calls -- is stamped
 *                            `yuhu.write_barrier = !{i32 rid}` with a module-unique id,
 *                            so the walk reads it as address arithmetic about the field
 *                            instead of mistaking it for a leak (without the stamp this
 *                            method reports GlobalEscape "(unrecognized use of the
 *                            object)"), and so scalarReplace step 0 can delete exactly
 *                            the candidate's own regions when the reference-field gate
 *                            opens.  The program's field store itself stays untagged.
 *   selfRefFieldStore      -> NoEscape, has reference field, and the one shape with no
 *                            mirror at all: `h.ref = h`.  Refused by
 *                            RefFieldFacts::SelfRefStore, which refuses the candidate.
 *   volatilePrimFieldRead  -> NoEscape, primitive-only, NOT scalarized.  This
 *                            one is not a reference at all: it is the other
 *                            half of the same blind spot, a field that is only
 *                            ever READ.  YuhuBlock lowers a volatile getfield
 *                            through YuhuBuilder::CreateAtomicLoad (which sets
 *                            the LLVM volatile flag), and SROA will not promote
 *                            an alloca with volatile traffic, so scalarizing it
 *                            would leave an addrspace(1) alloca alive into
 *                            RS4GC.  The store-side grading cannot see it either
 *                            -- nothing writes the field here -- so the trace
 *                            must read "(volatile field, not SROA-promotable)".
 *   twoIndependentSyncBlocks -> NoEscape (confined monitor).  TWO disjoint
 *                            synchronized blocks, each locking its own ref-field
 *                            holder.  With lock elision OFF they stay "has
 *                            reference field, not scalarized"; under
 *                            +YuhuLockElision (scenario 8) Phase C.3a attributes
 *                            each lockee's own stub calls by its per-region id, so
 *                            BOTH monitors are eliminated and BOTH objects are
 *                            scalar-replaced (each region is safepoint-free ->
 *                            C.1).  The semantic invariant (identical result under
 *                            the elision + deopt config) is what scenario 8 checks.
 *   nestedSyncBlocks         -> same NoEscape/verdict shape, but the rare NESTED
 *                            form (synchronized (h1) { synchronized (h2) { ... } }).
 *                            C.3a elides the inner holder (clean region) but keeps
 *                            the OUTER lock: the outer region contains a foreign
 *                            monitor, whose eliminated-owner-per-safepoint needs the
 *                            C.3b per-monitor DeoptBundle list (not yet built).
 *   twoSyncBlocksSameLockee  -> TWO independent (disjoint-in-time) synchronized blocks
 *                            over the SAME holder object.  This is the shape the
 *                            monitor-slot / depth cannot tell apart -- both regions
 *                            reuse one BasicObjectLock slot at depth 0 and store the
 *                            SAME anchor into it -- so only the per-region id separates
 *                            them.  Each region is safepoint-free, so under
 *                            +YuhuLockElision BOTH are elided and the single holder is
 *                            scalar-replaced once; the result must stay bit-identical
 *                            to the oracle across the flags-off, elision-on and
 *                            DeoptimizeALot arms.
 *   reentrantAcrossForeignLock -> the Phase C.3b re-entrant shape the per-monitor
 *                            owner list exists for: `synchronized (h1) { synchronized
 *                            (h2) { synchronized (h1) { ... } } }`.  h1 is the SAME
 *                            lockee at monitor depths 0 and 2 while the unrelated h2
 *                            sits at depth 1, so one anchor legitimately occupies two
 *                            stack positions -- the exact case an anchor-level
 *                            max(depth) aggregate misclassifies.  Each region records
 *                            its own tagged depth into scalar_lock_owners, so the outer
 *                            h1 owner lands at depth 0, h2 at depth 1 and the re-entrant
 *                            h1 at depth 2; relock_objects then rebuilds h1, h2, h1
 *                            oldest-to-newest.  The Java result is unchanged by elision
 *                            (a re-entrant enter on a held monitor just bumps the
 *                            recursion count), so the oracle pins bit-identical output
 *                            across the flags-off, +YuhuLockElision and DeoptimizeALot
 *                            arms.
 *   factoryReturnConfined  -> NoEscape, primitive-only, SCALAR-REPLACED.  The return-slot
 *                            (frame-handoff) counterpart of primitiveOnlyControl: the
 *                            allocation lives in an inlined factory (newHolder) whose result
 *                            the caller reloads from the per-scope return slot rather than
 *                            through SSA, so the trace must carry the FollowedReload marker
 *                            ", via frame handoff".  The caller only reads the reloaded
 *                            holder's primitive fields, so the crossing stays confined.
 *   factoryReturnPublished -> GlobalEscape.  Same return-slot handoff, but the caller then
 *                            STORES the reloaded holder into a foreign heap field, so the
 *                            escape is on the far side of the followed reload and the object
 *                            must keep its real heap body ("stored as a value into foreign
 *                            memory"); a build that scalarized the handoff would nullify the
 *                            slot main() reads back through SINK_HOLDER.payload.
 *   iteratorNextConfined   -> NoEscape, primitive-only, SCALAR-REPLACED.  The iterator.next
 *                            shape: a fresh element is allocated and returned from a helper
 *                            INSIDE the loop (one return-slot handoff per iteration, not a
 *                            single loop-invariant holder) and the caller reloads it and only
 *                            reads its primitive fields, so each hop stays confined.
 *
 * Fixture constraints that keep the verdicts meaningful:
 *   - Every holder is a plain (non-finalizable) class with a default ctor, so
 *     the broad inline gate takes `new X()` out of the way the same way the
 *     localPrim / CtorHolder cases of EscAnalysisTest.java rely on.
 *   - HBASE / PAYLOAD / SINK are static FINAL: frozen, so reading them is an
 *     inline constant, never a helper call that would decache the frame.
 *   - The loop + 8 noise branches mirror EscAnalysisTest / LoopOptTest so each
 *     method crosses the tier-6 promotion path organically and the measured
 *     shape is the tier-6 one, not the interpreter's.
 *   - No measured method calls anything on the holder or on the read
 *     reference: an `instanceof`, `hashCode()` or a monitor would add an
 *     unrelated escape path and blur which rule produced the verdict.
 *   - The published reference is never dereferenced (not even printed), so a
 *     pre-fix garbage value shows up as a wrong verdict / failed field check
 *     rather than as a crash inside the assertion itself.
 *
 * Oracle: each measured method has an allocation-free twin with identical
 * arithmetic; all arms must agree bitwise, with and without the flags, and
 * under DeoptimizeALot.
 */
public class EscRefFieldTest {

    /** Primitive-only positive control: written AND read at two offsets. */
    static class PrimHolder { int a; long b; }

    /** `ref` is never written by any measured method -- read-only evidence. */
    static class RefHolder { int a; long b; Object ref; }

    /** `ref` is written and read back -- the shape the store side graded. */
    static class WRHolder { int a; Object ref; }

    /** Volatile primitive, read only -- the load-side volatile grading. */
    static class VolHolder { int a; volatile int vc; }

    /** Heap sink for refReadPublishedToHeap; `payload` must stay null. */
    static class Sink { Object payload; }

    // Frozen constants: no helper calls inside the measured methods.
    static final int HBASE = 42;
    static final Object PAYLOAD = new Object();
    static final Sink SINK = new Sink();
    // A second sink for factoryReturnPublished: it hands a return-slot reload out to a
    // foreign heap field without clobbering the null invariant main() checks on SINK.payload.
    static final Sink SINK_HOLDER = new Sink();

    /**
     * (1) Positive control.  No reference field anywhere: must still be
     * scalar-replaced, which is what makes the read rule falsifiable.
     */
    static long primitiveOnlyControl(int N) {
        PrimHolder h = new PrimHolder();
        h.a = N ^ HBASE;
        h.b = N + 17L;

        long acc = h.b;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ h.a) + h.b;

            if ((n0 & 1)  != 0) n0 += i; else n0 ^= 0x5a;
            if ((n1 & 2)  == 0) n1 += i; else n1 ^= 0x33;
            if ((n2 & 4)  != 0) n2 += i; else n2 ^= 0x77;
            if ((n3 & 1)  == 0) n3 += i; else n3 ^= 0x1f;
            if ((n4 & 8)  != 0) n4 += i; else n4 ^= 0x2b;
            if ((n5 & 16) == 0) n5 += i; else n5 ^= 0x4d;
            if ((n6 & 32) != 0) n6 += i; else n6 ^= 0x6e;
            if ((n7 & 64) == 0) n7 += i; else n7 ^= 0x9a;

            acc += n0 + n1 + n2 + n3 + n4 + n5 + n6 + n7;
        }
        return acc + h.a;
    }

    static long primitiveOnlyControlOracle(int N) {
        int ha = N ^ HBASE;
        long hb = N + 17L;

        long acc = hb;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ ha) + hb;

            if ((n0 & 1)  != 0) n0 += i; else n0 ^= 0x5a;
            if ((n1 & 2)  == 0) n1 += i; else n1 ^= 0x33;
            if ((n2 & 4)  != 0) n2 += i; else n2 ^= 0x77;
            if ((n3 & 1)  == 0) n3 += i; else n3 ^= 0x1f;
            if ((n4 & 8)  != 0) n4 += i; else n4 ^= 0x2b;
            if ((n5 & 16) == 0) n5 += i; else n5 ^= 0x4d;
            if ((n6 & 32) != 0) n6 += i; else n6 ^= 0x6e;
            if ((n7 & 64) == 0) n7 += i; else n7 ^= 0x9a;

            acc += n0 + n1 + n2 + n3 + n4 + n5 + n6 + n7;
        }
        return acc + ha;
    }

    /**
     * (2) The hole: a reference field that is read but never written.  The
     * holder's only stores are the two primitive fields, so before the read
     * rule the allocation looked primitive-only.
     */
    static long readOnlyRefField(int N) {
        RefHolder h = new RefHolder();
        h.a = N ^ HBASE;
        h.b = N + 17L;

        long acc = h.b;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ h.a) + h.b;
            Object r = h.ref;                                   // never stored
            acc += (r == PAYLOAD) ? 3L : (r == null ? 5L : 7L);   // null on a fresh object

            if ((n0 & 1)  != 0) n0 += i; else n0 ^= 0x5a;
            if ((n1 & 2)  == 0) n1 += i; else n1 ^= 0x33;
            if ((n2 & 4)  != 0) n2 += i; else n2 ^= 0x77;
            if ((n3 & 1)  == 0) n3 += i; else n3 ^= 0x1f;
            if ((n4 & 8)  != 0) n4 += i; else n4 ^= 0x2b;
            if ((n5 & 16) == 0) n5 += i; else n5 ^= 0x4d;
            if ((n6 & 32) != 0) n6 += i; else n6 ^= 0x6e;
            if ((n7 & 64) == 0) n7 += i; else n7 ^= 0x9a;

            acc += n0 + n1 + n2 + n3 + n4 + n5 + n6 + n7;
        }
        return acc + h.a;
    }

    static long readOnlyRefFieldOracle(int N) {
        int ha = N ^ HBASE;
        long hb = N + 17L;

        long acc = hb;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ ha) + hb;
            acc += 5L;                                          // fresh field == null

            if ((n0 & 1)  != 0) n0 += i; else n0 ^= 0x5a;
            if ((n1 & 2)  == 0) n1 += i; else n1 ^= 0x33;
            if ((n2 & 4)  != 0) n2 += i; else n2 ^= 0x77;
            if ((n3 & 1)  == 0) n3 += i; else n3 ^= 0x1f;
            if ((n4 & 8)  != 0) n4 += i; else n4 ^= 0x2b;
            if ((n5 & 16) == 0) n5 += i; else n5 ^= 0x4d;
            if ((n6 & 32) != 0) n6 += i; else n6 ^= 0x6e;
            if ((n7 & 64) == 0) n7 += i; else n7 ^= 0x9a;

            acc += n0 + n1 + n2 + n3 + n4 + n5 + n6 + n7;
        }
        return acc + ha;
    }

    /**
     * (3) The reference value only ever feeds a null test.  YuhuBlock still
     * emits the full decode (zext -> opaque lsl asm -> [base] -> inttoptr), so
     * the read is reference-shaped even though no oop "survives" it.
     */
    static long refNullTestOnly(int N) {
        RefHolder h = new RefHolder();
        h.a = N ^ HBASE;
        h.b = N + 17L;

        long acc = h.b;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ h.a) + h.b;
            if (h.ref != null) acc += h.a; else acc += 9L;

            if ((n0 & 1)  != 0) n0 += i; else n0 ^= 0x5a;
            if ((n1 & 2)  == 0) n1 += i; else n1 ^= 0x33;
            if ((n2 & 4)  != 0) n2 += i; else n2 ^= 0x77;
            if ((n3 & 1)  == 0) n3 += i; else n3 ^= 0x1f;
            if ((n4 & 8)  != 0) n4 += i; else n4 ^= 0x2b;
            if ((n5 & 16) == 0) n5 += i; else n5 ^= 0x4d;
            if ((n6 & 32) != 0) n6 += i; else n6 ^= 0x6e;
            if ((n7 & 64) == 0) n7 += i; else n7 ^= 0x9a;

            acc += n0 + n1 + n2 + n3 + n4 + n5 + n6 + n7;
        }
        return acc + h.a;
    }

    static long refNullTestOnlyOracle(int N) {
        int ha = N ^ HBASE;
        long hb = N + 17L;

        long acc = hb;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ ha) + hb;
            acc += 9L;

            if ((n0 & 1)  != 0) n0 += i; else n0 ^= 0x5a;
            if ((n1 & 2)  == 0) n1 += i; else n1 ^= 0x33;
            if ((n2 & 4)  != 0) n2 += i; else n2 ^= 0x77;
            if ((n3 & 1)  == 0) n3 += i; else n3 ^= 0x1f;
            if ((n4 & 8)  != 0) n4 += i; else n4 ^= 0x2b;
            if ((n5 & 16) == 0) n5 += i; else n5 ^= 0x4d;
            if ((n6 & 32) != 0) n6 += i; else n6 ^= 0x6e;
            if ((n7 & 64) == 0) n7 += i; else n7 ^= 0x9a;

            acc += n0 + n1 + n2 + n3 + n4 + n5 + n6 + n7;
        }
        return acc + ha;
    }

    /**
     * (4) The published read.  `h.ref` (never written => null) is stored into
     * another object's reference field.  The classifier cannot see this as an
     * escape of the holder -- neither the stored value nor the target address
     * derives from the anchor -- so only the read rule keeps the holder alive.
     * The post-run SINK.payload == null check is the semantic backstop: an
     * undef read would publish a random pointer here.
     */
    static long refReadPublishedToHeap(int N) {
        RefHolder h = new RefHolder();
        h.a = N ^ HBASE;
        h.b = N + 17L;

        long acc = h.b;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ h.a) + h.b;
            SINK.payload = h.ref;
            acc += (h.ref == null) ? 1L : 2L;

            if ((n0 & 1)  != 0) n0 += i; else n0 ^= 0x5a;
            if ((n1 & 2)  == 0) n1 += i; else n1 ^= 0x33;
            if ((n2 & 4)  != 0) n2 += i; else n2 ^= 0x77;
            if ((n3 & 1)  == 0) n3 += i; else n3 ^= 0x1f;
            if ((n4 & 8)  != 0) n4 += i; else n4 ^= 0x2b;
            if ((n5 & 16) == 0) n5 += i; else n5 ^= 0x4d;
            if ((n6 & 32) != 0) n6 += i; else n6 ^= 0x6e;
            if ((n7 & 64) == 0) n7 += i; else n7 ^= 0x9a;

            acc += n0 + n1 + n2 + n3 + n4 + n5 + n6 + n7;
        }
        return acc + h.a;
    }

    static long refReadPublishedToHeapOracle(int N) {
        int ha = N ^ HBASE;
        long hb = N + 17L;

        long acc = hb;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ ha) + hb;
            acc += 1L;                                          // read == null

            if ((n0 & 1)  != 0) n0 += i; else n0 ^= 0x5a;
            if ((n1 & 2)  == 0) n1 += i; else n1 ^= 0x33;
            if ((n2 & 4)  != 0) n2 += i; else n2 ^= 0x77;
            if ((n3 & 1)  == 0) n3 += i; else n3 ^= 0x1f;
            if ((n4 & 8)  != 0) n4 += i; else n4 ^= 0x2b;
            if ((n5 & 16) == 0) n5 += i; else n5 ^= 0x4d;
            if ((n6 & 32) != 0) n6 += i; else n6 ^= 0x6e;
            if ((n7 & 64) == 0) n7 += i; else n7 ^= 0x9a;

            acc += n0 + n1 + n2 + n3 + n4 + n5 + n6 + n7;
        }
        return acc + ha;
    }

    /**
     * (5) Written and read back: graded by the store side as well, kept as the
     * regression guard that the new read rule does not replace it.  Reads the
     * field through a phi-free path so the value is live across the loop.
     */
    static long refStoredThenReadBack(int N) {
        WRHolder h = new WRHolder();
        h.a = N ^ HBASE;
        h.ref = PAYLOAD;

        long acc = h.a;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ h.a);
            acc += (h.ref == PAYLOAD) ? 11L : 13L;

            if ((n0 & 1)  != 0) n0 += i; else n0 ^= 0x5a;
            if ((n1 & 2)  == 0) n1 += i; else n1 ^= 0x33;
            if ((n2 & 4)  != 0) n2 += i; else n2 ^= 0x77;
            if ((n3 & 1)  == 0) n3 += i; else n3 ^= 0x1f;
            if ((n4 & 8)  != 0) n4 += i; else n4 ^= 0x2b;
            if ((n5 & 16) == 0) n5 += i; else n5 ^= 0x4d;
            if ((n6 & 32) != 0) n6 += i; else n6 ^= 0x6e;
            if ((n7 & 64) == 0) n7 += i; else n7 ^= 0x9a;

            acc += n0 + n1 + n2 + n3 + n4 + n5 + n6 + n7;
        }
        return acc + h.a;
    }

    static long refStoredThenReadBackOracle(int N) {
        int ha = N ^ HBASE;

        long acc = ha;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ ha);
            acc += 11L;

            if ((n0 & 1)  != 0) n0 += i; else n0 ^= 0x5a;
            if ((n1 & 2)  == 0) n1 += i; else n1 ^= 0x33;
            if ((n2 & 4)  != 0) n2 += i; else n2 ^= 0x77;
            if ((n3 & 1)  == 0) n3 += i; else n3 ^= 0x1f;
            if ((n4 & 8)  != 0) n4 += i; else n4 ^= 0x2b;
            if ((n5 & 16) == 0) n5 += i; else n5 ^= 0x4d;
            if ((n6 & 32) != 0) n6 += i; else n6 ^= 0x6e;
            if ((n7 & 64) == 0) n7 += i; else n7 ^= 0x9a;

            acc += n0 + n1 + n2 + n3 + n4 + n5 + n6 + n7;
        }
        return acc + ha;
    }

    /**
     * (5b) The self-referential store: `h.ref = h`.  Still NoEscape -- the store's address
     * and its value both derive from the same anchor, so it writes INTO the object instead
     * of handing it somewhere -- but it is the one reference field that has no mirror at
     * all: what a deoptimization would have to restore is the address of the stack clone,
     * encoded as a narrowOop, which nothing may denote and nothing can rebuild once the
     * frame is gone.  classifyAllocation records it as RefFieldFacts::SelfRefStore, and the
     * driver refuses the candidate on that fact alone -- no barrier-region check has to
     * agree (scenario 5).  The field is read back through an identity test, never
     * dereferenced, so the fixture also proves the store itself survived.
     */
    static long selfRefFieldStore(int N) {
        WRHolder h = new WRHolder();
        h.a = N ^ HBASE;
        h.ref = h;

        long acc = h.a;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ h.a);
            acc += (h.ref == h) ? 17L : 19L;

            if ((n0 & 1)  != 0) n0 += i; else n0 ^= 0x5a;
            if ((n1 & 2)  == 0) n1 += i; else n1 ^= 0x33;
            if ((n2 & 4)  != 0) n2 += i; else n2 ^= 0x77;
            if ((n3 & 1)  == 0) n3 += i; else n3 ^= 0x1f;
            if ((n4 & 8)  != 0) n4 += i; else n4 ^= 0x2b;
            if ((n5 & 16) == 0) n5 += i; else n5 ^= 0x4d;
            if ((n6 & 32) != 0) n6 += i; else n6 ^= 0x6e;
            if ((n7 & 64) == 0) n7 += i; else n7 ^= 0x9a;

            acc += n0 + n1 + n2 + n3 + n4 + n5 + n6 + n7;
        }
        return acc + h.a;
    }

    static long selfRefFieldStoreOracle(int N) {
        int ha = N ^ HBASE;

        long acc = ha;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ ha);
            acc += 17L;

            if ((n0 & 1)  != 0) n0 += i; else n0 ^= 0x5a;
            if ((n1 & 2)  == 0) n1 += i; else n1 ^= 0x33;
            if ((n2 & 4)  != 0) n2 += i; else n2 ^= 0x77;
            if ((n3 & 1)  == 0) n3 += i; else n3 ^= 0x1f;
            if ((n4 & 8)  != 0) n4 += i; else n4 ^= 0x2b;
            if ((n5 & 16) == 0) n5 += i; else n5 ^= 0x4d;
            if ((n6 & 32) != 0) n6 += i; else n6 ^= 0x6e;
            if ((n7 & 64) == 0) n7 += i; else n7 ^= 0x9a;

            acc += n0 + n1 + n2 + n3 + n4 + n5 + n6 + n7;
        }
        return acc + ha;
    }

    /**
     * (6) The load-side volatile grading.  `vc` is a volatile primitive that this
     * method only reads: neither the reference rules nor the store-side volatile
     * rule can see it, yet promoting the clone would drop the only volatile access
     * in the function.  A freshly allocated int field is 0, so the arithmetic
     * contribution is exactly nothing.
     */
    static long volatilePrimFieldRead(int N) {
        VolHolder h = new VolHolder();
        h.a = N ^ HBASE;

        long acc = h.a;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ h.a);
            acc += h.vc;

            if ((n0 & 1)  != 0) n0 += i; else n0 ^= 0x5a;
            if ((n1 & 2)  == 0) n1 += i; else n1 ^= 0x33;
            if ((n2 & 4)  != 0) n2 += i; else n2 ^= 0x77;
            if ((n3 & 1)  == 0) n3 += i; else n3 ^= 0x1f;
            if ((n4 & 8)  != 0) n4 += i; else n4 ^= 0x2b;
            if ((n5 & 16) == 0) n5 += i; else n5 ^= 0x4d;
            if ((n6 & 32) != 0) n6 += i; else n6 ^= 0x6e;
            if ((n7 & 64) == 0) n7 += i; else n7 ^= 0x9a;

            acc += n0 + n1 + n2 + n3 + n4 + n5 + n6 + n7;
        }
        return acc + h.vc;
    }

    static long volatilePrimFieldReadOracle(int N) {
        int ha = N ^ HBASE;

        long acc = ha;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ ha);

            if ((n0 & 1)  != 0) n0 += i; else n0 ^= 0x5a;
            if ((n1 & 2)  == 0) n1 += i; else n1 ^= 0x33;
            if ((n2 & 4)  != 0) n2 += i; else n2 ^= 0x77;
            if ((n3 & 1)  == 0) n3 += i; else n3 ^= 0x1f;
            if ((n4 & 8)  != 0) n4 += i; else n4 ^= 0x2b;
            if ((n5 & 16) == 0) n5 += i; else n5 ^= 0x4d;
            if ((n6 & 32) != 0) n6 += i; else n6 ^= 0x6e;
            if ((n7 & 64) == 0) n7 += i; else n7 ^= 0x9a;

            acc += n0 + n1 + n2 + n3 + n4 + n5 + n6 + n7;
        }
        return acc;
    }

    /**
     * (7) Two independent (disjoint) synchronized blocks, each locking its OWN
     * reference-field holder -- the common "two separate locks in one method"
     * shape.  A single such lockee is scalarized under +YuhuLockElision (Phase
     * C.1, the region here is call/poll-free).  Phase C.3a lifted the old
     * "bail on a second distinct lockee" limit by stamping each lock region with
     * a unique id, so BOTH holders are now elided AND scalar-replaced: each
     * anchor's own monitorenter/monitorexit stub calls and BasicObjectLock slot
     * store are removed independently, and neither sees the other's region.
     * This is the shape we want to confirm we are good with: the result must be
     * bit-identical to the allocation-free oracle with the flags off, with
     * +YuhuLockElision +YuhuScalarReplacement on, and under DeoptimizeALot.  The
     * oracle is the invariant; scenario 8 also asserts the C.3a elision+scalarize
     * line actually fired for this method.
     */
    static class SyncRefHolder { int a; Object ref; }

    static long twoIndependentSyncBlocks(int N) {
        SyncRefHolder h1 = new SyncRefHolder();
        SyncRefHolder h2 = new SyncRefHolder();
        h1.a = N ^ HBASE;
        h2.a = (N ^ HBASE) + 1;
        h1.ref = PAYLOAD;
        h2.ref = PAYLOAD;
        synchronized (h1) {
            int k1 = (h1.ref == PAYLOAD) ? 1 : 0;   // always 1; reads the ref field in-region
            h1.a = h1.a * 3 + k1;
        }
        synchronized (h2) {
            int k2 = (h2.ref == PAYLOAD) ? 1 : 0;   // always 1
            h2.a = h2.a * 5 + k2;
        }

        long acc = 0;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ h1.a) + h2.a;

            if ((n0 & 1)  != 0) n0 += i; else n0 ^= 0x5a;
            if ((n1 & 2)  == 0) n1 += i; else n1 ^= 0x33;
            if ((n2 & 4)  != 0) n2 += i; else n2 ^= 0x77;
            if ((n3 & 1)  == 0) n3 += i; else n3 ^= 0x1f;
            if ((n4 & 8)  != 0) n4 += i; else n4 ^= 0x2b;
            if ((n5 & 16) == 0) n5 += i; else n5 ^= 0x4d;
            if ((n6 & 32) != 0) n6 += i; else n6 ^= 0x6e;
            if ((n7 & 64) == 0) n7 += i; else n7 ^= 0x9a;

            acc += n0 + n1 + n2 + n3 + n4 + n5 + n6 + n7;
        }
        return acc + h1.a + h2.a;
    }

    static long twoIndependentSyncBlocksOracle(int N) {
        int ha1 = N ^ HBASE;
        int ha2 = (N ^ HBASE) + 1;
        ha1 = ha1 * 3 + 1;                 // k1 == 1
        ha2 = ha2 * 5 + 1;                 // k2 == 1

        long acc = 0;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ ha1) + ha2;

            if ((n0 & 1)  != 0) n0 += i; else n0 ^= 0x5a;
            if ((n1 & 2)  == 0) n1 += i; else n1 ^= 0x33;
            if ((n2 & 4)  != 0) n2 += i; else n2 ^= 0x77;
            if ((n3 & 1)  == 0) n3 += i; else n3 ^= 0x1f;
            if ((n4 & 8)  != 0) n4 += i; else n4 ^= 0x2b;
            if ((n5 & 16) == 0) n5 += i; else n5 ^= 0x4d;
            if ((n6 & 32) != 0) n6 += i; else n6 ^= 0x6e;
            if ((n7 & 64) == 0) n7 += i; else n7 ^= 0x9a;

            acc += n0 + n1 + n2 + n3 + n4 + n5 + n6 + n7;
        }
        return acc + ha1 + ha2;
    }

    /**
     * (8) Nested synchronized blocks -- the rare "one lock inside another"
     * shape (`synchronized (h1) { synchronized (h2) { ... } }`).  Phase C.3a
     * attributes locks by region id, which handles DISJOINT blocks but not the
     * nesting hazard: the OUTER holder h1's region contains h2's monitor, so
     * eliding h1 would leave a safepoint live under two eliminated owners, which
     * the current single-lock-object_index DeoptBundle cannot describe -> h1 is
     * deliberately kept (retained-lock line).  The INNER holder h2, whose region
     * is clean, is still elided + scalarized.  Cheap to add alongside (7) and
     * pins the same correctness invariant for the nested shape; lifting the outer
     * veto is Phase C.3b (a per-monitor owner list).
     */
    static long nestedSyncBlocks(int N) {
        SyncRefHolder h1 = new SyncRefHolder();
        SyncRefHolder h2 = new SyncRefHolder();
        h1.a = N ^ HBASE;
        h2.a = (N ^ HBASE) + 2;
        h1.ref = PAYLOAD;
        h2.ref = PAYLOAD;
        synchronized (h1) {
            synchronized (h2) {
                int k1 = (h1.ref == PAYLOAD) ? 1 : 0;   // always 1
                int k2 = (h2.ref == PAYLOAD) ? 1 : 0;   // always 1
                h1.a = h1.a * 3 + k1;
                h2.a = h2.a * 7 + k2;
            }
        }

        long acc = 0;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ h1.a) + h2.a;

            if ((n0 & 1)  != 0) n0 += i; else n0 ^= 0x5a;
            if ((n1 & 2)  == 0) n1 += i; else n1 ^= 0x33;
            if ((n2 & 4)  != 0) n2 += i; else n2 ^= 0x77;
            if ((n3 & 1)  == 0) n3 += i; else n3 ^= 0x1f;
            if ((n4 & 8)  != 0) n4 += i; else n4 ^= 0x2b;
            if ((n5 & 16) == 0) n5 += i; else n5 ^= 0x4d;
            if ((n6 & 32) != 0) n6 += i; else n6 ^= 0x6e;
            if ((n7 & 64) == 0) n7 += i; else n7 ^= 0x9a;

            acc += n0 + n1 + n2 + n3 + n4 + n5 + n6 + n7;
        }
        return acc + h1.a + h2.a;
    }

    static long nestedSyncBlocksOracle(int N) {
        int ha1 = N ^ HBASE;
        int ha2 = (N ^ HBASE) + 2;
        ha1 = ha1 * 3 + 1;                 // k1 == 1
        ha2 = ha2 * 7 + 1;                 // k2 == 1

        long acc = 0;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ ha1) + ha2;

            if ((n0 & 1)  != 0) n0 += i; else n0 ^= 0x5a;
            if ((n1 & 2)  == 0) n1 += i; else n1 ^= 0x33;
            if ((n2 & 4)  != 0) n2 += i; else n2 ^= 0x77;
            if ((n3 & 1)  == 0) n3 += i; else n3 ^= 0x1f;
            if ((n4 & 8)  != 0) n4 += i; else n4 ^= 0x2b;
            if ((n5 & 16) == 0) n5 += i; else n5 ^= 0x4d;
            if ((n6 & 32) != 0) n6 += i; else n6 ^= 0x6e;
            if ((n7 & 64) == 0) n7 += i; else n7 ^= 0x9a;

            acc += n0 + n1 + n2 + n3 + n4 + n5 + n6 + n7;
        }
        return acc + ha1 + ha2;
    }

    /**
     * (9) Two independent synchronized blocks over the SAME lockee object -- the
     * shape that motivated the per-region id.  Unlike (7) (two distinct lockees) and
     * (8) (nested), here both `synchronized (h)` regions reuse ONE BasicObjectLock
     * slot at the same monitor depth (0) and store the SAME anchor into it, so the
     * slot, the depth and the stored oop are all identical between the two regions.
     * Only the region id stamped on each monitorenter / monitorexit / monitor.slot
     * separates them: acquire_lock mints a fresh id per region and records it on the
     * per-compile frame for the depth, release_lock mirrors the id that is live at
     * that depth when its exit is emitted, and the second block's enter overwrites
     * the depth entry only AFTER the first block's exit has already read it (bytecode
     * order).  Both regions are call/poll-free, so +YuhuLockElision (Phase C.3a)
     * should elide BOTH and scalar-replace the single holder once.  The oracle pins
     * the semantic invariant; the script's scenario 8 asserts the elision actually
     * fired and that the value matches with the flags off, on, and under
     * DeoptimizeALot.
     */
    static long twoSyncBlocksSameLockee(int N) {
        SyncRefHolder h = new SyncRefHolder();
        h.a = N ^ HBASE;
        h.ref = PAYLOAD;
        synchronized (h) {
            int k1 = (h.ref == PAYLOAD) ? 1 : 0;   // always 1; first region
            h.a = h.a * 3 + k1;
        }
        synchronized (h) {
            int k2 = (h.ref == PAYLOAD) ? 2 : 0;   // always 2; same lockee, second region
            h.a = h.a * 5 + k2;
        }

        long acc = 0;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ h.a);

            if ((n0 & 1)  != 0) n0 += i; else n0 ^= 0x5a;
            if ((n1 & 2)  == 0) n1 += i; else n1 ^= 0x33;
            if ((n2 & 4)  != 0) n2 += i; else n2 ^= 0x77;
            if ((n3 & 1)  == 0) n3 += i; else n3 ^= 0x1f;
            if ((n4 & 8)  != 0) n4 += i; else n4 ^= 0x2b;
            if ((n5 & 16) == 0) n5 += i; else n5 ^= 0x4d;
            if ((n6 & 32) != 0) n6 += i; else n6 ^= 0x6e;
            if ((n7 & 64) == 0) n7 += i; else n7 ^= 0x9a;

            acc += n0 + n1 + n2 + n3 + n4 + n5 + n6 + n7;
        }
        return acc + h.a;
    }

    static long twoSyncBlocksSameLockeeOracle(int N) {
        int ha = N ^ HBASE;
        ha = ha * 3 + 1;                   // first region: k1 == 1
        ha = ha * 5 + 2;                   // second region: k2 == 2

        long acc = 0;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ ha);

            if ((n0 & 1)  != 0) n0 += i; else n0 ^= 0x5a;
            if ((n1 & 2)  == 0) n1 += i; else n1 ^= 0x33;
            if ((n2 & 4)  != 0) n2 += i; else n2 ^= 0x77;
            if ((n3 & 1)  == 0) n3 += i; else n3 ^= 0x1f;
            if ((n4 & 8)  != 0) n4 += i; else n4 ^= 0x2b;
            if ((n5 & 16) == 0) n5 += i; else n5 ^= 0x4d;
            if ((n6 & 32) != 0) n6 += i; else n6 ^= 0x6e;
            if ((n7 & 64) == 0) n7 += i; else n7 ^= 0x9a;

            acc += n0 + n1 + n2 + n3 + n4 + n5 + n6 + n7;
        }
        return acc + ha;
    }

    /**
     * (10) Re-entrant nesting across a foreign lockee: `synchronized (h1) {
     * synchronized (h2) { synchronized (h1) { ... } } }`.  This is the shape that
     * forces monitor depth to be tracked PER REGION rather than aggregated per
     * anchor: h1 is acquired twice (depths 0 and 2) around the unrelated h2 (depth
     * 1).  Collapsing h1 to a single max-depth would make h2 look like a sibling of
     * h1 and stop the hazard walk early.  Instead each synchronized block mints its
     * own region id and carries its own tagged depth, so elision records the h1 owner
     * at depth 0, the h2 owner at depth 1 and the re-entrant h1 owner at depth 2.
     * Semantically the inner `synchronized (h1)` re-enters a monitor this thread
     * already holds, so the computed result is identical with and without elision --
     * the oracle only checks that invariant (scenario 8 in the runner).
     */
    static long reentrantAcrossForeignLock(int N) {
        SyncRefHolder h1 = new SyncRefHolder();
        SyncRefHolder h2 = new SyncRefHolder();
        h1.a = N ^ HBASE;
        h2.a = (N ^ HBASE) + 3;
        h1.ref = PAYLOAD;
        h2.ref = PAYLOAD;
        synchronized (h1) {                 // depth 0: h1
            synchronized (h2) {             // depth 1: h2 (foreign lockee)
                synchronized (h1) {         // depth 2: h1 again (re-entrant)
                    int k1 = (h1.ref == PAYLOAD) ? 1 : 0;   // always 1
                    int k2 = (h2.ref == PAYLOAD) ? 1 : 0;   // always 1
                    h1.a = h1.a * 3 + k1;
                    h2.a = h2.a * 7 + k2;
                }
            }
        }

        long acc = 0;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ h1.a) + h2.a;

            if ((n0 & 1)  != 0) n0 += i; else n0 ^= 0x5a;
            if ((n1 & 2)  == 0) n1 += i; else n1 ^= 0x33;
            if ((n2 & 4)  != 0) n2 += i; else n2 ^= 0x77;
            if ((n3 & 1)  == 0) n3 += i; else n3 ^= 0x1f;
            if ((n4 & 8)  != 0) n4 += i; else n4 ^= 0x2b;
            if ((n5 & 16) == 0) n5 += i; else n5 ^= 0x4d;
            if ((n6 & 32) != 0) n6 += i; else n6 ^= 0x6e;
            if ((n7 & 64) == 0) n7 += i; else n7 ^= 0x9a;

            acc += n0 + n1 + n2 + n3 + n4 + n5 + n6 + n7;
        }
        return acc + h1.a + h2.a;
    }

    static long reentrantAcrossForeignLockOracle(int N) {
        int ha1 = N ^ HBASE;
        int ha2 = (N ^ HBASE) + 3;
        ha1 = ha1 * 3 + 1;                 // k1 == 1
        ha2 = ha2 * 7 + 1;                 // k2 == 1

        long acc = 0;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ ha1) + ha2;

            if ((n0 & 1)  != 0) n0 += i; else n0 ^= 0x5a;
            if ((n1 & 2)  == 0) n1 += i; else n1 ^= 0x33;
            if ((n2 & 4)  != 0) n2 += i; else n2 ^= 0x77;
            if ((n3 & 1)  == 0) n3 += i; else n3 ^= 0x1f;
            if ((n4 & 8)  != 0) n4 += i; else n4 ^= 0x2b;
            if ((n5 & 16) == 0) n5 += i; else n5 ^= 0x4d;
            if ((n6 & 32) != 0) n6 += i; else n6 ^= 0x6e;
            if ((n7 & 64) == 0) n7 += i; else n7 ^= 0x9a;

            acc += n0 + n1 + n2 + n3 + n4 + n5 + n6 + n7;
        }
        return acc + ha1 + ha2;
    }

    // ---------------------------------------------------------------------
    // Return-slot / frame-handoff fixtures: the `B b = factory(); b.readField()`
    // idiom.  A tiny factory (newHolder) allocates and returns an object; once it is
    // inlined through Path B the result is written to the per-scope return slot
    // (YuhuTopLevelBlock::handle_return) and reloaded by the caller, so the anchor reaches
    // the caller as a `store %return_slot` / `load %return_slot` pair instead of through
    // SSA.  classifyAllocation crosses that hop (Out_Handoff.FollowedReload,
    // yuhuEscapeAnalysis.cpp:1019-1081) and scalarReplace step 1b forwards the reload to the
    // stack object.  These two fixtures are the return-slot counterparts of
    // primitiveOnlyControl / refReadPublishedToHeap above: the confined one must still
    // scalarize (the marker is ", via frame handoff"), the publishing one must be graded
    // GlobalEscape across the followed reload and keep its heap body.
    // ---------------------------------------------------------------------

    /** Factory whose `new` is handed back to the caller through the return slot. */
    static PrimHolder newHolder(int x) {
        PrimHolder h = new PrimHolder();
        h.a = x;
        h.b = x + 17L;
        return h;
    }

    /**
     * (12) The confined return-slot handoff.  The caller takes the object newHolder
     * allocated and returned and only ever READS its primitive fields, so nothing on the
     * far side of the reload escapes: the followed reload stays confined and the object is
     * scalar-replaced, with the handoff recorded as
     * "(primitive-only, scalar-replaced, via frame handoff)".  The arithmetic mirrors
     * primitiveOnlyControl, so the oracle is the same shape -- only the construction moved
     * behind a return slot (note newHolder sets b from the SAME x = N ^ HBASE, unlike
     * primitiveOnlyControl's b = N + 17L, so the oracle uses (N ^ HBASE) + 17L).
     */
    static long factoryReturnConfined(int N) {
        PrimHolder h = newHolder(N ^ HBASE);   // inlinee allocates, returns via %return_slot

        long acc = h.b;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ h.a) + h.b;

            if ((n0 & 1)  != 0) n0 += i; else n0 ^= 0x5a;
            if ((n1 & 2)  == 0) n1 += i; else n1 ^= 0x33;
            if ((n2 & 4)  != 0) n2 += i; else n2 ^= 0x77;
            if ((n3 & 1)  == 0) n3 += i; else n3 ^= 0x1f;
            if ((n4 & 8)  != 0) n4 += i; else n4 ^= 0x2b;
            if ((n5 & 16) == 0) n5 += i; else n5 ^= 0x4d;
            if ((n6 & 32) != 0) n6 += i; else n6 ^= 0x6e;
            if ((n7 & 64) == 0) n7 += i; else n7 ^= 0x9a;

            acc += n0 + n1 + n2 + n3 + n4 + n5 + n6 + n7;
        }
        return acc + h.a;
    }

    static long factoryReturnConfinedOracle(int N) {
        int ha = N ^ HBASE;
        long hb = (N ^ HBASE) + 17L;

        long acc = hb;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ ha) + hb;

            if ((n0 & 1)  != 0) n0 += i; else n0 ^= 0x5a;
            if ((n1 & 2)  == 0) n1 += i; else n1 ^= 0x33;
            if ((n2 & 4)  != 0) n2 += i; else n2 ^= 0x77;
            if ((n3 & 1)  == 0) n3 += i; else n3 ^= 0x1f;
            if ((n4 & 8)  != 0) n4 += i; else n4 ^= 0x2b;
            if ((n5 & 16) == 0) n5 += i; else n5 ^= 0x4d;
            if ((n6 & 32) != 0) n6 += i; else n6 ^= 0x6e;
            if ((n7 & 64) == 0) n7 += i; else n7 ^= 0x9a;

            acc += n0 + n1 + n2 + n3 + n4 + n5 + n6 + n7;
        }
        return acc + ha;
    }

    /**
     * (13) The reloaded value escapes through a foreign store: after newHolder hands the
     * object back through the return slot, the caller stores it into a static heap field.
     * The escape is on the FAR side of the followed reload, so this is the negative half of
     * the same crossing -- the object must be graded GlobalEscape ("stored as a value into
     * foreign memory") and keep its real heap body.  main() reads the published object back
     * through SINK_HOLDER.payload (guarded by an instanceof so a mis-scalarized null fails
     * rather than crashing), which is the semantic proof that the handoff was not nullified.
     */
    static long factoryReturnPublished(int N) {
        PrimHolder h = newHolder(N ^ HBASE);   // return-slot handoff
        SINK_HOLDER.payload = h;               // far side of the reload: foreign store -> GlobalEscape

        long acc = h.b;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ h.a) + h.b;

            if ((n0 & 1)  != 0) n0 += i; else n0 ^= 0x5a;
            if ((n1 & 2)  == 0) n1 += i; else n1 ^= 0x33;
            if ((n2 & 4)  != 0) n2 += i; else n2 ^= 0x77;
            if ((n3 & 1)  == 0) n3 += i; else n3 ^= 0x1f;
            if ((n4 & 8)  != 0) n4 += i; else n4 ^= 0x2b;
            if ((n5 & 16) == 0) n5 += i; else n5 ^= 0x4d;
            if ((n6 & 32) != 0) n6 += i; else n6 ^= 0x6e;
            if ((n7 & 64) == 0) n7 += i; else n7 ^= 0x9a;

            acc += n0 + n1 + n2 + n3 + n4 + n5 + n6 + n7;
        }
        return acc + h.a;
    }

    static long factoryReturnPublishedOracle(int N) {
        // Same arithmetic as factoryReturnConfinedOracle: the static store is a side effect
        // that never changes the holder's own fields.
        int ha = N ^ HBASE;
        long hb = (N ^ HBASE) + 17L;

        long acc = hb;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ ha) + hb;

            if ((n0 & 1)  != 0) n0 += i; else n0 ^= 0x5a;
            if ((n1 & 2)  == 0) n1 += i; else n1 ^= 0x33;
            if ((n2 & 4)  != 0) n2 += i; else n2 ^= 0x77;
            if ((n3 & 1)  == 0) n3 += i; else n3 ^= 0x1f;
            if ((n4 & 8)  != 0) n4 += i; else n4 ^= 0x2b;
            if ((n5 & 16) == 0) n5 += i; else n5 ^= 0x4d;
            if ((n6 & 32) != 0) n6 += i; else n6 ^= 0x6e;
            if ((n7 & 64) == 0) n7 += i; else n7 ^= 0x9a;

            acc += n0 + n1 + n2 + n3 + n4 + n5 + n6 + n7;
        }
        return acc + ha;
    }

    /**
     * (14) The iterator.next shape.  Unlike factoryReturnConfined's single loop-invariant
     * holder, a fresh element is allocated and returned from a helper INSIDE the loop -- one
     * return-slot handoff per iteration, exactly the `Element e = it.next(); e.field` idiom
     * that dominates real allocation sites.  nextElement is inlined through Path B, so each
     * iteration's `new` reaches the caller as a store->%return_slot / load pair; the caller
     * only READS the reloaded element's primitive fields, so every hop stays confined ->
     * NoEscape, primitive-only, scalar-replaced (", via frame handoff") -- provided the helper
     * AND its <init> inline, i.e. YuhuMaxInlineLevel is raised so the nested initializer is
     * flattened rather than left as a residual !yuhu.init_confined call that isSROAPromotable
     * would veto (which would still make this a correct, just non-scalarized, NoEscape).
     */
    static PrimHolder nextElement(int x) {
        PrimHolder e = new PrimHolder();
        e.a = x;
        e.b = x * 3L + 1;
        return e;
    }

    static long iteratorNextConfined(int N) {
        long acc = 0;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            PrimHolder e = nextElement(i);   // fresh element returned via %return_slot each iteration
            acc += (i ^ e.a) + e.b;          // caller reads only the reloaded element's fields -> confined

            if ((n0 & 1)  != 0) n0 += i; else n0 ^= 0x5a;
            if ((n1 & 2)  == 0) n1 += i; else n1 ^= 0x33;
            if ((n2 & 4)  != 0) n2 += i; else n2 ^= 0x77;
            if ((n3 & 1)  == 0) n3 += i; else n3 ^= 0x1f;
            if ((n4 & 8)  != 0) n4 += i; else n4 ^= 0x2b;
            if ((n5 & 16) == 0) n5 += i; else n5 ^= 0x4d;
            if ((n6 & 32) != 0) n6 += i; else n6 ^= 0x6e;
            if ((n7 & 64) == 0) n7 += i; else n7 ^= 0x9a;

            acc += n0 + n1 + n2 + n3 + n4 + n5 + n6 + n7;
        }
        return acc;
    }

    static long iteratorNextConfinedOracle(int N) {
        // e.a == i, e.b == i*3+1, so (i ^ e.a) == 0 and each element contributes 3*i+1.
        long acc = 0;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += 3L * i + 1;

            if ((n0 & 1)  != 0) n0 += i; else n0 ^= 0x5a;
            if ((n1 & 2)  == 0) n1 += i; else n1 ^= 0x33;
            if ((n2 & 4)  != 0) n2 += i; else n2 ^= 0x77;
            if ((n3 & 1)  == 0) n3 += i; else n3 ^= 0x1f;
            if ((n4 & 8)  != 0) n4 += i; else n4 ^= 0x2b;
            if ((n5 & 16) == 0) n5 += i; else n5 ^= 0x4d;
            if ((n6 & 32) != 0) n6 += i; else n6 ^= 0x6e;
            if ((n7 & 64) == 0) n7 += i; else n7 ^= 0x9a;

            acc += n0 + n1 + n2 + n3 + n4 + n5 + n6 + n7;
        }
        return acc;
    }

    static long check(String tag, long got, long want) {
        if (got != want) {
            System.out.println("FAIL: " + tag + ": got " + got + " want " + want);
            System.exit(1);
        }
        return 0;
    }

    public static void main(String[] args) throws Exception {
        final int warmN    = 32;
        final int warmIter = 200_000;

        for (int w = 0; w < warmIter; w++) {
            check("warm-control", primitiveOnlyControl(warmN),
                  primitiveOnlyControlOracle(warmN));
            check("warm-readOnly", readOnlyRefField(warmN),
                  readOnlyRefFieldOracle(warmN));
            check("warm-nullTest", refNullTestOnly(warmN),
                  refNullTestOnlyOracle(warmN));
            check("warm-publish", refReadPublishedToHeap(warmN),
                  refReadPublishedToHeapOracle(warmN));
            check("warm-storedRead", refStoredThenReadBack(warmN),
                  refStoredThenReadBackOracle(warmN));
            check("warm-selfRef", selfRefFieldStore(warmN),
                  selfRefFieldStoreOracle(warmN));
            check("warm-volatile", volatilePrimFieldRead(warmN),
                  volatilePrimFieldReadOracle(warmN));
            check("warm-twoSync", twoIndependentSyncBlocks(warmN),
                  twoIndependentSyncBlocksOracle(warmN));
            check("warm-nestedSync", nestedSyncBlocks(warmN),
                  nestedSyncBlocksOracle(warmN));
            check("warm-twoSameLockee", twoSyncBlocksSameLockee(warmN),
                  twoSyncBlocksSameLockeeOracle(warmN));
            check("warm-reentrantAcrossForeign", reentrantAcrossForeignLock(warmN),
                  reentrantAcrossForeignLockOracle(warmN));
            check("warm-factoryConfined", factoryReturnConfined(warmN),
                  factoryReturnConfinedOracle(warmN));
            check("warm-factoryPublished", factoryReturnPublished(warmN),
                  factoryReturnPublishedOracle(warmN));
            check("warm-iteratorNext", iteratorNextConfined(warmN),
                  iteratorNextConfinedOracle(warmN));
        }

        final int bigN = 100_000;
        for (int w = 0; w < 20; w++) {
            check("big-control", primitiveOnlyControl(bigN),
                  primitiveOnlyControlOracle(bigN));
            check("big-readOnly", readOnlyRefField(bigN),
                  readOnlyRefFieldOracle(bigN));
            check("big-nullTest", refNullTestOnly(bigN),
                  refNullTestOnlyOracle(bigN));
            check("big-publish", refReadPublishedToHeap(bigN),
                  refReadPublishedToHeapOracle(bigN));
            check("big-storedRead", refStoredThenReadBack(bigN),
                  refStoredThenReadBackOracle(bigN));
            check("big-selfRef", selfRefFieldStore(bigN),
                  selfRefFieldStoreOracle(bigN));
            check("big-volatile", volatilePrimFieldRead(bigN),
                  volatilePrimFieldReadOracle(bigN));
            check("big-twoSync", twoIndependentSyncBlocks(bigN),
                  twoIndependentSyncBlocksOracle(bigN));
            check("big-nestedSync", nestedSyncBlocks(bigN),
                  nestedSyncBlocksOracle(bigN));
            check("big-twoSameLockee", twoSyncBlocksSameLockee(bigN),
                  twoSyncBlocksSameLockeeOracle(bigN));
            check("big-reentrantAcrossForeign", reentrantAcrossForeignLock(bigN),
                  reentrantAcrossForeignLockOracle(bigN));
            check("big-factoryConfined", factoryReturnConfined(bigN),
                  factoryReturnConfinedOracle(bigN));
            check("big-factoryPublished", factoryReturnPublished(bigN),
                  factoryReturnPublishedOracle(bigN));
            check("big-iteratorNext", iteratorNextConfined(bigN),
                  iteratorNextConfinedOracle(bigN));
        }

        // The publication fixture must have run through the compiled arm, and
        // what it published must be the real null of a freshly allocated field.
        // NB: never dereference SINK.payload here -- on a pre-fix build it can
        // be an arbitrary pointer, so only the identity-vs-null test is safe.
        if (SINK.payload != null) {
            System.out.println("FAIL: refReadPublishedToHeap published a non-null"
                               + " reference read from a never-written field");
            System.exit(1);
        }

        // factoryReturnPublished handed a LIVE holder across the return-slot reload into
        // SINK_HOLDER.payload: it is GlobalEscape, so it is never scalar-replaced and the
        // stored reference is a real heap oop whose fields survive.  A build that
        // mis-scalarized the handoff would leave the slot nullified, so read it back through
        // an instanceof guard first (a null there fails cleanly instead of crashing).
        Object published = SINK_HOLDER.payload;
        if (!(published instanceof PrimHolder)) {
            System.out.println("FAIL: factoryReturnPublished did not publish a live"
                               + " PrimHolder across the return-slot handoff");
            System.exit(1);
        }
        PrimHolder ph = (PrimHolder) published;
        long wantPubA = bigN ^ HBASE;
        long wantPubB = (bigN ^ HBASE) + 17L;
        if (ph.a != wantPubA || ph.b != wantPubB) {
            System.out.println("FAIL: factoryReturnPublished payload fields wrong:"
                               + " a=" + ph.a + " want " + wantPubA
                               + ", b=" + ph.b + " want " + wantPubB);
            System.exit(1);
        }

        System.out.println("EscRefFieldTest: ALL OK");
    }
}
