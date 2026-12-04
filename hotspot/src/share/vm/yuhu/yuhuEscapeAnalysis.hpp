/*
 * Copyright (c) 2024, Yuhu Compiler Project
 * DO NOT ALTER OR REMOVE COPYRIGHT NOTICES OR THIS FILE HEADER.
 *
 * This code is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License version 2 only.
 *
 * YuhuEscapeAnalysis - custom (Approach A) escape analysis, milestones M2+M3.
 *
 * Classifies every 'new' allocation (tagged !yuhu.new by do_new) as NoEscape /
 * ArgEscape / GlobalEscape over the post-inlining, pre-RS4GC tier-6 IR.
 *
 * When YuhuScalarReplacement is OFF (M2 behavior): analysis-only, mutates
 * nothing, reports under YuhuTraceEscapeAnalysis, returns PreservedAnalyses::all().
 *
 * When YuhuScalarReplacement is ON (M3): additionally rewrites each NoEscape
 * primitive-only allocation into a stack alloca + addrspacecast, erases the
 * slow-path new_instance call, and returns PreservedAnalyses::none().  The
 * subsequent ADCE/SROA/DSE/SimplifyCFG pass group (added in runGCPasses) then
 * scalarizes the alloca into SSA registers and cleans dead allocation code.
 */

#ifndef SHARE_VM_YUHU_YUHUESCAPENALYSIS_HPP
#define SHARE_VM_YUHU_YUHUESCAPENALYSIS_HPP

#include "yuhu/llvmHeaders.hpp"

#include "llvm/IR/PassManager.h"

namespace llvm {

class Function;

// Escape states, mirroring the semantics of HotSpot C2's enum EscapeState in
// opto/escape.hpp (UnknownEscape / NoEscape / ArgEscape / GlobalEscape).
//   NoEscape     - the object never leaves the method/thread and is never
//                  stored/returned/thrown/passed to a call: scalar-replaceable.
//   ArgEscape    - the object is only handed to calls (arguments) but is not
//                  otherwise leaked out of the method.
//   GlobalEscape - the object reaches memory, a return, a throw, or a heap
//                  store: it must remain a real GC-rootable heap object.
enum class YuhuEscapeState {
  Unknown,
  NoEscape,
  ArgEscape,
  GlobalEscape
};

//===----------------------------------------------------------------------===//
//
// YuhuEscapeAnalysisPass
//
// Why this exists
// ---------------
// Yuhu lowers 'new' (YuhuTopLevelBlock::do_new) to a thread-local TLAB bump or
// a shared-Eden CAS plus a slow-path YuhuRuntime::new_instance vm-call, yielding
// a `ptr addrspace(1)` value. Every such oop is a candidate GC root once it is
// live across a safepoint. When an object is in fact confined to a single
// method and never reaches heap memory, a call argument, a return value or a
// throw, that allocation (and its root) is pure overhead and, in a pipeline
// that already has derived-pointer hazards, extra GC-visible state. Proving
// non-escape is the precondition for scalar replacement.
//
// The classifier is a conservative use-graph walk from each allocation anchor.
// Address arithmetic (getelementptr / bitcast / addrspacecast / ptr<->int), the
// narrowOop encode inline asm, same-method containers (phi / select) and
// comparison/null-checks are treated as transparent; field loads are inert; a
// field store whose ADDRESS derives from the anchor writes INTO the object
// (local).  Decache spills into the method's own frame alloca (%extended_sp)
// are recoverable: the slot is recorded and every load from it re-joins the
// walk, so a spill -> reload -> putstatic publish is still caught (C2 treats
// local-slot stores the same way).  The object escapes (and is therefore not
// replaceable) the moment it is: stored as the VALUE of a store into foreign
// memory (including the encoded-i32 form of a putfield/putstatic), returned,
// thrown, or passed to a call it cannot be proven not to leak through.  A call
// that receives any pointer into a frame alloca we already recorded as holding
// the anchor is treated the same way: this is what monitorenter/monitorexit do
// (BasicObjectLock address adjacent to the spilled oop slot), and the runtime
// reads the oop back out of the frame.  Anything unrecognized defaults to
// GlobalEscape.
//
// Known conservatism (aligned with the M3 primitive-only scope): an object with
// a reference-typed field emits a card-table write barrier that feeds
// ptrtoint(field-address) into a runtime call, which this walk reads as an
// escape.  Such objects are outside M3's transform anyway, so the false-positive
// is harmless; extending the walk (and the transform) to reference fields is M4.
// NB: frame-slot recoverability is classification-level only; M3 must still
// reconcile every allocation whose slot was live at a call that receives the
// frame (deopt/GC materialization) before deleting the allocation.
//
// Placement: FunctionPassManager in YuhuIRTransformer::runGCPasses, added after
// InstCombine/SimplifyCFG and strictly before YuhuRewriteStatepointsForGC,
// gated on the YuhuEscapeAnalysis product flag.  When YuhuScalarReplacement is
// also on, ADCE+SROA+DSE+SimplifyCFG are added immediately after this pass to
// complete the scalarization pipeline before RS4GC.
//
//===----------------------------------------------------------------------===//
class YuhuEscapeAnalysisPass
    : public PassInfoMixin<YuhuEscapeAnalysisPass> {
public:
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &FAM);
};

} // end namespace llvm

#endif // SHARE_VM_YUHU_YUHUESCAPENALYSIS_HPP
