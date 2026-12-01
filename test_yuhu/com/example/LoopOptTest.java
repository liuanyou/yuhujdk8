package com.example;

/**
 * Reproducer for Yuhu tier-6 LLVM loop-optimization passes
 * (flag: YuhuLoopOptimization, default OFF).
 *
 * IR discriminator — .preheader block labels:
 *   LoopRotatePass calls LoopSimplify internally. LoopSimplify ensures each
 *   loop header has a unique preheader and names it "<header>.preheader".
 *   Yuhu's IR builder never produces a block named .preheader, so the
 *   presence of any label matching /\.preheader:/ in the post-runGCPasses
 *   RS4GC dump proves at least one loop pass fired.  With the flag OFF,
 *   runGCPasses skips the loop-pass block entirely → zero .preheader labels.
 *
 * Loop design:
 *   The outer for-loop (i = 0..N) is the canonical counted loop.  Inside the
 *   loop body, the noise branches (n0..n7) inflate block-count complexity so
 *   the method crosses YuhuComplexityThreshold=5000 naturally, without any
 *   threshold override, and reaches tier 6 via the standard promotion path.
 *
 *   The arithmetic (acc += (i ^ hbase) + hbase) is invariant-safe: hbase is a
 *   static field read inside the loop.  LICM would hoist the getstatic if the
 *   IR lowers it as a plain load; for a static field lowered as a runtime
 *   helper call, LICM correctly leaves it — the .preheader test does not
 *   depend on LICM hoisting, only on LoopRotate's structural output.
 *
 * Correctness:
 *   runOracle() is a straight-line copy of the same arithmetic with the loop
 *   body spelled identically but using a local variable for hbase.  Both arms
 *   must produce bitwise-identical longs.  DeoptimizeALot stress must also
 *   produce the same oracle (loop passes are semantically transparent).
 */
public class LoopOptTest {

    // Static mutable field read inside the loop body.
    // Not final: a runtime getstatic appears in each iteration's bytecode.
    static int hbase = 42;

    /**
     * Hot loop: counted outer loop + 8 noise branches for complexity.
     * The loop body is small enough that LoopRotate always fires.
     */
    static long run(int N) {
        long acc = 0;
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            // Read static field inside loop (visible in bytecode as getstatic)
            acc += (i ^ hbase) + hbase;

            // Noise: 8 bitwise branches inflate complexity past threshold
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
     * Oracle: identical arithmetic, hbase hoisted to local manually (always
     // done by the Java compiler for static finals, but we force it here so
     // the oracle is independent of JIT behavior).
     */
    static long runOracle(int N) {
        long acc = 0;
        int hb = hbase;          // snapshot: loop-invariant
        int n0 = 0, n1 = 1, n2 = 2, n3 = 3;
        int n4 = 4, n5 = 5, n6 = 6, n7 = 7;
        for (int i = 0; i < N; i++) {
            acc += (i ^ hb) + hb;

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

    public static void main(String[] args) throws Exception {
        // Validate fixture correctness on stock JVM (no Yuhu flags needed).
        final int warmN    = 32;
        final int warmIter = 200_000;
        long gotWarm    = 0;
        long expectWarm = 0;
        for (int w = 0; w < warmIter; w++) {
            gotWarm    += run(warmN);
            expectWarm += runOracle(warmN);
        }
        if (gotWarm != expectWarm) {
            System.out.println("FAIL: warmup oracle mismatch: got "
                + gotWarm + " want " + expectWarm);
            System.exit(1);
        }

        // Post-tier-6: run with larger N; hbase is frozen at 42 throughout,
        // so both arms always agree.
        final int bigN = 100_000;
        long big_want = runOracle(bigN);
        for (int w = 0; w < 20; w++) {
            long got = run(bigN);
            if (got != big_want) {
                System.out.println("FAIL: big#" + w + ": got " + got
                    + " want " + big_want);
                System.exit(1);
            }
        }

        System.out.println("LoopOptTest: ALL OK");
    }
}
