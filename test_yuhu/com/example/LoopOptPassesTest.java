package com.example;

/**
 * Reproducer proving each Yuhu tier-6 loop pass DEMONSTRABLY FIRES
 * (flag: YuhuLoopOptimization).  LoopOptTest only proves the pass group
 * is entered (LoopRotate's .lr.ph label); this fixture gives the other
 * three passes work they cannot refuse:
 *
 *   1. LICM:         "base * base * 3 + base" is pure integer arithmetic
 *      on a method parameter — loop-invariant by construction and with NO
 *      memory dependence, so aliasing cannot block the hoist.  Fingerprint:
 *      the mul/add chain lands in the .lr.ph preheader (test) instead of
 *      repeating in the loop body (control).
 *
 *   2. IndVarSimplify: "(long) i * 8" makes the builder emit
 *      "sext i32 %i to i64; mul i64 ..., 8" inside the loop.  IndVarSimplify
 *      widens the induction variable to i64 and deletes the in-loop sext.
 *      Fingerprint: sext count inside the loop body drops to 0.
 *
 *   3. LoopUnroll:   runUnroll()'s "for (j = 0; j < 4; j++) s += j * N;"
 *      is a constant-trip-count loop with a minimal body, compiled
 *      non-OSR (invocation-count promotion), so SCEV proves the exact trip
 *      count and the full-unroll path applies.  Fingerprint: after unroll +
 *      InstCombine the four products fold to the constant multiple 6*N and
 *      the j-loop header/backedge disappears.
 *
 *   4. LoopRotate:   outer counted loop → .lr.ph preheader (same proof as
 *      LoopOptTest scenario 3).
 *
 * The oracle reformulates each term independently:
 *   invariant term  : computed ONCE before the oracle loop, added N times
 *   (long) i * 8    : 8L * i
 *   runUnroll sums  : 6L * N   (0*N + 1*N + 2*N + 3*N)
 *
 * Noise branches inflate complexity past YuhuComplexityThreshold=5000 so
 * run() reaches tier 6 naturally.
 */
public class LoopOptPassesTest {

    static long run(int N, int base) {
        long acc = 0;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            // LICM target: pure invariant integer arithmetic, recomputed
            // every iteration by the bytecode (iload/imul/iadd in the loop).
            acc += base * base * 3 + base;

            // IndVarSimplify target: i2l on the induction variable + mul.
            acc += (long) i * 8;

            // Noise: 8 bitwise branches (block-count inflation for tier 6).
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
     * LoopUnroll target, kept in its own method on purpose:
     * run() is OSR-compiled (hot backedge), and OSR entry lands on the
     * innermost loop header with j arriving from the OSR buffer — SCEV then
     * cannot prove ANY trip count for the inner loop and the full-unroll
     * path is never considered.  runUnroll is promoted by INVOCATION count
     * (normal, non-OSR tier-6 compile) so "j = 0" is inside the body, the
     * trip count is statically exact, and the j*i products fold to the
     * constant multiple 6*N after unrolling.
     * Straight-line noise below inflates code_size*blocks past the tier-6
     * complexity threshold without adding any other loop.
     */
    static long runUnroll(int N) {
        long s = 0;
        for (int j = 0; j < 4; j++) {
            s += j * N;
        }
        // Straight-line noise: inflate complexity, no extra loops.
        int x = N ^ 0x5a5a;
        if ((x & 1)  != 0) s += x;   x >>= 1;
        if ((x & 1)  == 0) s -= x;   x >>= 1;
        if ((x & 1)  != 0) s += x;   x >>= 1;
        if ((x & 1)  == 0) s -= x;   x >>= 1;
        if ((x & 1)  != 0) s += x;   x >>= 1;
        if ((x & 1)  == 0) s -= x;   x >>= 1;
        if ((x & 1)  != 0) s += x;   x >>= 1;
        if ((x & 1)  == 0) s -= x;   x >>= 1;
        if ((x & 1)  != 0) s += x;
        return s;
    }

    /**
     * Independent oracle: algebraically rewrites each transformed term.
     */
    static long runOracle(int N, int base) {
        long acc = 0;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;

        long invariant = base * base * 3 + base;   // LICM equivalent
        for (int i = 0; i < N; i++) {
            acc += invariant;                      // once, not recomputed
            acc += 8L * i;                         // (long) i * 8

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
     * Independent oracle for runUnroll: the j-loop sums to 6*N, and the
     * straight-line noise chain is replayed literally.
     */
    static long runUnrollOracle(int N) {
        long s = 6L * N;                           // sum_{j=0..3} j*N
        int x = N ^ 0x5a5a;
        if ((x & 1)  != 0) s += x;   x >>= 1;
        if ((x & 1)  == 0) s -= x;   x >>= 1;
        if ((x & 1)  != 0) s += x;   x >>= 1;
        if ((x & 1)  == 0) s -= x;   x >>= 1;
        if ((x & 1)  != 0) s += x;   x >>= 1;
        if ((x & 1)  == 0) s -= x;   x >>= 1;
        if ((x & 1)  != 0) s += x;   x >>= 1;
        if ((x & 1)  == 0) s -= x;   x >>= 1;
        if ((x & 1)  != 0) s += x;
        return s;
    }

    public static void main(String[] args) throws Exception {
        final int warmN    = 32;
        final int warmBase = 7;
        final int warmIter = 200_000;
        long gotWarm = 0, expectWarm = 0;
        long gotUnroll = 0, expectUnroll = 0;
        for (int w = 0; w < warmIter; w++) {
            gotWarm    += run(warmN, warmBase);
            expectWarm += runOracle(warmN, warmBase);
            // Invocation-count promotion for runUnroll: several N values.
            int u = (w % 4) + 1;
            gotUnroll    += runUnroll(u);
            expectUnroll += runUnrollOracle(u);
        }
        if (gotWarm != expectWarm) {
            System.out.println("FAIL: warmup oracle mismatch: got "
                + gotWarm + " want " + expectWarm);
            System.exit(1);
        }
        if (gotUnroll != expectUnroll) {
            System.out.println("FAIL: runUnroll warmup mismatch: got "
                + gotUnroll + " want " + expectUnroll);
            System.exit(1);
        }

        final int bigN = 100_000;
        // Exercise a couple of base values; all computed the same way.
        int[] bases = {7, 13, 101};
        for (int w = 0; w < 20; w++) {
            for (int b : bases) {
                long got = run(bigN, b);
                long want = runOracle(bigN, b);
                if (got != want) {
                    System.out.println("FAIL: big#" + w + " base=" + b
                        + ": got " + got + " want " + want);
                    System.exit(1);
                }
            }
        }

        // Big-phase runUnroll checks with varied N.
        int[] ns = {1000, 4001, 999_999};
        for (int w = 0; w < 50; w++) {
            for (int n : ns) {
                long got = runUnroll(n);
                long want = runUnrollOracle(n);
                if (got != want) {
                    System.out.println("FAIL: runUnroll big#" + w + " N=" + n
                        + ": got " + got + " want " + want);
                    System.exit(1);
                }
            }
        }

        System.out.println("LoopOptPassesTest: ALL OK");
    }
}
