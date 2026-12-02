package com.example;

/**
 * Fixture for Yuhu tier-6 escape analysis (flags: YuhuEscapeAnalysis,
 * YuhuTraceEscapeAnalysis, YuhuInlineInitializers, YuhuTraceInlineInitializers).
 *
 * Milestone M2 is analysis-only: the pass classifies each allocation but
 * changes nothing.  Milestone M3-pre widens the class of allocation that
 * reaches NoEscape by letting Path B inline a confined instance initializer
 * (non-finalizable <init> chain whose body matches the primitive-write
 * shape described on YuhuInliner::is_confined_initializer), so the stores
 * inside <init> become own-object stores in the caller's IR.
 *
 * Expected verdicts (YuhuEscapeAnalysisPass, conservative use-walk):
 *   localPrim          -> NoEscape      (holder never leaves the frame:
 *                                         only own-field GEP loads/stores,
 *                                         the allocation-init writes and
 *                                         comparisons touch it)
 *   escaping           -> GlobalEscape  (putstatic sink = h: stored as a
 *                                         value into foreign memory)
 *   synchronizedHolder -> NOT NoEscape  (monitorenter/exit hand the object
 *                                         to the runtime: at best ArgEscape;
 *                                         lock elision is out of MVP scope)
 *   localViaCtor       -> NoEscape iff YuhuInlineInitializers is on AND
 *                         YuhuLLVMInlining is on (CtorHolder.<init> inlined,
 *                         v/w stores visible as own-object stores).
 *                         Otherwise ArgEscape: the residual <init> call is
 *                         confined so the M2 tag keeps the walk alive, but
 *                         M2's narrow classifier still treats the receiver
 *                         operand as an ArgEscape demotion unless the tag
 *                         fires; when the tag does fire, the verdict is
 *                         NoEscape even without inlining.  Test asserts
 *                         the IN-LINE case specifically: with both flags
 *                         on the caller's IR contains the putfield stores
 *                         directly and no <init> call survives.
 *   viaRefCtor         -> NOT NoEscape for the RefHolder allocation
 *                         (predicate rejects reference-typed putfield,
 *                         <init> stays a real call, anchor leaks as arg).
 *   viaFinalCtor       -> NOT NoEscape (holder is finalizable, predicate
 *                         rejects, same leak path as viaRefCtor).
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

    /** (c) synchronized holder: reaches the runtime locker, must NOT be NoEscape. */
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

    /** Reference-typed field: predicate rejects, so CtorHolder is NOT a
     *  confined initializer even though the body is otherwise straight-line.
     *  The <init> call remains real and the RefHolder anchor is at best
     *  ArgEscape (see the plan's reference-field guard). */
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
            check("warm-localPrim", localPrim(warmN), localPrimOracle(warmN));
            check("warm-escaping",  escaping(warmN),  escapingOracle(warmN));
            check("warm-sync",      synchronizedHolder(warmN),
                  synchronizedHolderOracle(warmN));
            check("warm-ctor",      localViaCtor(warmN),
                  localViaCtorOracle(warmN));
            check("warm-ref",       viaRefCtor(warmN),
                  viaRefCtorOracle(warmN));
            check("warm-final",     viaFinalCtor(warmN),
                  viaFinalCtorOracle(warmN));
        }

        final int bigN = 100_000;
        for (int w = 0; w < 20; w++) {
            check("big-localPrim", localPrim(bigN), localPrimOracle(bigN));
            check("big-escaping",  escaping(bigN),  escapingOracle(bigN));
            check("big-sync",      synchronizedHolder(bigN),
                  synchronizedHolderOracle(bigN));
            check("big-ctor",      localViaCtor(bigN),
                  localViaCtorOracle(bigN));
            check("big-ref",       viaRefCtor(bigN),
                  viaRefCtorOracle(bigN));
            check("big-final",     viaFinalCtor(bigN),
                  viaFinalCtorOracle(bigN));
        }

        // The escaping() fixture must actually publish through the sink.
        if (sink == null || sink.a != bigN || sink.b != bigN * 2L + 1) {
            System.out.println("FAIL: static sink not populated by escaping()");
            System.exit(1);
        }

        System.out.println("EscAnalysisTest: ALL OK");
    }
}
