/*
 * Copyright (c) 2000, 2010, Oracle and/or its affiliates. All rights reserved.
 * Copyright 2008, 2009, 2010 Red Hat, Inc.
 * DO NOT ALTER OR REMOVE COPYRIGHT NOTICES OR THIS FILE HEADER.
 *
 * This code is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License version 2 only, as
 * published by the Free Software Foundation.
 *
 * This code is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License
 * version 2 for more details (a copy is included in the LICENSE file that
 * accompanied this code).
 *
 * You should have received a copy of the GNU General Public License version
 * 2 along with this work; if not, write to the Free Software Foundation,
 * Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301 USA.
 *
 * Please contact Oracle, 500 Oracle Parkway, Redwood Shores, CA 94065 USA
 * or visit www.oracle.com if you need additional information or have any
 * questions.
 *
 */

#ifndef SHARE_VM_YUHU_YUHU_GLOBALS_HPP
#define SHARE_VM_YUHU_YUHU_GLOBALS_HPP

#include "runtime/globals.hpp"
#include "runtime/atomic.hpp"
#ifdef TARGET_ARCH_zero
# include "yuhu_globals_zero.hpp"
#endif
// Note: AArch64 does not need platform-specific globals

#define YUHU_FLAGS(develop, develop_pd, product, product_pd, diagnostic, notproduct) \
                                                                              \
  /* compiler threads */                                                      \
  product(intx, YuhuCompilerThreads, 2,                                      \
          "Number of Yuhu compiler threads")                                  \
                                                                              \
  /* inlining */                                                              \
  product(intx, YuhuMaxInlineSize, 32,                                       \
          "Maximum bytecode size of methods to inline when using Yuhu")      \
                                                                              \
  product(intx, YuhuMaxInlineLevel, 2,                                       \
          "Maximum depth of nested method inlining when using Yuhu")         \
                                                                              \
  product(intx, YuhuHotInlineSize, 325,                                      \
          "Maximum bytecode size of methods to inline at hot call sites "      \
          "(analogous to C2's FreqInlineSize)")                                \
                                                                              \
  product(intx, YuhuInlineHotRatio, 10,                                      \
          "A call site is considered hot when executions at the site per "     \
          "caller invocation reaches this ratio; hot sites relax the inline "  \
          "size limit to YuhuHotInlineSize and devirtualize the callee")       \
                                                                              \
  product(intx, YuhuInlineHotReceiverPercent, 50,                            \
          "Minimum percentage of total site executions attributed to the "     \
          "dominant receiver type before profile-driven devirtualization "     \
          "is attempted (analogous to C2's TypeProfileMajorReceiverPercent)")  \
                                                                              \
  develop(bool, YuhuTraceInlining, false,                                    \
          "Trace inlining decisions during compilation")                     \
                                                                              \
  product(bool, YuhuLLVMInlining, false,                                     \
          "Inline eligible callees as separate LLVM functions merged by the " \
          "AlwaysInliner pass instead of only supporting the bytecode-level " \
          "inliner for straight-line callees")                               \
                                                                              \
  product(bool, YuhuDevirtualize, true,                                      \
          "At the optimized tier, use the caller's receiver-type profile to " \
          "substitute a monomorphic concrete target for invokevirtual sites " \
          "in the inline plan; a receiver-klass guard will be emitted at IR " \
          "generation before the substitution becomes observable")            \
                                                                              \
  product(bool, YuhuBranchProbabilities, true,                               \
          "At the optimized tier, use the caller's two-way branch profile "   \
          "(BranchData taken/not_taken) to orient conditional branches so "   \
          "the hot edge is the br's first successor, and attach LLVM !prof "   \
          "branch_weights metadata for downstream layout passes")             \
                                                                              \
  product(bool, YuhuSwitchProfile, true,                                    \
          "At the optimized tier, attach LLVM !prof branch_weights metadata "  \
          "to tableswitch/lookupswitch SwitchInsts built from the caller's "   \
          "MultiBranchData profile (default count plus per-case counts, with "  \
          "skipped-default case traffic folded into the default weight)")     \
                                                                              \
  product(bool, YuhuProfileNullCast, false,                                 \
          "At the optimized tier, when the caller MDO's BitData null_seen "   \
          "flag has never fired at this checkcast or instanceof bci, "        \
          "redirect the null successor to an uncommon-trap block and mark "   \
          "the cast (or the source object of a fused instanceof-if pattern) "  \
          "value as zero_checked, so downstream getfield/invokevirtual/"      \
          "array-access null checks on that SSA value are elided")           \
                                                                              \
  product(bool, YuhuLoopOptimization, true,                                 \
          "At the optimized tier only, run LLVM loop-rotation, induction-"   \
          "variable simplification and LICM before InstCombine/SimplifyCFG "  \
          "in runGCPasses().  Gated on the yuhu-comp-level module flag set "   \
          "by compile_method so the fast tier (level 5) pipeline is unchanged." \
          "Tier-6 IR must be lowered to GC statepoints after these passes.") \
                                                                              \
  product(bool, YuhuIndVarSimplify, true,                                     \
          "When YuhuLoopOptimization is on, also run LLVM IndVarSimplify "   \
          "(canonical SCEV induction variables and pointer-IV formation) in " \
          "the tier-6 loop group.  Safe to enable now: YuhuSinkDerivedOopAddr" \
          "Pass re-materializes every loop-invariant addrspace(1) getelementptr"\
          " (including the %scevgep value IndVarSimplify forms) at its uses "  \
          "before RS4GC, so no interior pointer is ever live across a "        \
          "safepoint call and the recorder cannot root a base+offset value as " \
          "an exact oop.  Set OFF only to A/B against the pre-fix pipeline.")  \
                                                                              \
  product(bool, YuhuSinkDerivedOopAddr, true,                                 \
          "When YuhuLoopOptimization is on, run a post-LICM repair pass "     \
          "that re-interiorizes addrspace(1) getelementptr values that LICM "  \
          "hoisted into a loop preheader (for example the elementData.length "  \
          "field address). A Java reference is always an object start, so an "  \
          "addrspace(1) GEP is only ever an interior or field address; HotSpot " \
          "JDK8 OopMaps have no derived-pointer concept, so the stackmap "      \
          "recorder roots a hoisted interior pointer as an EXACT oop and a "    \
          "moving collector corrupts it. Sinking the GEP back into the loop "   \
          "header keeps it call-dead, restoring the safe pre-LICM behaviour "   \
          "while leaving every other LICM transformation intact.")              \
                                                                              \
  /* escape analysis */                                                       \
  product(bool, YuhuEscapeAnalysis, false,                                    \
          "At the optimized tier, run a custom escape-analysis pass over the "  \
          "post-inlining, pre-RS4GC IR to classify each 'new' allocation as "    \
          "NoEscape / ArgEscape / GlobalEscape.  Analysis alone: it mutates "      \
          "nothing until YuhuScalarReplacement is turned on as well, which rewrites " \
          "the classified non-escaping allocations into stack values so they never "  \
          "become GC roots.  Off by default.")                                    \
                                                                              \
  develop(bool, YuhuTraceEscapeAnalysis, false,                               \
          "Print per-method, per-allocation escape-analysis verdicts and the "   \
          "first escape reason when YuhuEscapeAnalysis is on.")                 \
                                                                              \
  /* escape analysis: constructor inlining (M3-pre) */                        \
  product(bool, YuhuInlineInitializers, false,                                \
          "When on, may_be_inlinable accepts an instance initializer whose "   \
          "chain terminates at Object.<init> AND whose body fits the confined "  \
          "shape (aload_0; invokespecial super.<init>; {aload_0; primitive "      \
          "push; putfield primitive field}*; return) on a non-finalizable "      \
          "holder.  Path B claims such callees; the stores inside <init> "       \
          "become own-object stores in the caller after AlwaysInliner, so "      \
          "YuhuEscapeAnalysisPass can classify the allocation NoEscape instead " \
          "of degrading it to ArgEscape at the residual <init> call.  Off by "   \
          "default: requires YuhuLLVMInlining to have any observable effect "    \
          "because Path A's is_inlinable still rejects invokes, so a confined "  \
          "initializer without YuhuLLVMInlining stays a real call and keeps "    \
          "relying on the M2 !yuhu.init_confined metadata tag.")                \
                                                                              \
  develop(bool, YuhuTraceInlineInitializers, false,                           \
          "Print per-candidate decisions of YuhuInliner::is_confined_"           \
          "initializer and whether may_be_inlinable accepted it under "         \
          "YuhuInlineInitializers.")                                            \
                                                                              \
  /* escape analysis: scalar replacement (M3 primitive-only, M4 reference fields) */       \
  product(bool, YuhuScalarReplacement, false,                                 \
          "When YuhuEscapeAnalysis is also on, transform NoEscape "             \
          "allocations into a stack alloca plus SROA, "                         \
          "eliminating the heap object, its TLAB/Eden bump and its slow-path "  \
          "new_instance call so the allocation never becomes a GC root.  "       \
          "Allocations whose own-field stores are all non-pointer (primitive "   \
          "fields) are always rewritten.  A reference-field object is rewritten " \
          "too, but only when the transform can account for every reference field: "  \
          "the write-barrier regions of its reference stores are erased from the IR "  \
          "(a leftover ptrtoint of the field address is what stops SROA from promoting "  \
          "the stack object) and its reference stores become stack traffic.  A "  \
          "self-referential store, a reference field that is read but never "     \
          "written, an access whose offset is not a constant and a barrier region "  \
          "the pass cannot prove it owns each keep the object heap-allocated.  "    \
          "Reference-field mirrors are enumerated into the deopt operand bundle and "   \
          "reconstructed at deopt from their Location::narrowoop (compressed) or "  \
          "Location::oop (uncompressed) field home.  "                  \
          "Requires YuhuEscapeAnalysis; no effect without it.  Off by default.")     \
                                                                                     \
  develop(bool, YuhuTraceScalarReplacement, false,                                   \
          "Trace scalar replacement 8 steps and work with YuhuDumpIRToFile flag to dump IR") \
                                                                              \
  /* lock elision (Phase A classification is under YuhuEscapeAnalysis) */     \
  product(bool, YuhuLockElision, false,                                       \
          "When YuhuEscapeAnalysis is also on, erase the monitorenter/monitorexit "  \
          "runtime stub calls for a NoEscape allocation whose ONLY demotion was a "   \
          "confined monitor, so a lock on a thread-local object costs nothing.  On "  \
          "its own this leaves the object heap-allocated (independent of "            \
          "YuhuScalarReplacement) and only the locking side effects are removed.  "   \
          "Elision applies to any "   \
          "confined synchronized region; a region that keeps the monitor across a "     \
          "deopt-capable safepoint (call or poll) has that safepoint's MonitorValue "   \
          "emitted with eliminated=true, so relock_objects re-acquires the erased "     \
          "lock before the interpreter resumes.  With YuhuScalarReplacement also on, a "  \
          "otherwise-scalarizable confined object whose region is provably safepoint-free is "  \
          "further scalarized: its BasicObjectLock slot store is erased and the heap "  \
          "allocation folded into a stack alloca (Phase C.1).  A region that keeps the "  \
          "monitor across surviving safepoints is also scalarized when every such "  \
          "safepoint's bundle can bind its eliminated MonitorValue owner to the "  \
          "reconstructed ObjectValue (Phase C.2); reference-field lockees then rely on "  \
          "the mirror-slice OopMap root claim to survive mid-region collections.  Off by "  \
          "default: requires YuhuEscapeAnalysis.")                                        \
                                                                              \
  develop(bool, YuhuTraceLockElision, false,                                  \
          "Print per-method lock-elision decisions of YuhuLockElision: whether a "  \
          "confined monitor's stub calls were erased, whether the object was also "  \
          "scalarized (Phase C.1, or Phase C.2 across marked safepoints), and, for "  \
          "Phase B.2 regions, how many in-region safepoints were marked eliminated.")              \
                                                                              \
  product(ccstr, YuhuOptimizationLevel, "Default",                           \
          "The optimization level passed to LLVM, possible values: None, Less, Default and Agressive") \
                                                                              \
  /* compiler debugging */                                                    \
  develop(ccstr, YuhuPrintTypeflowOf, NULL,                                  \
          "Print the typeflow of the specified method")                       \
                                                                              \
  develop(ccstr, YuhuCompileOnlyOf, NULL,                                  \
          "Compile the specified method only")                       \
                                                                              \
  develop(ccstr, YuhuCompileExcludeOf, NULL,                                 \
          "Exclude specified methods from Yuhu compilation (comma-separated patterns)") \
                                                                                     \
  develop(bool, YuhuCompileNormalOnly, false,                                  \
          "Compile normal method only")                                                 \
                                                                                     \
  develop(bool, YuhuCompileOsrOnly, false,                                  \
          "Compile osr method only")                       \
                                                                              \
  diagnostic(ccstr, YuhuPrintBitcodeOf, NULL,                                \
          "Print the LLVM bitcode of the specified method")                   \
                                                                              \
  diagnostic(ccstr, YuhuPrintAsmOf, NULL,                                    \
          "Print the asm of the specified method")                            \
                                                                              \
  diagnostic(bool, YuhuTraceMachineCode, false,                               \
          "Trace machine code generation from LinkGraph (AArch64 disassembly)") \
                                                                                     \
  diagnostic(ccstr, YuhuStackMapFile, NULL,                                    \
          "Dump stack map to file (default file is yuhu_stack_map.txt)")                            \
                                                                              \
  diagnostic(ccstr, YuhuMonitorFile, NULL,                                     \
          "Dump YuhuRuntime monitor enter/exit trace to file; no trace when not set") \
                                                                              \
  diagnostic(ccstr, YuhuVerifyOopFile, NULL,                                   \
          "Dump YuhuRuntime verify_oop_wrapper trace to file; no trace when not set") \
                                                                              \
  diagnostic(ccstr, YuhuStarRootFile, NULL,                                    \
          "Dump buffered-GC-root StarTask record-time trace to file; no trace when not set") \
                                                                              \
  diagnostic(bool, YuhuTraceIRCompilation, false,                             \
          "Trace IR to object file compilation (print IR and disassemble object file)") \
                                                                              \
  develop(bool, YuhuTraceBytecodes, false,                                   \
          "Trace bytecode compilation")                                       \
                                                                              \
  diagnostic(bool, YuhuTraceInstalls, false,                                 \
          "Trace method installation")                                        \
                                                                              \
  diagnostic(bool, YuhuPerformanceWarnings, false,                           \
          "Warn about things that could be made faster")                      \
                                                                              \
  develop(ccstr, YuhuVerifyFunction, NULL,                                   \
          "Runs LLVM verify over LLVM IR")                                    \
                                                                              \
  diagnostic(bool, YuhuDumpIRToFile, false,                                   \
          "Dump LLVM IR to _tmp_yuhu_ir_*.ll files for debugging")            \
                                                                              \
  diagnostic(bool, YuhuTraceOsrCompilation, false,                            \
          "Trace osr compilation")                                            \
                                                                              \
  diagnostic(bool, YuhuTracePHI, false,                                       \
          "Trace phi state")                                                  \
                                                                              \
  diagnostic(bool, YuhuTraceFunction, false,                                  \
          "Trace function")                                                   \
                                                                              \
  develop(bool, YuhuCheckNarrowOopInvariant, true,                             \
          "Fail the compilation if the middle-end removes the compressed-oop " \
          "encode in front of a narrowOop field store")                        \
                                                                              \
  develop(bool, YuhuBreakNarrowOopEncode, false,                               \
          "Self-test for YuhuCheckNarrowOopInvariant: emit the pre-082 "       \
          "pointer<->integer encode/decode shape so the check has something "  \
          "to catch.  Never enable outside an experiment.")                   \
                                                                              \
  diagnostic(bool, YuhuTraceOffset, false,                                    \
          "Trace offset")                                                     \

