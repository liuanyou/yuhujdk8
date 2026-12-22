package com.example;

/**
 * Fixture for Yuhu tier-6 escape analysis (flags: YuhuEscapeAnalysis,
 * YuhuTraceEscapeAnalysis, YuhuInlineInitializers, YuhuTraceInlineInitializers).
 *
 * Milestone M2 is analysis-only: the pass classifies each allocation but
 * changes nothing.  Milestone M3-pre widened the class of allocation that
 * reaches NoEscape by letting Path B inline a confined instance initializer
 * (non-finalizable <init> chain whose body matches the primitive-write
 * shape described on YuhuInliner::is_confined_initializer), so the stores
 * inside <init> become own-object stores in the caller's IR.  Milestone
 * M3-pre+ retires that shape restriction on the INLINING side: any
 * non-finalizable <init> is now an inline candidate under YuhuInline
 * Initializers, matching C2's posture, and the classifier's conservatism
 * is the sole safety net for shapes outside the confined whitelist.  The
 * narrow is_confined_initializer predicate survives only at the do_call
 * tag-emission site so the flag-off fallback still preserves M2 verbatim.
 *
 * Expected verdicts (YuhuEscapeAnalysisPass, conservative use-walk):
 *   localPrim          -> NoEscape      (holder never leaves the frame:
 *                                         only own-field GEP loads/stores,
 *                                         the allocation-init writes and
 *                                         comparisons touch it)
 *   escaping           -> GlobalEscape  (putstatic sink = h: stored as a
 *                                         value into foreign memory)
 *   synchronizedHolder -> NoEscape but NOT scalar-replaced (lock elision
 *                                         Phase A: the confined monitor is
 *                                         decoupled from the escape verdict, so
 *                                         the lock alone no longer demotes it;
 *                                         under +YuhuLockElision the region is
 *                                         safepoint-free, so Phase B.1 erases the
 *                                         lock stub calls and the object stays
 *                                         heap-allocated)
 *   synchronizedWithCall -> NoEscape, not scalar-replaced; the region runs a
 *                                         counted loop whose backedge safepoint
 *                                         poll (plus a non-inlined b2Identity call)
 *                                         keeps the monitor live across a
 *                                         deopt-capable safepoint -> under
 *                                         +YuhuLockElision Phase B.2 erases the lock
 *                                         and marks those safepoints' MonitorValue
 *                                         eliminated so relock_objects re-acquires it
 *   synchronizedRefC2  -> same marked region shape, but on a ref-field-bearing
 *                                         holder that is otherwise scalarizable: under
 *                                         +YuhuScalarReplacement Phase C.2 also
 *                                         scalarizes it -- the eliminated MonitorValue
 *                                         binds its owner to the lockee's ObjectValue
 *                                         (realloc_objects rebuilds it at deopt) and
 *                                         the h.ref mirror is claimed as a GC root
 *                                         across the mid-region safepoints
 *   localViaCtor       -> NoEscape iff YuhuInlineInitializers is on AND
 *                         YuhuLLVMInlining is on (CtorHolder.<init> inlined,
 *                         v/w stores visible as own-object stores).
 *                         Under M3-pre+ this verdict is unchanged from
 *                         M3-pre because CtorHolder still fits both the
 *                         broad inline gate and the narrow confined tag.
 *   viaRefCtor         -> Under M3-pre this was ArgEscape (predicate
 *                         rejected reference-typed putfield, <init> stayed
 *                         a real call, anchor leaked as arg).  Under
 *                         M3-pre+ the broad gate accepts RefHolder.<init>
 *                         so it INLINES and the caller sees the reference
 *                         store directly.  Verdicts change: RefHolder's
 *                         anchor is NoEscape (the ref putfield stores a
 *                         FOREIGN value into an OWN address -- local for
 *                         the container), while the contained Object's
 *                         anchor is GlobalEscape (M4 false positive on
 *                         reference-field container writes, documented).
 *                         Neither anchor enables M3's primitive-only
 *                         scalar-replacement transform.
 *   viaFinalCtor       -> NOT NoEscape (holder is finalizable, both the
 *                         narrow confined predicate AND the broad gate
 *                         reject, same leak path as M3-pre).
 *   localViaHelperCtor -> NoEscape iff YuhuInlineInitializers is on AND
 *                         YuhuLLVMInlining is on.  M3-pre rejected this
 *                         shape (invokestatic in the ctor body is outside
 *                         the confined whitelist); M3-pre+ inlines it, so
 *                         the caller sees only a helper call whose args
 *                         are primitive (no anchor reaches it) plus an
 *                         own-primitive-field store.  Proves the broad
 *                         gate enables M3 on constructor shapes that the
 *                         confined whitelist missed.
 *   viaPublishingCtor  -> GlobalEscape (ctor stores the receiver into a
 *                         static field: after inlining the caller sees
 *                         store of anchor into a foreign non-anchor address
 *                         => GlobalEscape).  Proves the classifier still
 *                         correctly refuses M3 on publishing ctors that
 *                         the confined predicate used to reject upfront.
 *   viaPassingCtor     -> ArgEscape (ctor passes the receiver to a native
 *                         helper System.identityHashCode: after inlining
 *                         the caller sees a real call with the anchor as
 *                         an argument => SawCallArg => ArgEscape).  Proves
 *                         the classifier still correctly refuses M3 on
 *                         arg-leaking ctors that the confined predicate
 *                         used to reject upfront.
 *
 * Fixture constraints that keep the verdicts meaningful:
 *   - No non-inlined calls that pass the object (an inlined <init> is fine:
 *     AlwaysInliner flattens it before the pass runs).
 *   - hbase is static FINAL so the getfield shape is a plain constant/load,
 *     never a runtime helper call that would force frame decaching.
 *   - The loop + 8 noise branches mirror LoopOptTest so each method crosses
 *     the tier-6 promotion path organically.
 *
 * Oracle: each measured method has an allocation-free twin with identical
 * arithmetic; all arms must agree bitwise, with and without the flag, and
 * under DeoptimizeALot.
 */
