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
 *
 * M4 widens that to NoEscape allocations with reference fields: scalarReplace step 0 first
 * erases the candidate's own write-barrier regions (the builder stamped each whole region
 * as `yuhu.write_barrier = !{i32 rid}`), and a candidate whose reference fields the pass
 * cannot account for is refused instead of half-mirrored.  Both halves -- the region checks
 * and what the deopt side still lacks -- are spelled out under "Known conservatism" below.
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
// narrowOop encode inline asm, a write barrier's card/region arithmetic
// (`yuhu.write_barrier`), same-method containers (phi / select) and
// comparison/null-checks are treated as transparent; a field load is inert for
// escape purposes (reading through the object exposes nothing), yet a
// reference-typed one -- an addrspace(1) load, or a narrow word that an
// `inttoptr to ptr addrspace(1)` decodes -- proves the field can hold a live oop, which is
// exactly what scalarReplace's reference-field gate has to account for (step 0 below): a
// scalar clone has no GC-visible home for a reference and the transform also erases the body
// memset that made the field read null; a field store whose ADDRESS derives from
// the anchor writes INTO the object (local).  Decache spills into the method's own
// frame alloca (%extended_sp) are
// recoverable when the decacher stamped them as deopt/GC homes (`yuhu.slot.oop`):
// the slot is recorded so a call that reaches the frame is caught, and the
// recorder can rebuild the value after the allocation is deleted (C2 treats
// local-slot stores the same way).  Any other frame-slot store is judged by what
// reads the slot back, from a per-function index of (frame alloca, byte offset)
// -> loads/stores: a slot with a reload -- the per-scope return slot written by
// YuhuTopLevelBlock::handle_return, which AlwaysInliner leaves as a store in the
// inlinee and a load in the caller's unified exit block -- is a *handoff*, and the
// walk crosses the store -> load hop so the consumer decides the verdict (putfield,
// call or `ret` on the far side escape; confined use stays NoEscape).  The
// transform forwards each followed reload to the stack object, which is what lets
// step 6 nullify the slot store without handing the reader a null.  The same
// forwarding serves a registered home that YuhuCacher::read_value_from_frame reads
// back after the call: null is a legal value for the home's OopMap claim and the
// recorder rebuilds a scalar home from its mirrors, reloaded or not.  A reloaded
// slot that a foreign value can reach, whose reload merges with a foreign value in
// a phi/select, or whose reload reaches a call has no sound rewriting and is
// classified GlobalEscape; so is a slot store that carries no channel tag and has
// no reload at all.  Four tags name the writable channels: `yuhu.slot.oop` (a
// deopt/GC home, registered with the recorder), `yuhu.return.slot` (the per-scope
// return handoff), `yuhu.inlinee.arg.slot` (a Path B inlinee's parameter binding,
// bare because it must never be registered as a home -- the decacher's sibling
// store at the inlinee's first call is what claims that offset) are all rewritable
// once their readers are forwarded; `yuhu.monitor.slot` (acquire_lock's
// BasicObjectLock) is not, since the runtime stub reads the lockee back out of the
// frame, so it stays a recorded spill for the rule in the next paragraph.  Lock
// elision is the one case that removes such a spill: once the driver has confirmed
// the region's stub calls are erased, eraseMonitorSlotStores deletes the
// `yuhu.monitor.slot` stores whose value denotes the anchor -- matched with the
// classifier's own denotation test (valueDenotesObject), not SSA identity, because
// `synchronized (localVar)` stores the interpreter local's pure-copy phi rather than
// the allocation anchor itself.  A candidate may only be scalarized once that erase
// has run (scalarReplace step 6 asserts on any leftover).  The
// object escapes (and is therefore not
// replaceable) the moment it is: stored as the VALUE of a store into foreign
// memory (including the encoded-i32 form of a putfield/putstatic), returned,
// thrown, or passed to a call it cannot be proven not to leak through.  A call
// that receives any pointer into a frame alloca we already recorded as holding
// the anchor is treated the same way: this is what monitorenter/monitorexit do
// (BasicObjectLock address adjacent to the spilled oop slot), and the runtime
// reads the oop back out of the frame.  Anything unrecognized defaults to
// GlobalEscape.
//
// Known conservatism (a reference-typed field is accounted for, never blanket-refused):
// a reference-typed field store makes the emitter compute the field's card-table entry
// (Serial / Parallel) or its region and remembered-set card (G1) out of the field address --
// ptrtoint / shift / xor / getelementptr, plus the tests, the branch into the slow
// path, the queue pushes and the leaf call on a full queue whose argument is that card
// address.  The builder stamps *the whole region of each barrier*, not just its
// arithmetic, with `yuhu.write_barrier = !{i32 rid}`, a module-unique id
// (stamp_barrier_region / next_barrier_region_id in yuhuBuilder.cpp), and the walk
// treats a stamped node as address arithmetic, so an object whose only "leak" is its
// own write barrier is classified NoEscape as it should be.  The program's own field
// store stays untagged, so a store of the object into foreign memory is still graded.
// Out_HasRefField used to end the matter there -- M3's scope was primitive-only, because the
// collector has to trace a reference field and a scalar clone has no home for one.  M4
// replaces that blanket refusal with per-field accounting: scalarReplace step 0
// (analyzeBarrierRegions / eraseBarrierRegions) deletes the candidate's own barrier regions
// from the IR, and it only claims a region it can
// prove it owns: attributed through the anchor's alias class, closed (no node's result
// used outside the region), one join block, entered only by the barrier's own branch,
// back out to that join, and with no invoke / landing pad / phi of the region in program
// code.  A region that fails any of that check refuses the candidate instead of being
// half removed.  The remaining reference-field shapes that have no mirror are refused
// the same way, by facts collected during the walk: a self-referential store (`h.f = h`
// -- a stack address cannot be mirrored as an oop), a reference field that is read at an
// offset no reference store in the method writes (deleting the allocation deletes do_new's
// memset, so the read would yield undef where the program would have seen null), and an
// access whose byte offset from the object is not a constant (an array element, or a
// field reached through a ptr<->int hop) -- a mirror is identified by its offset.
// NB: the region has to be *erased*, not merely ignored, once the object is scalarized:
// byte_map_base is
// `_byte_map - (heap_low_bound >> card_shift)` (cardTableModRefBS.cpp), so
// &byte_map_base[stack_addr >> card_shift] is either outside the array or the card
// of an unrelated heap location, and G1's queue push would log that address as a
// card; the surviving ptrtoint would also keep the addrspace(1) clone address-taken
// so SROA could not promote it into registers, leaving an alloca for RS4GC's
// findBaseDefiningValue (which has no AllocaInst case) to choke on -- the same
// failure the volatile-field rule exists to avoid.
// NB: the refusal facts and step 0 are the whole safety story for now.  The mirrored
// reference fields are not yet enumerated into the deopt operand bundle nor claimed as
// Location::narrowoop homes, so a deoptimization out of such a frame restores an undefined
// value for them -- which is why a shape the accounting cannot name is refused rather than
// scalarized, and why the trace prints how many regions a candidate erased.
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