// Yuhu frame layout constants
const int YUHU_FRAME_HEADER_WORDS = 6;  // Frame header size in words

// AArch64 instruction encodings
const uint32_t BLR_MASK = 0xFFFFFC1F;
const uint32_t BLR_PATTERN = 0xD63F0000;
const uint32_t B_MASK = 0xFC000000;
const uint32_t B_PATTERN = 0x14000000;

const uint64_t X0_SP_ALLOCA_STATEPOINT_ID = 1028;

// Global unique statepoint ID generator
// Reserved range: 0-9999 for special statepoints (deopt, alloca, etc.)
// Dynamic statepoints start from 10000
const uint64_t DYNAMIC_STATEPOINT_ID_START = 10000;

class YuhuStatepointIDGenerator : public AllStatic {
 private:
  static volatile jlong _next_id;
  
 public:
  // Generate next globally unique statepoint ID
  static uint64_t next() {
    return Atomic::add(1, &_next_id);
  }
  
  // Initialize the counter (called once at JVM startup)
  static void initialize() {
    _next_id = DYNAMIC_STATEPOINT_ID_START;
  }
  
  // Get current counter value (for debugging)
  static uint64_t current() {
    return _next_id;
  }
};

YUHU_FLAGS(DECLARE_DEVELOPER_FLAG, DECLARE_PD_DEVELOPER_FLAG, DECLARE_PRODUCT_FLAG, DECLARE_PD_PRODUCT_FLAG, DECLARE_DIAGNOSTIC_FLAG, DECLARE_NOTPRODUCT_FLAG)

#endif // SHARE_VM_YUHU_YUHU_GLOBALS_HPP