public class EscAnalysisTest {

    static class PrimHolder { int a; long b; }

    // Frozen constant: no getstatic helper call inside the measured methods.
    static final int HBASE = 42;

    // Heap sink for escaping(): makes that allocation unambiguously GlobalEscape.
    static PrimHolder sink;

    /** (a) primitive-only holder, never leaves localPrim. */
    static long localPrim(int N) {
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

    static long localPrimOracle(int N) {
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

    /** (b) holder published to a static field: GlobalEscape. */
    static long escaping(int N) {
        PrimHolder h = new PrimHolder();
        h.a = N;
        h.b = N * 2L + 1;
        sink = h;                       // putstatic: the escape

        long acc = h.b;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ h.a) + sink.b;  // read-back through the static sink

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

    static long escapingOracle(int N) {
        int ha = N;
        long hb = N * 2L + 1;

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

    /** (c) synchronized holder: confined monitor; NoEscape under lock-elision
     *  Phase A but never scalar-replaced while the lock is still emitted. */
    static long synchronizedHolder(int N) {
        PrimHolder h = new PrimHolder();
        h.a = N + 1;
        synchronized (h) {
            h.a *= 3;
        }

        long acc = h.b;                 // always the Java default 0
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ h.a) + 1;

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

    static long synchronizedHolderOracle(int N) {
        int ha = (N + 1) * 3;

        long acc = 0;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ ha) + 1;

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

    // -----------------------------------------------------------------
    // M3-pre fixtures: allocation whose fields are written by <init>.
    // -----------------------------------------------------------------

    /** (B.2) A helper called from inside a confined synchronized region.  It is
     *  excluded from compilation via CompileCommand so the caller keeps a real
     *  non-inlined call site there.  The region also carries a counted loop whose
     *  backedge safepoint poll is the deopt-capable call that Phase B.2 marks
     *  eliminated: the erased monitor is logically held across it, so relock_objects
     *  re-acquires the lock at deopt.  Body stays trivial for the oracle. */
    static int b2Identity(int x) { return x; }

    /** (B.2) synchronized region holding a counted loop (backedge safepoint poll)
     *  plus a non-inlined call, both of which keep the monitor live across a
     *  deopt-capable safepoint. */
    static long synchronizedWithCall(int N) {
        PrimHolder h = new PrimHolder();
        h.a = N + 1;
        synchronized (h) {
            // The loop bound is N (not a constant) and its body is an XOR/shift
            // scramble, so the backedge -- and Yuhu's safepoint poll on it --
            // survives LLVM folding into EA, where the region walk collects its id.
            int v = h.a;
            int s = 0;
            for (int j = 0; j < N; j++) {
                v += b2Identity(j);
                s = (s ^ (j * 0x9e3779b9)) + (s << 3) + (s >>> 2);
            }
            h.a = (v + s) * 3;
        }

        long acc = h.b;                 // always the Java default 0
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ h.a) + 1;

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

    static long synchronizedWithCallOracle(int N) {
        // Mirror the region's int arithmetic exactly (b2Identity is the identity).
        int v = N + 1;
        int s = 0;
        for (int j = 0; j < N; j++) {
            v += j;
            s = (s ^ (j * 0x9e3779b9)) + (s << 3) + (s >>> 2);
        }
        int ha = (v + s) * 3;

        long acc = 0;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ ha) + 1;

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

    // (C.2) Stable heap object stored into the lockee's reference field.  Survives
    // every collection, so the oracle can assert identity after deopt reconstruction
    // (realloc_objects) of the scalarized lockee.
    static final Object C2_PAYLOAD = new Object();

    /** (C.2) Lockee with a reference field.  Same marked-region shape as
     *  synchronizedWithCall (counted-loop backedge poll + non-inlined b2Identity),
     *  but the object is otherwise scalarizable, so Phase C.2 scalarizes it across
     *  the surviving safepoints: the eliminated MonitorValue's owner binds to the
     *  lockee's ObjectValue, and the h.ref mirror rides a GC root via the
     *  mirror-slice OopMap claim while a compaction may move C2_PAYLOAD. */
    static class RefC2Holder { int a; Object ref; }

    static long synchronizedRefC2(int N) {
        RefC2Holder h = new RefC2Holder();
        h.a = N + 1;
        h.ref = C2_PAYLOAD;             // ref field live across the mid-region safepoints
        synchronized (h) {
            // See synchronizedWithCall: the N-bound loop + scramble keep the backedge
            // poll alive into EA, where the region walk marks it.
            int v = h.a;
            int s = 0;
            for (int j = 0; j < N; j++) {
                v += b2Identity(j);
                s = (s ^ (j * 0x9e3779b9)) + (s << 3) + (s >>> 2);
            }
            int k = (h.ref == C2_PAYLOAD) ? 1 : 0;   // always 1; reads the field in-region
            h.a = (v + s) * 3 + k;
        }
        if (h.ref != C2_PAYLOAD)                 // must never fire: identity is preserved
            return -1L;

        long acc = 0;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ h.a) + 1;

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

    static long synchronizedRefC2Oracle(int N) {
        // Same region arithmetic as synchronizedWithCallOracle, plus the in-region
        // identity read (always 1) folded into h.a.
        int v = N + 1;
        int s = 0;
        for (int j = 0; j < N; j++) {
            v += j;
            s = (s ^ (j * 0x9e3779b9)) + (s << 3) + (s >>> 2);
        }
        int ha = (v + s) * 3 + 1;

        long acc = 0;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ ha) + 1;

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

    /** Primitive-field holder whose constructor writes both fields.
     *  With YuhuInlineInitializers on and YuhuLLVMInlining on, this class's
     *  <init> fits the confined shape (aload_0; invokespecial Object.<init>;
     *  aload_0; iload_1; putfield v; aload_0; lload_2; putfield w; return)
     *  and Path B inlines it, so the field stores become visible to the
     *  caller's classifier.  With the flag off, <init> stays a real call.
     *  The tag emitted in do_call covers the classifier either way. */
    static class CtorHolder { int v; long w;
        CtorHolder(int a, long b) { v = a; w = b; } }

    static long localViaCtor(int N) {
        CtorHolder h = new CtorHolder(N ^ HBASE, N + 17L);

        long acc = h.w;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ h.v) + h.w;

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
        return acc + h.v;
    }

    static long localViaCtorOracle(int N) {
        int hv = N ^ HBASE;
        long hw = N + 17L;

        long acc = hw;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ hv) + hw;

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
        return acc + hv;
    }

    /** Reference-typed field: under M3-pre the confined predicate rejected
     *  this shape (reference putfield is outside the whitelist), so the
     *  <init> call stayed real and the anchor leaked as arg.  Under
     *  M3-pre+ the broad gate accepts it, so <init> INLINES and the
     *  caller's IR contains the reference store directly: the RefHolder
     *  anchor stays NoEscape (its own-field write stores a foreign value
     *  into a receiver-derived address -- local for the container) while
     *  the contained Object's anchor is classified GlobalEscape by the
     *  classifier's reference-container false positive (documented under
     *  "Known deliberate false positives" in yuhuEscapeAnalysis.cpp).
     *  Neither anchor enables M3's primitive-only transform, so this
     *  fixture stays inside M4's scope either way. */
    static class RefHolder { Object r;
        RefHolder(Object o) { r = o; } }

    static long viaRefCtor(int N) {
        Object o = new Object();
        RefHolder h = new RefHolder(o);
        int sentinel = (h.r == o) ? 1 : 0;   // always 1; forces use of h.r

        long acc = sentinel;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ sentinel) + 1;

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
        return acc + sentinel;
    }

