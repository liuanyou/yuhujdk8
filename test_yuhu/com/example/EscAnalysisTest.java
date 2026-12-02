package com.example;

/**
 * Fixture for Yuhu tier-6 escape analysis (flags: YuhuEscapeAnalysis,
 * YuhuTraceEscapeAnalysis).  Milestone M2 is analysis-only: the pass must
 * classify each allocation but change nothing.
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
        }

        final int bigN = 100_000;
        for (int w = 0; w < 20; w++) {
            check("big-localPrim", localPrim(bigN), localPrimOracle(bigN));
            check("big-escaping",  escaping(bigN),  escapingOracle(bigN));
            check("big-sync",      synchronizedHolder(bigN),
                  synchronizedHolderOracle(bigN));
        }

        // The escaping() fixture must actually publish through the sink.
        if (sink == null || sink.a != bigN || sink.b != bigN * 2L + 1) {
            System.out.println("FAIL: static sink not populated by escaping()");
            System.exit(1);
        }

        System.out.println("EscAnalysisTest: ALL OK");
    }
}