    static long viaRefCtorOracle(int N) {
        int sentinel = 1;

        long acc = sentinel;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ sentinel) + 1;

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
        return acc + sentinel;
    }

    /** Finalizable holder: has_finalizer() propagates the flag, so the
     *  predicate's guard rejects the constructor and Yuhu must keep it as
     *  a real call (registering the receiver would otherwise be lost). */
    static class FinalHolder { int v;
        FinalHolder(int a) { v = a; }
        @Override protected void finalize() { v = -1; } }

    static long viaFinalCtor(int N) {
        FinalHolder h = new FinalHolder(N ^ HBASE);

        long acc = 0;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ h.v) + 1;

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
        return acc + h.v;
    }

    static long viaFinalCtorOracle(int N) {
        int hv = N ^ HBASE;

        long acc = 0;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ hv) + 1;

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
        return acc + hv;
    }

    // -----------------------------------------------------------------
    // M3-pre+ fixtures: constructor shapes that the narrow confined
    // predicate rejected but the broad C2-style gate now admits.  Each
    // asserts the classifier catches the escape (or does not falsely
    // report one) on the merged post-AlwaysInliner IR.
    // -----------------------------------------------------------------

    /** Static helper used by HelperCaller's <init>.  Small enough for Path
     *  B to inline in-place (computeHelper itself is straight-line with
     *  one xor + one add, so both paths can absorb it).  The important
     *  property is that no anchor-derived value crosses the call boundary,
     *  so the classifier keeps the caller's holder NoEscape. */
    static int computeHelper(int x) { return (x ^ 0x5A5A5A5A) + 3; }

    static class HelperCaller { int v;
        HelperCaller(int a) { v = computeHelper(a); } }

    static long localViaHelperCtor(int N) {
        HelperCaller h = new HelperCaller(N ^ HBASE);

        long acc = 0;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ h.v) + 1;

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
        return acc + h.v;
    }

    static long localViaHelperCtorOracle(int N) {
        int hv = ((N ^ HBASE) ^ 0x5A5A5A5A) + 3;

        long acc = 0;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ hv) + 1;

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
        return acc + hv;
    }

    /** Publishing ctor: stores the receiver into a static field.  M3-pre
     *  rejected this shape (putstatic is outside the confined whitelist),
     *  so the <init> call stayed real and the anchor leaked as a call
     *  arg (ArgEscape).  M3-pre+ INLINES, so the classifier directly
     *  observes the anchor stored into a foreign (non-anchor-derived)
     *  address (the static's slot) => GlobalEscape.  Verdict becomes
     *  strictly worse (ArgEscape -> GlobalEscape) but both are NOT
     *  NoEscape, so M3 still refuses the transform. */
    static class PublishesThis { int v;
        static PublishesThis lastPub;
        PublishesThis(int a) { v = a; lastPub = this; } }

    static long viaPublishingCtor(int N) {
        PublishesThis h = new PublishesThis(N ^ HBASE);

        long acc = 0;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ h.v) + 1;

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
        // Read back through the static sink so the publishing store is not
        // dead-code eliminated even under aggressive SimplifyCFG.
        return acc + h.v + PublishesThis.lastPub.v;
    }

    static long viaPublishingCtorOracle(int N) {
        int hv = N ^ HBASE;
        PublishesThis.lastPub = new PublishesThis(hv);   // matches the sink

        long acc = 0;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ hv) + 1;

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
        return acc + hv + hv;
    }

    /** Arg-leaking ctor: passes the receiver to a native call.  Path B
     *  inlines the ctor (System.identityHashCode is native, so it always
     *  remains a real call inside the inlinee body); after AlwaysInliner
     *  the caller sees the anchor as an argument to that real call.
     *  Classifier's CallBase branch sets SawCallArg => ArgEscape. */
    static int pHashCodeSink;
    static class PassesThisOut { int v;
        PassesThisOut(int a) {
            v = a;
            pHashCodeSink = System.identityHashCode(this);
        } }

    static long viaPassingCtor(int N) {
        PassesThisOut h = new PassesThisOut(N ^ HBASE);

        long acc = 0;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ h.v) + 1;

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
        return acc + h.v;
    }

    static long viaPassingCtorOracle(int N) {
        int hv = N ^ HBASE;

        long acc = 0;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ hv) + 1;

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
        return acc + hv;
    }

    // -----------------------------------------------------------------
    // M4.2 expression-stack probe (scenario 11 candidate): allocate +
    // consume entirely through the operand stack, never via an `astore`.
    // If Yuhu's Java-level inliner accepts StackOnlyHolder::loopRead, the
    // anchor stays live at a loop's safepoint poll / a nested call,
    // yet is NEVER written through a bytecode `astore`.  Because
    // YuhuInlineBlock's entry_state()->set_local() bypasses
    // YuhuBlock::set_local, record_anchor_slot() does not stamp
    // !yuhu.astore_slot on the anchor; EA step 8 therefore skips
    // attach_scalar_object.  Under +DeoptimizeALot the interpreter-frame
    // receiver slot is nullified by EA step 6 while ObjectValue
    // reconstruction is empty, so re-executing the inlined body should
    // throw NullPointerException at the first getfield.
    // -----------------------------------------------------------------
    static class StackOnlyHolder {
        int v;
        long w;
        StackOnlyHolder(int a, long b) { v = a; w = b; }
        long loopRead(int N) {
            long acc = 0;
            int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
            int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
            for (int i = 0; i < N; i++) {
                acc += (long)(v ^ i) + w;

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
            return acc + v + w;
        }
        // Compact companion used by the default-flags variant of the
        // reproducer: ~26 bytes, small enough to slip under the shipped
        // YuhuMaxInlineSize=32 gate for a Path B inline (needs_path_b is set
        // by the `invokestatic bar` opcode).  The receiver stays live across
        // the bar() statepoint (loaded again for `+ w` afterwards) so a
        // scalar-replaced StackOnlyHolder is exactly the M4.2 gap: no
        // !yuhu.astore_slot, so no ObjectValue entry, and the interpreter
        // frame sees a nullified receiver.
        long compute(int x) { return bar(x) + v + w; }
    }

    // Deliberately oversized (>=32 bytes) so Yuhu's may_be_inlinable rejects
    // it as a Path B inlinee; every caller must therefore keep this as a
    // real call instruction, giving us the statepoint we need inside
    // StackOnlyHolder::compute().
    static long bar(int x) {
        long y = x;
        for (int i = 0; i < 5; i++) { y = y * 31 + i; }
        return y ^ (y >>> 17);
    }

    static long stackOnlyExprStack(int N) {
        // No local variable: the freshly constructed holder flows directly
        // into invokevirtual loopRead.  Once <init> AND loopRead are
        // Java-inlined, the receiver is only ever a YuhuState local (set
        // via entry_state()->set_local), which bypasses the M4.2
        // record_anchor_slot stamping path.
        //
        // Extra padding work below grows this wrapper above the tier-6
        // compilation threshold (see scenario 10's other fixture methods,
        // all ~300 bytes) so Yuhu actually runs EA on it.  Without this
        // padding, the whole expression-stack pattern sits in a 22-byte
        // wrapper that HotSpot leaves at tier 4, EA never classifies
        // the alloc, and the bug is unreachable in the test harness.
        long pad = 0;
        int p0 = 0, p1 = 1, p2 = 2, p3 = 3;
        int p4 = 4, p5 = 5, p6 = 6, p7 = 7;
        for (int i = 0; i < N; i++) {
            if ((p0 & 1)  != 0) p0 += i; else p0 ^= 0x5a;
            if ((p1 & 2)  == 0) p1 += i; else p1 ^= 0x33;
            if ((p2 & 4)  != 0) p2 += i; else p2 ^= 0x77;
            if ((p3 & 1)  == 0) p3 += i; else p3 ^= 0x1f;
            if ((p4 & 8)  != 0) p4 += i; else p4 ^= 0x2b;
            if ((p5 & 16) == 0) p5 += i; else p5 ^= 0x4d;
            if ((p6 & 32) != 0) p6 += i; else p6 ^= 0x6e;
            if ((p7 & 64) == 0) p7 += i; else p7 ^= 0x9a;
            pad += p0 + p1 + p2 + p3 + p4 + p5 + p6 + p7;
        }
        return pad + p0 + p1 + p2 + p3 + p4 + p5 + p6 + p7
               + (new StackOnlyHolder(N ^ HBASE, N + 17L)).loopRead(N)
               + (new StackOnlyHolder(N ^ HBASE, N + 17L)).compute(N);
    }

    static long stackOnlyExprStackOracle(int N) {
        long pad = 0;
        int p0 = 0, p1 = 1, p2 = 2, p3 = 3;
        int p4 = 4, p5 = 5, p6 = 6, p7 = 7;
        for (int i = 0; i < N; i++) {
            if ((p0 & 1)  != 0) p0 += i; else p0 ^= 0x5a;
            if ((p1 & 2)  == 0) p1 += i; else p1 ^= 0x33;
            if ((p2 & 4)  != 0) p2 += i; else p2 ^= 0x77;
            if ((p3 & 1)  == 0) p3 += i; else p3 ^= 0x1f;
            if ((p4 & 8)  != 0) p4 += i; else p4 ^= 0x2b;
            if ((p5 & 16) == 0) p5 += i; else p5 ^= 0x4d;
            if ((p6 & 32) != 0) p6 += i; else p6 ^= 0x6e;
            if ((p7 & 64) == 0) p7 += i; else p7 ^= 0x9a;
            pad += p0 + p1 + p2 + p3 + p4 + p5 + p6 + p7;
        }
        int hv = N ^ HBASE;
        long hw = N + 17L;
        long acc = 0;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (long)(hv ^ i) + hw;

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
        return pad + p0 + p1 + p2 + p3 + p4 + p5 + p6 + p7
               + acc + hv + hw
               + bar(N) + hv + hw;
    }

    // -----------------------------------------------------------------
    // M4.3 classifier-guard fixture.
    //
    // javac evaluates the RECEIVER expression before the argument
    // expressions, so `new StackOnlyHolder(...)` is pushed, then bar() runs
    // with the holder sitting live on the operand stack.  The holder is not
    // one of bar()'s arguments (so the classifier's SawCallArg rule does not
    // fire for bar) and it is never written by a bytecode `astore`.  Its only
    // home is the inlinee entry_state local of the Path B inlined compute(),
    // i.e. `!yuhu.astack_slot` -- stamped at the invoke, AFTER the bar()
    // spill store already in the IR.
    //
    // This is precisely the shape the M4.3 guard in classifyAllocation
    // protects: "anchor spilled into a frame slot with no recorded home".
    // Here a home does exist, so the allocation must stay NoEscape and be
    // scalar-replaced; if the astack stamp is ever lost, the guard downgrades
    // it to ArgEscape (allocation preserved, one optimization lost) instead of
    // letting step 8 silently skip attach_scalar_object.
    // -----------------------------------------------------------------
    static long exprStackAcrossCall(int N) {
        long pad = 0;
        int p0 = 0, p1 = 1, p2 = 2, p3 = 3;
        for (int i = 0; i < N; i++) {
            if ((p0 & 1) != 0) p0 += i; else p0 ^= 0x5a;
            if ((p1 & 2) == 0) p1 += i; else p1 ^= 0x33;
            if ((p2 & 4) != 0) p2 += i; else p2 ^= 0x77;
            if ((p3 & 8) == 0) p3 += i; else p3 ^= 0x1f;
            pad += p0 + p1 + p2 + p3;
        }
        return pad + p0 + p1 + p2 + p3
               + (new StackOnlyHolder(N ^ HBASE, N + 17L)).compute((int) bar(N));
    }

    static long exprStackAcrossCallOracle(int N) {
        long pad = 0;
        int p0 = 0, p1 = 1, p2 = 2, p3 = 3;
        for (int i = 0; i < N; i++) {
            if ((p0 & 1) != 0) p0 += i; else p0 ^= 0x5a;
            if ((p1 & 2) == 0) p1 += i; else p1 ^= 0x33;
            if ((p2 & 4) != 0) p2 += i; else p2 ^= 0x77;
            if ((p3 & 8) == 0) p3 += i; else p3 ^= 0x1f;
            pad += p0 + p1 + p2 + p3;
        }
        int hv = N ^ HBASE;
        long hw = N + 17L;
        return pad + p0 + p1 + p2 + p3 + bar((int) bar(N)) + hv + hw;
    }

    // -----------------------------------------------------------------
    // M4.3 multi-object fixture: TWO scalarized allocations that are both
    // live at the SAME call boundary.
    //
    // h1 (PrimHolder, plain field stores -- the localPrim shape) and h2
    // (StackOnlyHolder, confined <init> inlined under
    // +YuhuInlineInitializers) both classify NoEscape, so EA step 8 attaches
    // one mirror group per candidate to one statepoint id: bar(N) is the
    // deliberately oversized non-inlinable call, and both holders are read
    // again after it, which keeps four mirror loads (h1.a, h1.b, h2.v, h2.w)
    // alive at that single site.
    //
    // This is the shape the flat, per-instruction mirror append could not
    // represent: describe_scope sliced the stackmap deopt section purely by
    // scan position, so a second object's fields could land on the first
    // object's Locations, and the +DeoptimizeALot reconstruction below has to
    // materialize BOTH objects with their own field values for the result to
    // match the oracle.
    // -----------------------------------------------------------------
    static long twoScalarsAcrossCall(int N) {
        long pad = 0;
        int p0 = 0, p1 = 1, p2 = 2, p3 = 3;
        int p4 = 4, p5 = 5, p6 = 6, p7 = 7;
        for (int i = 0; i < N; i++) {
            if ((p0 & 1)  != 0) p0 += i; else p0 ^= 0x5a;
            if ((p1 & 2)  == 0) p1 += i; else p1 ^= 0x33;
            if ((p2 & 4)  != 0) p2 += i; else p2 ^= 0x77;
            if ((p3 & 1)  == 0) p3 += i; else p3 ^= 0x1f;
            if ((p4 & 8)  != 0) p4 += i; else p4 ^= 0x2b;
            if ((p5 & 16) == 0) p5 += i; else p5 ^= 0x4d;
            if ((p6 & 32) != 0) p6 += i; else p6 ^= 0x6e;
            if ((p7 & 64) == 0) p7 += i; else p7 ^= 0x9a;
            pad += p0 + p1 + p2 + p3 + p4 + p5 + p6 + p7;
        }
        PrimHolder h1 = new PrimHolder();
        h1.a = N ^ HBASE;
        h1.b = N + 5L;
        StackOnlyHolder h2 = new StackOnlyHolder(N ^ HBASE, N + 17L);
        pad += bar(N);                       // both objects live at this site
        return pad + p0 + p1 + p2 + p3 + p4 + p5 + p6 + p7
               + h1.a + h1.b + h2.compute(N);
    }

    static long twoScalarsAcrossCallOracle(int N) {
        long pad = 0;
        int p0 = 0, p1 = 1, p2 = 2, p3 = 3;
        int p4 = 4, p5 = 5, p6 = 6, p7 = 7;
        for (int i = 0; i < N; i++) {
            if ((p0 & 1)  != 0) p0 += i; else p0 ^= 0x5a;
            if ((p1 & 2)  == 0) p1 += i; else p1 ^= 0x33;
            if ((p2 & 4)  != 0) p2 += i; else p2 ^= 0x77;
            if ((p3 & 1)  == 0) p3 += i; else p3 ^= 0x1f;
            if ((p4 & 8)  != 0) p4 += i; else p4 ^= 0x2b;
            if ((p5 & 16) == 0) p5 += i; else p5 ^= 0x4d;
            if ((p6 & 32) != 0) p6 += i; else p6 ^= 0x6e;
            if ((p7 & 64) == 0) p7 += i; else p7 ^= 0x9a;
            pad += p0 + p1 + p2 + p3 + p4 + p5 + p6 + p7;
        }
        int h1a = N ^ HBASE;
        long h1b = N + 5L;
        int h2v = N ^ HBASE;
        long h2w = N + 17L;
        pad += bar(N);            // mirrors the shared call site of the fixture
        return pad + p0 + p1 + p2 + p3 + p4 + p5 + p6 + p7
               + h1a + h1b + (bar(N) + h2v + h2w);
    }

    static long noScalarizedForTwoAllocas(int N) {
        long pad = 0;
        int p0 = 0, p1 = 1, p2 = 2, p3 = 3;
        int p4 = 4, p5 = 5, p6 = 6, p7 = 7;
        for (int i = 0; i < N; i++) {
            if ((p0 & 1)  != 0) p0 += i; else p0 ^= 0x5a;
            if ((p1 & 2)  == 0) p1 += i; else p1 ^= 0x33;
            if ((p2 & 4)  != 0) p2 += i; else p2 ^= 0x77;
            if ((p3 & 1)  == 0) p3 += i; else p3 ^= 0x1f;
            if ((p4 & 8)  != 0) p4 += i; else p4 ^= 0x2b;
            if ((p5 & 16) == 0) p5 += i; else p5 ^= 0x4d;
            if ((p6 & 32) != 0) p6 += i; else p6 ^= 0x6e;
            if ((p7 & 64) == 0) p7 += i; else p7 ^= 0x9a;
            pad += p0 + p1 + p2 + p3 + p4 + p5 + p6 + p7;
        }

        StackOnlyHolder h2 = null;
        if (N % 2 == 0) {
            h2 = new StackOnlyHolder(N ^ HBASE, N + 17L);
        } else {
            h2 = new StackOnlyHolder(N ^ HBASE, N + 17L);
        }
        pad += bar(N);                       // both objects live at this site
        return pad + p0 + p1 + p2 + p3 + p4 + p5 + p6 + p7 + h2.compute(N);
    }

    static long noScalarizedForTwoAllocasOracle(int N) {
        long pad = 0;
        int p0 = 0, p1 = 1, p2 = 2, p3 = 3;
        int p4 = 4, p5 = 5, p6 = 6, p7 = 7;
        for (int i = 0; i < N; i++) {
            if ((p0 & 1)  != 0) p0 += i; else p0 ^= 0x5a;
            if ((p1 & 2)  == 0) p1 += i; else p1 ^= 0x33;
            if ((p2 & 4)  != 0) p2 += i; else p2 ^= 0x77;
            if ((p3 & 1)  == 0) p3 += i; else p3 ^= 0x1f;
            if ((p4 & 8)  != 0) p4 += i; else p4 ^= 0x2b;
            if ((p5 & 16) == 0) p5 += i; else p5 ^= 0x4d;
            if ((p6 & 32) != 0) p6 += i; else p6 ^= 0x6e;
            if ((p7 & 64) == 0) p7 += i; else p7 ^= 0x9a;
            pad += p0 + p1 + p2 + p3 + p4 + p5 + p6 + p7;
        }
        int h2v = N ^ HBASE;
        long h2w = N + 17L;
        pad += bar(N);            // mirrors the shared call site of the fixture
        return pad + p0 + p1 + p2 + p3 + p4 + p5 + p6 + p7 + (bar(N) + h2v + h2w);
    }

    static long scalarizedForTwoVarsWithSingleAlloca(int N) {
        long pad = 0;
        int p0 = 0, p1 = 1, p2 = 2, p3 = 3;
        int p4 = 4, p5 = 5, p6 = 6, p7 = 7;
        for (int i = 0; i < N; i++) {
            if ((p0 & 1)  != 0) p0 += i; else p0 ^= 0x5a;
            if ((p1 & 2)  == 0) p1 += i; else p1 ^= 0x33;
            if ((p2 & 4)  != 0) p2 += i; else p2 ^= 0x77;
            if ((p3 & 1)  == 0) p3 += i; else p3 ^= 0x1f;
            if ((p4 & 8)  != 0) p4 += i; else p4 ^= 0x2b;
            if ((p5 & 16) == 0) p5 += i; else p5 ^= 0x4d;
            if ((p6 & 32) != 0) p6 += i; else p6 ^= 0x6e;
            if ((p7 & 64) == 0) p7 += i; else p7 ^= 0x9a;
            pad += p0 + p1 + p2 + p3 + p4 + p5 + p6 + p7;
        }

        StackOnlyHolder h2 = new StackOnlyHolder(N ^ HBASE, N + 17L);
        pad += h2.compute(N);
        StackOnlyHolder h3 = h2;
        pad += h3.compute(N);
        pad += bar(N);                       // both objects live at this site
        return pad + p0 + p1 + p2 + p3 + p4 + p5 + p6 + p7;
    }

    static long scalarizedForTwoVarsWithSingleAllocaOracle(int N) {
        long pad = 0;
        int p0 = 0, p1 = 1, p2 = 2, p3 = 3;
        int p4 = 4, p5 = 5, p6 = 6, p7 = 7;
        for (int i = 0; i < N; i++) {
            if ((p0 & 1)  != 0) p0 += i; else p0 ^= 0x5a;
            if ((p1 & 2)  == 0) p1 += i; else p1 ^= 0x33;
            if ((p2 & 4)  != 0) p2 += i; else p2 ^= 0x77;
            if ((p3 & 1)  == 0) p3 += i; else p3 ^= 0x1f;
            if ((p4 & 8)  != 0) p4 += i; else p4 ^= 0x2b;
            if ((p5 & 16) == 0) p5 += i; else p5 ^= 0x4d;
            if ((p6 & 32) != 0) p6 += i; else p6 ^= 0x6e;
            if ((p7 & 64) == 0) p7 += i; else p7 ^= 0x9a;
            pad += p0 + p1 + p2 + p3 + p4 + p5 + p6 + p7;
        }
        int h2v = N ^ HBASE;
        long h2w = N + 17L;
        pad += (bar(N) + h2v + h2w);
        pad += (bar(N) + h2v + h2w);
        pad += bar(N);            // mirrors the shared call site of the fixture
        return pad + p0 + p1 + p2 + p3 + p4 + p5 + p6 + p7;
    }

    static long scalarizedForOopWithNoFields(int N) {
        long pad = 0;
        int p0 = 0, p1 = 1, p2 = 2, p3 = 3;
        int p4 = 4, p5 = 5, p6 = 6, p7 = 7;
        for (int i = 0; i < N; i++) {
            if ((p0 & 1)  != 0) p0 += i; else p0 ^= 0x5a;
            if ((p1 & 2)  == 0) p1 += i; else p1 ^= 0x33;
            if ((p2 & 4)  != 0) p2 += i; else p2 ^= 0x77;
            if ((p3 & 1)  == 0) p3 += i; else p3 ^= 0x1f;
            if ((p4 & 8)  != 0) p4 += i; else p4 ^= 0x2b;
            if ((p5 & 16) == 0) p5 += i; else p5 ^= 0x4d;
            if ((p6 & 32) != 0) p6 += i; else p6 ^= 0x6e;
            if ((p7 & 64) == 0) p7 += i; else p7 ^= 0x9a;
            pad += p0 + p1 + p2 + p3 + p4 + p5 + p6 + p7;
        }

        StackOnlyHolder h2 = new StackOnlyHolder(N ^ HBASE, N + 17L);
        Object o = new Object();
        if (o != null) {
            pad += h2.compute(N);
        }
        pad += bar(N);                       // both objects live at this site
        return pad + p0 + p1 + p2 + p3 + p4 + p5 + p6 + p7;
    }

    static long scalarizedForOopWithNoFieldsOracle(int N) {
        long pad = 0;
        int p0 = 0, p1 = 1, p2 = 2, p3 = 3;
        int p4 = 4, p5 = 5, p6 = 6, p7 = 7;
        for (int i = 0; i < N; i++) {
            if ((p0 & 1)  != 0) p0 += i; else p0 ^= 0x5a;
            if ((p1 & 2)  == 0) p1 += i; else p1 ^= 0x33;
            if ((p2 & 4)  != 0) p2 += i; else p2 ^= 0x77;
            if ((p3 & 1)  == 0) p3 += i; else p3 ^= 0x1f;
            if ((p4 & 8)  != 0) p4 += i; else p4 ^= 0x2b;
            if ((p5 & 16) == 0) p5 += i; else p5 ^= 0x4d;
            if ((p6 & 32) != 0) p6 += i; else p6 ^= 0x6e;
            if ((p7 & 64) == 0) p7 += i; else p7 ^= 0x9a;
            pad += p0 + p1 + p2 + p3 + p4 + p5 + p6 + p7;
        }
        int h2v = N ^ HBASE;
        long h2w = N + 17L;
        pad += (bar(N) + h2v + h2w);
        pad += bar(N);            // mirrors the shared call site of the fixture
        return pad + p0 + p1 + p2 + p3 + p4 + p5 + p6 + p7;
    }

    // -------------------------------------------------------------------
    // exprStackAcrossCall runs only under -Dyuhu.exprAcrossCall=true (scenario
    // 13 of test_escape_analysis.sh), so the other scenarios keep their exact
    // fixture corpus.
    //
    // It is the regression test for a recorder defect that M4.3 removed:
    //   assert(... total_deopt >= mirror_count ...) failed: M4.2: stackmap
    //   deopt section shorter than mirror field count
    //
    // Evidence (RS4GC dump of exprStackAcrossCall_t*_63): 14 gc.statepoint
    // calls carry only 9 distinct statepoint ids -- the bci-22 safepoint poll
    // helper id appears on 5 separate instructions.  EA step 8 attaches field
    // mirrors per INSTRUCTION while YuhuDebugInformationRecorder::
    // attach_mirror_fields keyed its side table by statepoint id and APPENDED,
    // so that bundle's mirror_fields reached 5*M while each emitted stackmap
    // record still carried only M mirror slots.  attach_mirror_fields and
    // attach_scalar_object are now idempotent per (site, object_index), so the
    // table matches what every record of a shared id carries.  Independent of
    // the M4.3 classifier guard: the allocation classifies NoEscape with a valid
    // InlineeArg home.
    // -------------------------------------------------------------------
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
        // Scenario 13 (test_escape_analysis.sh) opts this fixture in; the other
        // scenarios must not change shape because of it, so the switch is read
        // once into a constant rather than per iteration.
        final boolean acrossCall = System.getProperty("yuhu.exprAcrossCall") != null;

        for (int w = 0; w < warmIter; w++) {
            check("warm-localPrim", localPrim(warmN), localPrimOracle(warmN));
            check("warm-escaping",  escaping(warmN),  escapingOracle(warmN));
            check("warm-sync",      synchronizedHolder(warmN),
                  synchronizedHolderOracle(warmN));
            check("warm-syncCall",  synchronizedWithCall(warmN),
                  synchronizedWithCallOracle(warmN));
            check("warm-syncRefC2", synchronizedRefC2(warmN),
                  synchronizedRefC2Oracle(warmN));
            check("warm-ctor",      localViaCtor(warmN),
                  localViaCtorOracle(warmN));
            check("warm-ref",       viaRefCtor(warmN),
                  viaRefCtorOracle(warmN));
            check("warm-final",     viaFinalCtor(warmN),
                  viaFinalCtorOracle(warmN));
            check("warm-helper",    localViaHelperCtor(warmN),
                  localViaHelperCtorOracle(warmN));
            check("warm-publish",   viaPublishingCtor(warmN),
                  viaPublishingCtorOracle(warmN));
            check("warm-pass",      viaPassingCtor(warmN),
                  viaPassingCtorOracle(warmN));
            check("warm-stackOnly", stackOnlyExprStack(warmN),
                  stackOnlyExprStackOracle(warmN));
            check("warm-twoScalars", twoScalarsAcrossCall(warmN),
                  twoScalarsAcrossCallOracle(warmN));
            if (acrossCall) {
                check("warm-acrossCall", exprStackAcrossCall(warmN),
                      exprStackAcrossCallOracle(warmN));
                check("warm-noScalarized", noScalarizedForTwoAllocas(warmN),
                      noScalarizedForTwoAllocasOracle(warmN));
                check("warm-scalarizedForTwoVarsWithSingleAlloca", scalarizedForTwoVarsWithSingleAlloca(warmN),
                      scalarizedForTwoVarsWithSingleAllocaOracle(warmN));
                check("warm-scalarizedForOopWithNoFields", scalarizedForOopWithNoFields(warmN),
                      scalarizedForOopWithNoFieldsOracle(warmN));
            }
        }

        final int bigN = 100_000;
        for (int w = 0; w < 20; w++) {
            check("big-localPrim", localPrim(bigN), localPrimOracle(bigN));
            check("big-escaping",  escaping(bigN),  escapingOracle(bigN));
            check("big-sync",      synchronizedHolder(bigN),
                  synchronizedHolderOracle(bigN));
            check("big-syncCall",  synchronizedWithCall(bigN),
                  synchronizedWithCallOracle(bigN));
            check("big-syncRefC2", synchronizedRefC2(bigN),
                  synchronizedRefC2Oracle(bigN));
            check("big-ctor",      localViaCtor(bigN),
                  localViaCtorOracle(bigN));
            check("big-ref",       viaRefCtor(bigN),
                  viaRefCtorOracle(bigN));
            check("big-final",     viaFinalCtor(bigN),
                  viaFinalCtorOracle(bigN));
            check("big-helper",    localViaHelperCtor(bigN),
                  localViaHelperCtorOracle(bigN));
            check("big-publish",   viaPublishingCtor(bigN),
                  viaPublishingCtorOracle(bigN));
            check("big-pass",       viaPassingCtor(bigN),
                  viaPassingCtorOracle(bigN));
            check("big-stackOnly",  stackOnlyExprStack(bigN),
                  stackOnlyExprStackOracle(bigN));
            check("big-twoScalars", twoScalarsAcrossCall(bigN),
                  twoScalarsAcrossCallOracle(bigN));
            // Opt-in fixture: expression-stack anchor live across a real call.
            if (acrossCall) {
                check("big-acrossCall", exprStackAcrossCall(bigN),
                      exprStackAcrossCallOracle(bigN));
                check("warm-noScalarized", noScalarizedForTwoAllocas(warmN),
                      noScalarizedForTwoAllocasOracle(warmN));
                check("warm-scalarizedForTwoVarsWithSingleAlloca", scalarizedForTwoVarsWithSingleAlloca(warmN),
                      scalarizedForTwoVarsWithSingleAllocaOracle(warmN));
                check("warm-scalarizedForOopWithNoFields", scalarizedForOopWithNoFields(warmN),
                      scalarizedForOopWithNoFieldsOracle(warmN));
            }
        }

        // The escaping() fixture must actually publish through the sink.
        if (sink == null || sink.a != bigN || sink.b != bigN * 2L + 1) {
            System.out.println("FAIL: static sink not populated by escaping()");
            System.exit(1);
        }

        System.out.println("EscAnalysisTest: ALL OK");
    }
}
