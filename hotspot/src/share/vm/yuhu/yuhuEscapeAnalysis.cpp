/*
 * Copyright (c) 2024, Yuhu Compiler Project
 * DO NOT ALTER OR REMOVE COPYRIGHT NOTICES OR THIS FILE HEADER.
 *
 * This code is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License version 2 only.
 *
 * See yuhuEscapeAnalysis.hpp for the full rationale.  In short: conservatively
 * classify every !yuhu.new-tagged allocation as NoEscape / ArgEscape /
 * GlobalEscape by walking the anchor's use graph, and report it.  This milestone
 * (M2) mutates no IR.
 *
 * NB: HotSpot declares its own global ::Instruction, so every LLVM Instruction
 * reference below is spelled llvm::Instruction (or reached via `using`).
 */

#include "precompiled.hpp"
#include "yuhu/yuhuEscapeAnalysis.hpp"
#include "yuhu/yuhu_globals.hpp"
// M4.1: attach scalar-replaced field values as LLVM "deopt" operand bundles
// on every deopt-capable call site and record the per-site MirrorFieldInfo
// side table for the debug-information recorder.  The recorder header only
// forward-declares llvm::Module, so its include order relative to the raw
// LLVM headers below is unconstrained.
#include "yuhu/yuhuDebugInformationRecorder.hpp"
// M4 ref-field default-init: reuse the builder's single-source narrowOop store tag
// (YuhuNarrowOopInvariant::mark_store) rather than re-spelling the metadata string.
// Pulled in before the raw-LLVM block below; the header brings its own llvmHeaders.hpp,
// which restores HotSpot's two-argument assert().
#include "yuhu/yuhuInvariants.hpp"
#include "oops/oop.hpp"          // oopDesc::mark_offset_in_bytes, klass_offset_in_bytes
#include "memory/universe.hpp"    // UseCompressedClassPointers
#include "utilities/globalDefinitions.hpp" // BasicType (T_INT/T_LONG/...) and sizeof(narrowKlass)
#include "runtime/thread.hpp"     // Thread::current()->resource_area()
#include "memory/resourceArea.hpp" // ResourceObj / ResourceMark
// Step 6b default-init: enumerate the allocation's instance fields from its
// Klass so each primitive field can be zero-initialised at scalar-object
// creation.  Reuses the very same InstanceKlass::do_nonstatic_fields walk that
// Deoptimization::reassign_fields runs at deopt time, so the mirrored field set
// and its order agree with the runtime consumer by construction.
#include "oops/instanceKlass.hpp"      // InstanceKlass, FieldClosure, do_nonstatic_fields
#include "runtime/fieldDescriptor.hpp" // fieldDescriptor (offset, field_type)
#include "classfile/javaClasses.hpp"   // java_lang_Class::as_Klass
#include "runtime/jniHandles.hpp"      // JNIHandles::resolve (klass-mirror handle -> oop)

// Raw LLVM headers stay after every HotSpot include (house rule documented in
// yuhuInvariants.cpp), and they are additionally bracketed by an assert() push/pop, the
// same way yuhuCompiler.cpp and yuhuDebugInformationRecorder.cpp do it: those headers
// reach libc++'s <cassert>, whose one-argument assert() macro would otherwise replace the
// two-argument HotSpot one that precompiled.hpp installed, and every assert() further
// down this file would then fail to compile.  Whether a given LLVM header triggers that
// depends on its include chain, so it is guarded rather than tested: this file used to
// get away without the pragma until step 0 started including llvm/Transforms/Utils/
// BasicBlockUtils.h.
#pragma push_macro("assert")
#ifdef assert
#undef assert
#endif

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Support/FileSystem.h"
// M4 step 0: ReplaceInstWithInst / DeleteDeadBlocks, used to cut a candidate's write
// barrier regions out of the CFG.  Transforms/Utils is already on the link line for
// this library (YuhuRewriteStatepointsForGC calls removeUnreachableBlocks).
#include "llvm/Transforms/Utils/BasicBlockUtils.h"

#include <string>
#include <system_error>
#include <utility>
#include <algorithm> // std::sort (step 8 mirror ordering)

#pragma pop_macro("assert")

using namespace llvm;

namespace {

const char *escapeStateName(YuhuEscapeState S) {
  switch (S) {
    case YuhuEscapeState::NoEscape:    return "NoEscape";
    case YuhuEscapeState::ArgEscape:   return "ArgEscape";
    case YuhuEscapeState::GlobalEscape: return "GlobalEscape";
    default:                           return "Unknown";
  }
}

// True if V is nothing more than address arithmetic rooted at Base: a chain of
// getelementptr / bitcast / addrspacecast / ptr<->int casts.  Such values carry
// the same object identity as Base, so they do not by themselves constitute an
// escape; only what their USERS do matters.
//
// `Extra` optionally holds additional roots: values that denote the same object
// without being reachable by address arithmetic from Base -- the frame-slot
// reloads the escape walk crossed (see Aliases in classifyAllocation).  Without
// them a putfield of a reloaded object reads as an integer store: the narrowOop
// encode of the reload is the encode's operand, and the load underneath it is not
// a derivation step, so the storing side would look unrelated to the object.
bool derivesFrom(const Value *Base, const Value *V,
                 const DenseSet<const Value *> *Extra = nullptr) {
  SmallVector<const Value *, 16> Work;
  Work.push_back(V);
  DenseSet<const Value *> Seen;
  while (!Work.empty()) {
    const Value *Cur = Work.pop_back_val();
    if (Cur == Base || (Extra && Extra->count(Cur)))
      return true;
    if (!Seen.insert(Cur).second)
      continue;
    if (const auto *G = dyn_cast<GetElementPtrInst>(Cur))
      Work.push_back(G->getPointerOperand());
    else if (const auto *B = dyn_cast<BitCastInst>(Cur))
      Work.push_back(B->getOperand(0));
    else if (const auto *A = dyn_cast<AddrSpaceCastInst>(Cur))
      Work.push_back(A->getOperand(0));
    else if (const auto *P = dyn_cast<PtrToIntInst>(Cur))
      Work.push_back(P->getPointerOperand());
    else if (const auto *I = dyn_cast<IntToPtrInst>(Cur))
      Work.push_back(I->getOperand(0));
    else if (const auto *T = dyn_cast<TruncInst>(Cur))
      // i64 -> i32 truncation inside the narrowOop encode chain (see below).
      Work.push_back(T->getOperand(0));
    else if (const auto *CB = dyn_cast<CallBase>(Cur))
      // The narrowOop encode is opaque inline asm that converts the object's
      // address to its compressed form.  It is NOT a leak by itself -- the
      // leak is whichever store consumes the encoded value -- so the encoded
      // integer must still count as anchor-derived.
      if (CB->getMetadata("yuhu.narrow_oop_encode") && CB->arg_size() > 0)
        Work.push_back(CB->getArgOperand(0));
  }
  return false;
}

// True if Addr is a pure address-arithmetic chain (getelementptr /
// bitcast / addrspacecast, no ptr<->int hop) rooted directly at a stack
// AllocaInst, and if so return that base and the constant byte offset.
//
// This recognizes Yuhu's decache spill target: Java locals and stack values
// are materialized into the extended-frame alloca array (%extended_sp).
// A store there keeps the object method-local -- the slot dies with the
// frame, exactly the case HotSpot C2 also treats as non-escaping.  Thread
// slots (reached via inttoptr(thread+offset)), globals (@__metadata_slot_*)
// and heap fields (ptr addrspace(1) bases) never match this shape, so the
// rule stays narrow.  NB: llvm::-qualified -- HotSpot has its own ::DataLayout.
bool asFrameSlot(const Value *Addr, const llvm::DataLayout &DL,
                 const Value *&Base, int64_t &Off) {
  const Value *Cur = Addr;
  Off = 0;
  while (true) {
    if (const auto *G = dyn_cast<GetElementPtrInst>(Cur)) {
      APInt Idx(DL.getPointerSizeInBits(/*AddrSpace=*/0), 0, /*isSigned=*/true);
      if (!G->accumulateConstantOffset(DL, Idx))
        return false;
      Off += Idx.getSExtValue();
      Cur = G->getPointerOperand();
    } else if (const auto *BC = dyn_cast<BitCastInst>(Cur))
      Cur = BC->getOperand(0);
    else if (const auto *ASC = dyn_cast<AddrSpaceCastInst>(Cur))
      Cur = ASC->getOperand(0);
    else
      break;
  }
  if (const auto *AI = dyn_cast<AllocaInst>(Cur)) {
    Base = AI;
    return true;
  }
  return false;
}

// Every frame-slot access in the function, indexed by (frame alloca base,
// constant byte offset).  The classifier needs the *loads* to cross the
// store -> load hop that Yuhu's frame materialization creates -- a Path B
// inlinee's result is written to its return slot by handle_return and read back
// at the unified exit block, and that reload is not a user of the allocation
// anchor, so a pure use-graph walk cannot see the consumer -- and the *stores*
// to prove that a reloaded slot cannot hold anybody else's value.
//
// Keyed on the (base, offset) pair and never on a value name: all of a scope's
// slots hang off that scope's single %extended_sp alloca (YuhuStack::slot_addr),
// which AlwaysInliner merges into the caller function, so the pair identifies a
// physical slot while its name does not (later passes rename or drop the slot
// GEP's name entirely when the access needs a cast).
struct SlotAccesses {
  SmallVector<LoadInst *, 4> Loads;
  SmallVector<StoreInst *, 4> Stores;
};
using SlotIndex = DenseMap<std::pair<const Value *, int64_t>, SlotAccesses>;

SlotIndex buildSlotIndex(Function &F, const llvm::DataLayout &DL) {
  SlotIndex Index;
  for (BasicBlock &BB : F) {
    // llvm::-qualified: HotSpot declares its own global ::Instruction.
    for (llvm::Instruction &I : BB) {
      const Value *Ptr;
      if (const auto *LI = dyn_cast<LoadInst>(&I))
        Ptr = LI->getPointerOperand();
      else if (const auto *SI = dyn_cast<StoreInst>(&I))
        Ptr = SI->getPointerOperand();
      else
        continue;
      const Value *Base;
      int64_t Off;
      if (!asFrameSlot(Ptr, DL, Base, Off))
        continue;
      SlotAccesses &Acc = Index[std::make_pair(Base, Off)];
      if (const auto *LI = dyn_cast<LoadInst>(&I))
        Acc.Loads.push_back(cast<LoadInst>(&I));
      else
        Acc.Stores.push_back(cast<StoreInst>(&I));
    }
  }
  return Index;
}

// -----------------------------------------------------------------------------
// Reference-typed heap loads, indexed once per function (#5/#8 detection).
//
// Under UseCompressedOops a reference field is an i32 word, so a getfield of an
// object is type-indistinguishable from an int field read.  The WRITE side solves
// that with the `yuhu.narrow_oop_store` tag (YuhuNarrowOopInvariant::mark_store,
// see the StoreInst branch below); nothing tags the READ side, and a field that
// is read without ever being written in this method left the classifier blind --
// it reported the object primitive-only, the transform deleted the allocation
// together with do_new's body memset, and the read yielded an undef word that its
// consumer decodes into an arbitrary pointer and publishes into a real field
// through a barrier, which logs the garbage as a GC root.
//
// The read is identifiable structurally, without the klass layout:
// YuhuBlock's do_field_access expands a reference getfield through
// YuhuBuilder::CreateDecodeHeapOop whenever compressed oops are on -- even when the
// value is only compared against null -- and that function always ends in
// `inttoptr to ptr addrspace(1)`:
//     load i32 -> zext i64 -> opaque `lsl` asm -> [add narrow_oop_base] -> inttoptr
// No primitive field read grows an inttoptr into the GC addrspace.  Peel backwards
// from each such inttoptr to the loads underneath it.  Under !UseCompressedOops
// the getfield is already a ptr addrspace(1) load, which loadsReferenceValue
// detects from the loaded type instead.
//
// The peel is deliberately narrow: one-operand casts, an add/sub/shift of a
// constant (the base and shift forms), an opaque inline-asm hop, and phi/select
// merges (a narrow word merged with another can still be an oop).  A value that
// reaches an inttoptr through anything else is not attributable to a load, so
// nothing is recorded for it.
//
// llvm::-qualified throughout: this translation unit also sees HotSpot's own
// ::Instruction / ::Value (see the same note on buildSlotIndex above).
void collectReferenceLoads(const llvm::Function &F,
                           llvm::DenseSet<const llvm::LoadInst *> &Out) {
  llvm::SmallVector<const llvm::Value *, 32> Work;
  llvm::DenseSet<const llvm::Value *> Seen;

  for (const llvm::BasicBlock &BB : F) {
    for (const llvm::Instruction &I : BB) {
      const auto *I2P = llvm::dyn_cast<llvm::IntToPtrInst>(&I);
      if (!I2P || !I2P->getType()->isPointerTy() ||
          I2P->getType()->getPointerAddressSpace() != 1)
        continue;
      Work.push_back(I2P->getOperand(0));
    }
  }

  while (!Work.empty()) {
    const llvm::Value *V = Work.pop_back_val();
    if (!Seen.insert(V).second)
      continue;

    if (const auto *LI = llvm::dyn_cast<llvm::LoadInst>(V)) {
      // A reference read straight out of the heap: an integer word (the narrow
      // form) taken from an address in the GC addrspace.
      if (LI->getType()->isIntegerTy() &&
          LI->getPointerOperand()->getType()->isPointerTy() &&
          LI->getPointerOperand()->getType()->getPointerAddressSpace() == 1)
        Out.insert(LI);
      continue;
    }
    if (const auto *CI = llvm::dyn_cast<llvm::CastInst>(V)) {
      Work.push_back(CI->getOperand(0));
      continue;
    }
    if (const auto *BO = llvm::dyn_cast<llvm::BinaryOperator>(V)) {
      for (const llvm::Use &U : BO->operands())
        if (!llvm::isa<llvm::Constant>(U.get()))
          Work.push_back(U.get());
      continue;
    }
    if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(V)) {
      // The opaque shift / base hop of CreateDecodeHeapOop.  Inline asm only --
      // a real callee's result is not a heap word this pass can attribute.
      if (!CB->getCalledFunction()) {
        for (const llvm::Value *A : CB->args())
          if (!llvm::isa<llvm::Constant>(A))
            Work.push_back(A);
      }
      continue;
    }
    if (const auto *PN = llvm::dyn_cast<llvm::PHINode>(V)) {
      for (const llvm::Value *A : PN->incoming_values())
        Work.push_back(A);
      continue;
    }
    if (const auto *SEL = llvm::dyn_cast<llvm::SelectInst>(V)) {
      Work.push_back(SEL->getTrueValue());
      Work.push_back(SEL->getFalseValue());
      continue;
    }
  }
}

// True if `LI` reads a reference rather than a primitive: the loaded value either
// is an oop (uncompressed references) or is decoded into one (see
// collectReferenceLoads).  Whether the address belongs to the candidate is a
// separate question, answered by the caller's derivesFrom test.
bool loadsReferenceValue(const llvm::LoadInst *LI,
                         const llvm::DenseSet<const llvm::LoadInst *> &RefLoads) {
  if (LI->getType()->isPointerTy() &&
      LI->getType()->getPointerAddressSpace() == 1)
    return true;
  return RefLoads.count(LI) != 0;
}

// True for the nodes a GC write barrier stamped `yuhu.write_barrier = !{i32 rid}`
// with: the whole region of one barrier, not just its arithmetic -- the address
// bookkeeping that turns a reference field's address into its card-table entry
// (ptrtoint -> lshr card_shift -> gep off byte_map_base) or, for G1, into the
// region-crossing test and the remembered-set card index (ptrtoint -> xor -> lshr),
// plus the queue pushes, the volatile card reads, the tests and the branch that
// enters the region.  Like the narrowOop encode asm, this is bookkeeping *about* the
// object, not a use of it: nothing is handed to code outside the method, and the only
// value that reaches memory is a constant card age written to the card table, and the
// queue-full leaf call's argument is that card address, not the object.
// Without the stamp the walk's conservative default graded every reference
// putfield as "unrecognized use of the object" -> GlobalEscape (Serial / Parallel),
// or ArgEscape from the G1 runtime call, hiding the reference-field verdict it had
// just earned.  Emission side: stamp_barrier_region in yuhuBuilder.cpp.
//
// Stamping the region as a set rather than picking out its arithmetic is what makes
// it *deletable*: scalarReplace step 0 (see analyzeBarrierRegions) will not rewrite a
// candidate that has a reference store unless it holds every node of that store's
// barrier, and one untagged node inside the region would be a live GC bug instead of a
// lost optimization.  The program's own field store stays untagged, so a store of the
// object into foreign memory is still graded.
bool isBarrierInst(const llvm::User *U) {
  const auto *I = llvm::dyn_cast<const llvm::Instruction>(U);
  return I != nullptr && I->getMetadata("yuhu.write_barrier") != nullptr;
}

// What the classifier learned about frame slots a candidate was spilled into and
// *read back out of*.  Such a slot is a handoff: the object's fate is decided on
// the far side of the load, so the walk has to cross the hop and the transform
// has to give the reader something that still denotes the object.
struct SlotHandoff {
  // Reloads the walk joined (`Aliases` in classifyAllocation).  scalarReplace
  // forwards each one's uses to the stack object, which is both what the reader
  // needs and what makes the slot store unreadable -- letting step 6 nullify it,
  // keeping the alloca's address out of memory (so SROA can still promote it and
  // RS4GC cannot mistake the reloaded pointer for an oop).
  SmallVector<LoadInst *, 8> Reloads;
  // A reloaded slot that can also hold a value which is neither this anchor (nor a
  // derivation/alias of it) nor a null constant -- some other object reusing the
  // same physical slot, or a raw integer written there (the return slot's other
  // life as the PC slot).  The reload is then not attributable to this object, so
  // nothing may be forwarded through it.  Refuse the candidate.
  bool ForeignIncomer = false;
  // A reload flows into a phi / select that merges it with a value from outside
  // this object.  Forwarding would replace that other value with the stack object
  // on the merge's other incoming edge.  Refuse the candidate.
  bool ReloadMerge = false;
  // A reload is passed to a call.  Forwarding would hand the stack object's address
  // to code this pass cannot see inside: SROA must then keep the alloca alive, and
  // the callee's oop-typed argument becomes a GC-visible pointer to a stack slot --
  // the same reason isSROAPromotable rejects an anchor used by a call directly.
  bool ReloadCallArg = false;
  // An SSA phi / select merges this object (anchor / a derivation / a joined alias)
  // with a FOREIGN value -- not through a reload hop, but directly in the dataflow
  // (e.g. an interpreter local that holds the object on one edge and some other oop
  // on another).  The merged value may be this object on the object edge, so anything
  // downstream of the phi (a call argument, a foreign store, a return) can observe the
  // object: it must not be scalarized.  It also cannot be forwarded (step 1b would
  // replace the foreign edge's value with the stack object), so -- like ReloadMerge --
  // the candidate is refused.  Distinct from the pure-copy phi/select that the walk
  // joins into `Aliases` (every arm denotes the object), which is safe to forward.
  bool PhiForeignMerge = false;
  // Informational: at least one reload was followed (used by the trace output).
  bool FollowedReload = false;
  // Lock elision Phase A: the object's only demotion is a confined monitor --
  // its BasicObjectLock frame slot is reached solely by a tagged
  // monitorenter/monitorexit stub call, never by a real publish or a foreign
  // call.  The lock channel no longer forces ArgEscape, so the verdict is
  // NoEscape, but the object is still NOT scalar-replaced: scalarReplace is
  // gated off while this is set (erasing the lock is Phase B, folding it into
  // the clone is Phase C).
  bool LockedConfined = false;
  // Lock elision Phase C.3a: the ids of THIS object's confined lock regions (the
  // `!{i32 rid}` operand of each of its `yuhu.monitor.slot` stores, stamped together
  // with its monitorenter in acquire_lock).  A method may hold several independent
  // synchronized blocks over several distinct objects, and the frame reuses one
  // BasicObjectLock slot per live monitor depth, so the slot index cannot name which
  // region belongs to which anchor.  This list is the anchor's own region set: the
  // elision pass erases exactly the stub calls whose enter carries one of these ids
  // (and their slot-matched exits), instead of requiring the whole function to lock
  // only this one object.  Two regions of the SAME object (a re-entrant / sequential
  // double-lock) both appear here, which is what keeps the old single-object
  // multi-block behaviour intact.
  SmallVector<unsigned, 2> ConfinedLockRids;
  // Lock elision Phase C.3b Tier 2: the monitor NESTING DEPTH of each region in
  // ConfinedLockRids, read from operand 1 of the same `!yuhu.monitor.slot` tag (parallel
  // index: ConfinedLockDeps[i] is ConfinedLockRids[i]'s depth; 0 = outermost synchronized
  // block).  acquire_lock stamps it from num_monitors() before the ++, so it is the logical
  // position in the frame monitor stack a deopt bundle's num_monitors counts -- NOT the
  // BasicObjectLock slot (Yuhu reuses one slot for sequential blocks).  Handed to
  // elideLocksForAnchor so a nested region can tell its own depth from a sibling's without
  // reconstructing the monitor stack from the CFG.
  SmallVector<unsigned, 2> ConfinedLockDeps;
  // The anchor plus every reload the walk joined, i.e. the whole alias class of the
  // object, handed out after the walk for step 0's region attribution
  // (analyzeBarrierRegions): a barrier of a store through a *reloaded* reference to
  // this object is as much the candidate's as one reached through the anchor, and
  // attributing only through the anchor would leave such a region stamped but never
  // erased -- the alloca keeps a ptrtoint user and SROA will not promote it.
  DenseSet<const Value *> Denotations;
};

// Walk the anchor's use graph.  Returns NoEscape if the object stays fully
// confined, ArgEscape if it is only ever handed to a call, and GlobalEscape as
// soon as any leak is seen.  Reason names the first decisive escape.
//
// M3: also reports whether the object has any reference-typed own-field access
// via Out_HasRefField -- either a store INTO a field whose value is an oop (a full
// pointer or a tagged narrowOop), or a read OUT of a field that is materialised as
// an oop.  Out_HasRefFieldRead names the second one, which is the only signal for
// a field this method never writes.  The scalar-replacement transform consumes the
// flag to exclude objects whose fields can hold a live ptr addrspace(1) (the
// collector must still trace those references, and a scalar clone has no home for
// one, so stack-allocation is unsafe for them).  The header stores (mark word =
// i64, klass = i64 after narrow-klass encoding) do NOT trigger the flag because
// their value types are integers and nothing decodes them into an oop.
//
// M4.3: the anchor-home guard below needs the same metadata reader that step 8
// uses; defined further down next to its other callers.
static bool readIntMetadataOp(const llvm::Instruction *I, const char *Tag,
                              unsigned Op, jint &Out);

// -----------------------------------------------------------------------------
// M4: what a reference-field object still needs before it may be scalarized.
//
// Out_HasRefField says "this object can hold a live oop", which is why M3 refused it
// outright: the collector has to trace that field and a scalar clone has no home for one.
// Scalarizing such an object anyway turns the field into a *mirrored* value: it stops being
// heap memory the GC traces and becomes a value the deopt bundle has to carry.  The shapes
// below cannot be mirrored at all, and one cannot even be named, so the classifier records
// them and the driver refuses the candidate -- the only remaining protection while the rest
// of the mirroring (enumerating reference fields from the klass layout, materializing them
// in the bundle and claiming them as Location::narrowoop homes) is still ahead of us.
struct RefFieldFacts {
  // `h.f = h`: the object stores *itself* into one of its own fields.  The mirror of
  // that field would be the stack address of the clone -- an encoded narrowOop that no
  // collector may ever be shown and that nothing can rebuild once the frame is gone.
  // There is no cheaper answer than refusing: no integer mirror of a stack slot denotes
  // the object.
  bool SelfRefStore = false;
  // A reference field is read at an offset no reference store in this method writes.
  // Deleting the allocation also deletes do_new's body memset, so such a read yields
  // undef, and its consumer (a decode, a compare, a re-store through a barrier) turns
  // that undef into an arbitrary pointer -- the same hazard collectReferenceLoads was
  // added for, now on the mirroring side: the program would have read *null*, which
  // only the klass layout can tell us.
  bool ReadWithoutWrite = false;
  // A reference field access whose byte offset from the object is not a constant: an
  // array element (YuhuBuilder::CreateArrayAddress with a variable index) or a field
  // reached through a ptr<->int hop.  A mirror is identified by its offset, so an
  // access without one cannot be accounted for at all.
  bool OffsetUnresolved = false;
  // Offsets of the reference fields this method writes / reads, for the
  // read-without-write rule.  Flow insensitivity is deliberate: "some store in this
  // method writes this field" is the cheap half of the question, and which *statepoint*
  // sees which write is per-site bookkeeping that belongs with the mirroring itself.
  DenseSet<int64_t> WrittenRefOffsets;
  DenseSet<int64_t> ReadRefOffsets;
};

// Follow `Addr` back through GEP / bitcast / addrspacecast hops, accumulating the
// constant byte offset, and report the value it is rooted at.  Returns false when a
// step has a variable index -- an array element -- which is exactly the case where the
// field being touched cannot be named.  Same walk as asFrameSlot, without its
// requirement that the root be a stack alloca: here the root is the object itself or
// one of its alias-class reloads, which the caller has already established with
// derivesFrom.
static bool objectFieldOffset(const Value *Addr, const llvm::DataLayout &DL,
                              const Value *&Root, int64_t &Off) {
  const Value *Cur = Addr;
  Off = 0;
  while (true) {
    if (const auto *G = dyn_cast<GetElementPtrInst>(Cur)) {
      APInt Idx(DL.getPointerSizeInBits(/*AddrSpace=*/0), 0, /*isSigned=*/true);
      if (!G->accumulateConstantOffset(DL, Idx))
        return false;
      Off += Idx.getSExtValue();
      Cur = G->getPointerOperand();
    } else if (const auto *BC = dyn_cast<BitCastInst>(Cur))
      Cur = BC->getOperand(0);
    else if (const auto *ASC = dyn_cast<AddrSpaceCastInst>(Cur))
      Cur = ASC->getOperand(0);
    else
      break;
  }
  Root = Cur;
  return true;
}

// -----------------------------------------------------------------------------
// M4 step 0: the write-barrier regions of one candidate.
//
// Scalar replacement moves a candidate's field stores onto stack memory, but every
// reference store also grew a barrier around itself
// (yuhuBuilder.cpp: CreateCardTablePostBarrier / CreateG1PreBarrier /
// CreateG1PostBarrier), and the first node of each of those regions is a `ptrtoint` of
// the field address.  Left in place, that ptrtoint survives the anchor -> alloca
// rewrite as a *user of the alloca*, SROA refuses to promote an alloca whose address
// escapes into an integer, and the transform degenerates into "keep the spill slot" --
// so the region must be deleted, not merely exempted the way isBarrierInst exempts it
// for the verdict.
//
// The builder stamps a region with a module-unique id (`yuhu.write_barrier = !{i32
// rid}`), which gives the pass two things it cannot get any other way: an exact node
// set, and the knowledge of *which* barrier a node belongs to -- a method with two
// reference stores has two regions and only the candidate's own may go.  Ownership is
// attributed structurally (some operand of some node reaches the anchor through address
// arithmetic) instead of naming an owner value in the metadata, because RAUW does not
// rewrite metadata: an operand holding the anchor would dangle the moment step 1
// replaces it, and destroying a value that metadata still references asserts.
//
// Cutting a region out is only safe if the pass really holds every node of it, so
// analyzeBarrierRegions checks the shape it is about to remove and refuses the
// candidate -- before scalarReplace touches anything -- when it does not recognize it:
// closure (no node's result may be used outside the region), one join block, entry only
// through the barrier's own branch, and no phi / invoke / landing pad tangled with it.
// The checks cost nothing on the shapes the builder emits, and each one turns a
// hypothetical silent corruption (a dangling operand, a lost remembered-set card, a
// collapsed live edge) into a compile-time "not scalarized" line instead.
struct BarrierRegion {
  unsigned Id = 0;
  // Every node the builder stamped with this id, in instruction order.
  SmallVector<llvm::Instruction *, 32> Nodes;
  // Blocks consisting solely of region nodes: the barrier's own basic blocks
  // (satb_log ... / g1pb_ ...), removed whole.
  SmallVector<llvm::BasicBlock *, 8> Body;
  // Nodes that live in somebody else's block -- the caller's block grew the card
  // address arithmetic before branching out, and for a straight-line card-table
  // barrier it holds the whole region.  Erased in place.
  SmallVector<llvm::Instruction *, 16> LiveNodes;
  // The single block the region flows back into: the emitter's join, which is also
  // where the caller keeps emitting (and where the program's field store lives, for
  // the G1 pair).  NULL when the region owns no block.
  llvm::BasicBlock *Exit = nullptr;
};

struct BarrierPlan {
  SmallVector<BarrierRegion, 2> Regions;  // claimed *and* understood
  unsigned Total = 0;    // distinct regions in the function (diagnostics)
  unsigned Claimed = 0;  // regions attributed to this candidate
  bool Understood = true;  // false => the candidate must not be scalarized
  const char *Why = "n/a";
};

// Read-only: group the tagged nodes, keep this anchor's regions, prove each one.  A
// refusal leaves the candidate unscaled -- nothing has been mutated, so bailing here is
// free.
static void analyzeBarrierRegions(const llvm::Function &F, const Value *Anchor,
                                 const DenseSet<const Value *> &Denotations,
                                 BarrierPlan &Plan) {
  // 1. group by region id.  A tagged node whose id cannot be read is a region stamped
  //    by an older builder: it cannot be attributed, so nothing may be erased.
  SmallVector<BarrierRegion, 4> All;
  DenseMap<unsigned, unsigned> Slot;
  for (const llvm::BasicBlock &BB : F) {
    for (const llvm::Instruction &I : BB) {
      if (!I.getMetadata("yuhu.write_barrier"))
        continue;
      jint Rid = 0;
      if (!readIntMetadataOp(&I, "yuhu.write_barrier", 0, Rid) || Rid < 0) {
        Plan.Understood = false;
        Plan.Why = "write barrier tag carries no region id";
        return;
      }
      const unsigned Id = (unsigned)Rid;
      auto It = Slot.find(Id);
      unsigned Idx;
      if (It == Slot.end()) {
        Idx = (unsigned)All.size();
        Slot.insert(std::make_pair(Id, Idx));
        All.push_back(BarrierRegion());
        All.back().Id = Id;
      } else {
        Idx = It->second;
      }
      All[Idx].Nodes.push_back(const_cast<llvm::Instruction *>(&I));
    }
  }
  Plan.Total = (unsigned)All.size();

  for (BarrierRegion &R : All) {
    // 2. attribution: is this the barrier of a store *through* the candidate?  The
    //    relation is the classifier's own (derivesFrom over the anchor's alias class),
    //    so a barrier is claimed exactly when the store it guards would have been
    //    graded IntoObject -- which is the invariant step 0 needs: a NoEscape candidate
    //    has no reference store of itself into foreign memory (that shape is
    //    "stored as a value into foreign memory" -> GlobalEscape and never reaches step
    //    0), so every region that touches this anchor guards this anchor's own field.
    bool Mine = false;
    for (llvm::Instruction *I : R.Nodes) {
      // The anchor carries `yuhu.new`; if it also carried a barrier tag, the region would
      // contain the very instruction the rest of the transform is built around, and
      // deleting it would take the candidate's allocation with it.  Cannot happen with the
      // builder's stamps (do_new's phi is not barrier code), but the erasure is freeing
      // these nodes, so check rather than argue.
      if (I == Anchor) {
        Plan.Understood = false;
        Plan.Why = "allocation anchor itself carries a write barrier tag";
        return;
      }
      for (const llvm::Use &U : I->operands()) {
        if (derivesFrom(Anchor, U.get(), &Denotations)) {
          Mine = true;
          break;
        }
      }
      if (Mine)
        break;
    }
    if (!Mine)
      continue;
    ++Plan.Claimed;

    llvm::SmallPtrSet<llvm::Instruction *, 32> NodeSet(R.Nodes.begin(), R.Nodes.end());

    // 3. split the region into its own blocks and the nodes it grew in program code.
    //    NB: escape analysis now runs BEFORE InstCombine/SimplifyCFG (see
    //    YuhuIRTransformer::runGCPasses), so the `yuhu.write_barrier` region stamps are
    //    still attached exactly as the barrier builder emitted them.  An earlier revision
    //    of this pass carried an "adopt untagged region nodes" fixpoint here to work around
    //    InstCombine folding those stamps away when it ran first; that workaround is no
    //    longer needed and has been removed -- if a region ever shows up untagged again,
    //    the ordering assumption broke, not the analysis.
    llvm::SmallPtrSet<llvm::BasicBlock *, 8> BlockSet;
    for (llvm::Instruction *I : R.Nodes)
      BlockSet.insert(I->getParent());
    for (llvm::BasicBlock *B : BlockSet) {
      bool Own = true;
      for (llvm::Instruction &I : *B) {
        if (!NodeSet.count(&I)) {
          Own = false;
          break;
        }
      }
      if (Own)
        R.Body.push_back(B);
    }
    llvm::SmallPtrSet<llvm::BasicBlock *, 8> BodySet(R.Body.begin(), R.Body.end());
    for (llvm::Instruction *I : R.Nodes)
      if (!BodySet.count(I->getParent()))
        R.LiveNodes.push_back(I);

    // 4. closure: nothing outside the region uses what the barrier computed.  A barrier
    //    yields no value the program reads -- its results feed its own card address,
    //    its own tests and its own branch -- so this holds for everything the builder
    //    emits.  A violation means some pass folded a barrier value into program code,
    //    and erasing the region would leave a dangling operand.
    for (llvm::Instruction *I : R.Nodes) {
      for (llvm::User *U : I->users()) {
        const auto *UI = llvm::dyn_cast<llvm::Instruction>(U);
        if (UI != nullptr && NodeSet.count(const_cast<llvm::Instruction *>(UI)))
          continue;
        Plan.Understood = false;
        Plan.Why = "a write barrier value is used outside the barrier";
        return;
      }
    }
    // 5. the rewrite below moves control from the barrier's branch straight to the
    //    join, which cannot express an exception edge or a value merged in program code.
    for (llvm::Instruction *I : R.Nodes) {
      if (llvm::isa<llvm::InvokeInst>(I) || llvm::isa<llvm::LandingPadInst>(I) ||
          llvm::isa<llvm::ResumeInst>(I)) {
        Plan.Understood = false;
        Plan.Why = "write barrier region holds an exception path";
        return;
      }
      if (llvm::isa<llvm::PHINode>(I) && !BodySet.count(I->getParent())) {
        Plan.Understood = false;
        Plan.Why = "write barrier phi lives in program code";
        return;
      }
    }
    // 6. one join, entered only by the barrier's own branch.
    for (llvm::BasicBlock *B : R.Body) {
      for (llvm::BasicBlock *S : llvm::successors(B)) {
        if (BodySet.count(S))
          continue;
        if (R.Exit == nullptr)
          R.Exit = S;
        else if (R.Exit != S) {
          Plan.Understood = false;
          Plan.Why = "write barrier region has more than one exit";
          return;
        }
      }
      for (const llvm::BasicBlock *P : llvm::predecessors(B)) {
        if (BodySet.count(const_cast<llvm::BasicBlock *>(P)))
          continue;
        if (!NodeSet.count(const_cast<llvm::Instruction *>(P->getTerminator()))) {
          Plan.Understood = false;
          Plan.Why = "program code branches into a write barrier region";
          return;
        }
      }
    }
    if (!R.Body.empty() && R.Exit == nullptr) {
      Plan.Understood = false;
      Plan.Why = "write barrier region has no exit";
      return;
    }
    // A stamped branch in program code must actually enter the region and come back to
    // the join it exits at: jumping to the join in its place would otherwise skip the
    // branch's other successor, and that successor is only ignorable if it *is* the join.
    for (llvm::Instruction *I : R.LiveNodes) {
      if (I->getParent()->getTerminator() != I)
        continue;
      bool Enters = false;
      for (llvm::BasicBlock *S : llvm::successors(I->getParent())) {
        if (BodySet.count(S)) {
          Enters = true;
          continue;
        }
        if (S != R.Exit) {
          Plan.Understood = false;
          Plan.Why = "write barrier branch does not return to its join";
          return;
        }
      }
      if (!Enters || R.Exit == nullptr) {
        Plan.Understood = false;
        Plan.Why = "write barrier branch does not enter its region";
        return;
      }
    }
    Plan.Regions.push_back(R);
  }
}

// Remove the claimed regions.  The order is what makes it legal:
//   1. hand the caller's block an edge straight to the join and drop the barrier's own
//      branch.  The new branch is inserted before the old one is deleted, so the join
//      never loses its last reference; the region blocks are now unreachable but still
//      in the function, which is what step 2 needs.
//   2. delete the region's blocks with DeleteDeadBlocks, whose precondition -- no
//      predecessor outside the deleted set -- step 1 just established.  It detaches
//      each block first, which is also what removes the region's entries from the join's
//      phi nodes.
//   3. erase the arithmetic the barrier grew in live blocks.  Its users were region
//      nodes, all gone now, so the worklist drains in use order; whatever is left would
//      be a node still referenced from dead-but-not-yet-collected code, and is dropped
//      with its references instead (the trailing ADCE / SimplifyCFG group of the
//      YuhuScalarReplacement pipeline removes such blocks the same way step 3 of this
//      transform already relies on for retry / heap_alloc).
// No node pointer from a region block is used after step 2, and no live-block node is
// ever freed by it, so nothing here can read freed memory.
static void eraseBarrierRegions(const BarrierPlan &Plan) {
  for (const BarrierRegion &R : Plan.Regions) {
    llvm::SmallPtrSet<llvm::Instruction *, 4> Replaced;
    for (llvm::Instruction *I : R.LiveNodes) {
      if (I->getParent()->getTerminator() != I)
        continue;
      llvm::ReplaceInstWithInst(I, llvm::BranchInst::Create(R.Exit));
      Replaced.insert(I);
    }
    if (!R.Body.empty())
      llvm::DeleteDeadBlocks(R.Body, /*DTU=*/nullptr, /*KeepOneInputPHIs=*/true);

    llvm::SmallVector<llvm::Instruction *, 16> Rest;
    for (llvm::Instruction *I : R.LiveNodes)
      if (!Replaced.count(I))
        Rest.push_back(I);
    bool Progress = true;
    while (Progress && !Rest.empty()) {
      Progress = false;
      for (size_t i = Rest.size(); i-- > 0;) {
        llvm::Instruction *I = Rest[i];
        if (!I->use_empty())
          continue;
        I->eraseFromParent();
        Rest.erase(Rest.begin() + (long)i);
        Progress = true;
      }
    }
    for (llvm::Instruction *I : Rest) {
      I->dropAllReferences();
      I->eraseFromParent();
    }
  }
}

// Option #2 gate: Yuhu registers its non-publishing runtime helpers as
// CallSiteType::leaf_call (verify_oop_wrapper, Math / klass subtype checks,
// the write-barrier leaf call) and the frame-teardown path as unwind_call.
// Neither makes the object observable outside this frame -- a leaf helper only
// reads the oop (verify / class check / card-mark) and an unwind_call runs while
// the frame is being discarded -- so handing the anchor to one is not an escape.
// If a future leaf call DOES store the oop somewhere reachable, it must be
// registered as vm_call instead, which keeps the conservative ArgEscape path
// below.  The class is decided authoritatively exactly like couldDeoptHoldingMonitor:
// read the "statepoint-id" function-index attribute and look the site up in the
// recorder.  A call with no statepoint-id is NOT treated as safe here (those keep
// the existing branches -- narrow_oop_encode / init_confined have their own).
static bool isNonEscapingCallSite(const CallBase *CB) {
  if (!CB->getAttributes().hasFnAttr("statepoint-id"))
    return false;
  StringRef SID = CB->getAttributes()
                      .getAttributeAtIndex(AttributeList::FunctionIndex,
                                           "statepoint-id")
                      .getValueAsString();
  long long V = 0;
  if (SID.getAsInteger(10, V))
    return false;
  CallSiteType CST = YuhuDebugInformationRecorder::get()
      ->get_call_site_type_by_statepoint_id(static_cast<uint64_t>(V));
  return CST == CallSiteType::leaf_call || CST == CallSiteType::unwind_call;
}

// Commit-gate backstop.  A scalar-replaced object whose BASE pointer is still a live
// argument of a call that scalarReplace does NOT erase cannot be promoted by SROA:
// the addrspace(1) alloca survives into RS4GC, whose findBaseDefiningValue has no
// AllocaInst case (assert).  classifyAllocation now follows a pure-copy phi/select
// alias, so such an anchor is normally graded ArgEscape and never reaches the commit
// gate; this is a fixpoint re-derivation kept as defence in depth -- unlike the
// classifier's single forward pass it is immune to worklist-order sensitivity to
// nested phi chains.  It only tracks the object BASE (identity casts, pure-copy
// phi/select): field addresses, ptr-to-int casts and write-barrier nodes are NOT
// followed, because SROA promotes an alloca whose individual fields are addressed, and
// the transform rewrites those field stores and erases the barrier regions, so a call
// fed by a field address does not keep the base alive.  It also skips the calls the
// transform removes outright: alloc fast/slow path, a non-escaping leaf/unwind helper,
// the object's own memset / memcpy / memmove, and the narrowOop-encode / init_confined
// delegating calls.
static bool anchorReachesSurvivingCall(const Value *Anchor) {
  // Phase 1: fixpoint the values that ARE the object base pointer.  A bitcast /
  // addrspacecast of a base value stays the base; a phi / select does too when every
  // arm is the base (or null).  Anything else breaks the base-identity chain.
  DenseSet<const Value *> Obj;
  Obj.insert(Anchor);
  SmallVector<const User *, 32> Work;
  for (const User *U : Anchor->users())
    Work.push_back(U);
  while (!Work.empty()) {
    const User *U = Work.pop_back_val();
    if (isa<CallBase>(U))
      continue;  // terminal; graded in phase 2
    bool Denotes = false;
    if (isa<BitCastInst>(U) || isa<AddrSpaceCastInst>(U)) {
      // A pointer-preserving cast reached here is a user of a base value, so its sole
      // operand is that base -- the result is still the base pointer.
      Denotes = true;
    } else if (const auto *PN = dyn_cast<PHINode>(U)) {
      Denotes = true;
      for (const Value *In : PN->incoming_values())
        if (!Obj.count(In) && !isa<ConstantPointerNull>(In)) {
          Denotes = false;
          break;
        }
    } else if (const auto *SEL = dyn_cast<SelectInst>(U)) {
      Denotes =
          (Obj.count(SEL->getTrueValue()) || isa<ConstantPointerNull>(SEL->getTrueValue())) &&
          (Obj.count(SEL->getFalseValue()) || isa<ConstantPointerNull>(SEL->getFalseValue()));
    }
    // GEP field addresses, ptr/int casts, stores, loads and barrier nodes fall through:
    // they do not denote the object base and are not descended.
    if (!Denotes)
      continue;
    if (Obj.insert(U).second)
      for (const User *UU : U->users())
        Work.push_back(UU);  // grew: re-scan this node's consumers
  }
  // Phase 2: a surviving call takes an object-denoting value as an argument.
  for (const Value *V : Obj)
    for (const User *U : V->users()) {
      const auto *CB = dyn_cast<CallBase>(U);
      if (!CB)
        continue;
      if (isNonEscapingCallSite(CB))
        continue;
      if (CB->getMetadata("yuhu.alloc_fastpath") || CB->getMetadata("yuhu.alloc_slowpath") ||
          CB->getMetadata("yuhu.narrow_oop_encode"))
        continue;
      if (const Function *Callee = CB->getCalledFunction()) {
        StringRef N = Callee->getName();
        if (N.starts_with("llvm.memset") || N.starts_with("llvm.memcpy") ||
            N.starts_with("llvm.memmove"))
          continue;
      }
      if (CB->getMetadata("yuhu.init_confined") && CB->arg_size() > 1 &&
          CB->getArgOperand(1) == V)
        continue;  // receiver of a trivially-delegating initializer, not a leak
      return true;
    }
  return false;
}

// Does V definitely denote the anchor object?  Covers the plain cases (V is the
// anchor, an alias already registered in Aliases, or a value derivesFrom reaches
// through bitcast / GEP / inttoptr / narrow_oop_encode), and additionally walks
// NESTED phi / select chains that the single-pass escape walk cannot yet have in
// Aliases when an outer phi is visited.  Interpreter locals merge every bci and
// exception-handler join, so the outer phi of a nested-sync region can be reached
// before its inner loop-carried pure-copy chain has been entered into Aliases;
// without this on-demand resolver the classifier's `Aliases.count(In) ||
// derivesFrom(...)` test flags the inner phi as foreign and misgrades the
// candidate as GlobalEscape.  ConstantPointerNull is NOT a denotation here --
// null arms stay neutral so the caller still distinguishes them from foreign
// arms, matching the pre-existing rule.  Back-edge visits return true (greatest
// fixed point): a loop carrying only anchor / pure-copy aliases resolves as
// alias, while a loop whose other arm is a genuinely foreign oop still fails
// the forward walk because that arm is not an anchor denotation.  Denoting
// memoises resolved positives; InProgress guards cycles.
bool isAnchorDenotation(const Value *Anchor,
                        const DenseSet<const Value *> &Aliases,
                        DenseSet<const Value *> &Denoting,
                        DenseSet<const Value *> &InProgress,
                        const Value *V) {
  if (V == Anchor || Aliases.count(V) || derivesFrom(Anchor, V, &Aliases))
    return true;
  if (Denoting.count(V))
    return true;
  if (InProgress.count(V))
    return true; // back edge: optimistic; a foreign arm elsewhere fails the caller
  if (const auto *PN = dyn_cast<PHINode>(V)) {
    InProgress.insert(V);
    bool All = true;
    for (const Value *In : PN->incoming_values())
      if (!isAnchorDenotation(Anchor, Aliases, Denoting, InProgress, In)) {
        All = false;
        break;
      }
    InProgress.erase(V);
    if (All) {
      Denoting.insert(V);
      return true;
    }
    return false;
  }
  if (const auto *SEL = dyn_cast<SelectInst>(V)) {
    InProgress.insert(V);
    bool All = isAnchorDenotation(Anchor, Aliases, Denoting, InProgress,
                                  SEL->getTrueValue()) &&
               isAnchorDenotation(Anchor, Aliases, Denoting, InProgress,
                                  SEL->getFalseValue());
    InProgress.erase(V);
    if (All) {
      Denoting.insert(V);
      return true;
    }
    return false;
  }
  return false;
}

// "This SSA value denotes the candidate object" -- ONE definition, shared by every site that
// has to agree with what classifyAllocation attributed to the anchor.  It is the classifier's
// own test: the anchor, anything derivesFrom sees through (address arithmetic, the narrowOop
// encode chain), or anything the walk joined into the alias set -- a pure-copy phi/select over
// an interpreter local (every arm denotes the object, null arms included, see the phi branch
// below) and the reload of a followed frame-slot hop.
//
// Four downstream sites re-derived the fact from SSA IDENTITY alone and so saw a strictly
// smaller set than the classifier acted on:
//   * eraseMonitorSlotStores (lock elision Phase C): `synchronized (localVar)` stores the
//     local's phi into the BasicObjectLock slot, so the erase matched nothing, the elision
//     still erased the stub calls and un-deferred the candidate, step 5 renamed the phi to the
//     alloca, and step 6 asserted on the leftover store ("scalar-replaced object spilled to an
//     unregistered frame slot");
//   * scalarReplace step 1's home-registration scan: such a home never reached
//     attach_scalar_object, so its statepoint's DeoptBundle described a slot step 6 nullifies
//     without a scalar object to rebuild it from;
//   * scalarReplace step 1.5's leaf-call erasure: a +VerifyOops verify_oop_wrapper call passes
//     the local's phi (and, at a decode site, a ptrtoint of it as the holder), so the call
//     survived, was renamed onto the alloca by step 5, and that surviving call user is what
//     isAllocaPromotable refuses -- SROA left the object in memory and RS4GC's
//     findBaseDefiningValue, which has no AllocaInst case, asserted;
//   * the driver's lockeeRegisteredAt: the Phase C.2/C.3b gate could not see those homes, so
//     the same shape silently fell back to the B.2 heap path.
// Keeping one predicate makes attribution and rewrite agree by construction.  A frame-slot
// store with NO channel tag is still refused (step 6's assert), and a merge with a genuinely
// foreign value is still GlobalEscape (PhiForeignMerge), so nothing is gained here that the
// classifier did not already claim.
bool valueDenotesObject(const Value *V, const Value *Anchor,
                        const DenseSet<const Value *> &Aliases) {
  return V == Anchor || derivesFrom(Anchor, V, &Aliases) || Aliases.count(V);
}

// Reloads the walk joined are handed to the transform in SlotHandoff, whichever
// channel wrote the slot: a deopt/GC home (`yuhu.slot.oop`, stamped by
// YuhuDecacher::process_stack_slot / process_local_slot and read back by
// YuhuCacher::read_value_from_frame after the call), the per-scope return slot
// (`yuhu.return.slot`), or the untagged oop_tmp pair.  A home's reload needs the
// same forwarding as any other reader -- and it does not conflict with the home
// being nullified below, because null is a legal value for the OopMap claim and
// the recorder rebuilds a scalar home from its mirrors, which is already the
// contract for a home nobody re-reads.
//
// Every frame-slot store must belong to a named channel, and its tag says what may
// be done with it: `yuhu.slot.oop` is a registered home (forward any reload, then
// nullify); `yuhu.return.slot` and `yuhu.inlinee.arg.slot` (a Path B inlinee's
// parameter binding, YuhuInlineEntryCacher::process_local_slot) are handoffs that
// make no claim on the recorder (forward any reload, then nullify);
// `yuhu.monitor.slot` (YuhuTopLevelBlock::acquire_lock's BasicObjectLock) is
// neither -- its reader is the runtime, so the object behind it is kept as a spill
// for the runtime-call post-pass and never rewritten.  A frame-slot store with no
// tag at all stays refused, so a newly-added writer trips a compile-time reason
// instead of silently shipping a null.
//
// M4: Out_Facts records what the reference-field gate cannot mirror (a self-referential
// store, a read of a field no store in this method writes, an access whose offset is not a
// constant).  They are computed for every candidate and decide, together with the barrier
// regions of step 0, whether a reference-field object is scalarized at all.  None of them
// can add a refusal to an object that does not already have Out_HasRefField -- so the verdict
// and the trace text of a primitive-only object are exactly what they were before.
YuhuEscapeState classifyAllocation(const Value *Anchor, const llvm::DataLayout &DL,
                                   const Function *F, const char *&Reason,
                                   bool &Out_HasRefField, bool &Out_HasRefFieldRead,
                                   bool &Out_HasVolatileField,
                                   SmallVector<const StoreInst*, 32> &Slot_Oops,
                                   const SlotIndex &Slots,
                                   const DenseSet<const llvm::LoadInst *> &RefLoads,
                                   SlotHandoff &Out_Handoff,
                                   RefFieldFacts &Out_Facts) {
  Out_HasRefField = false;
  Out_HasRefFieldRead = false;
  Out_HasVolatileField = false;
  SmallVector<const User *, 32> Work;
  for (const User *U : Anchor->users())
    Work.push_back(U);

  DenseSet<const Value *> Visited;
  // Frame slots the object (or a derivation of it) was spilled into, keyed by
  // alloca base + constant byte offset.  The decacher stamps its deopt/GC homes
  // with `yuhu.slot.oop`; a slot store without that tag used to be refused, because
  // the walk cannot see a load rooted at the frame alloca (it is not a user of the
  // anchor) and would have to trust that nobody reads the slot back.  The
  // function-wide slot index removes that guesswork: a slot with a reload is
  // followed through the reload, a slot with neither a reload nor a home tag is
  // still refused, and the post-pass below catches a runtime call that reads the
  // oop out of the frame.
  SmallDenseMap<const Value *, SmallDenseSet<int64_t, 4>, 4> SpilledSlots;
  // Values that denote this object without being the anchor: the anchor itself
  // plus every reload this walk crossed.  A spill -> reload -> spill chain (an
  // inlinee return slot handing the result to a caller local that is then spilled
  // again) is only visible end-to-end if the reloaded pointer still counts as the
  // object at the next store; scalarReplace forwards exactly this set.
  DenseSet<const Value *> Aliases;
  Aliases.insert(Anchor);
  // Per-candidate state for isAnchorDenotation.  Denoting memoises phi/select
  // values proven to be pure-copy chains of the anchor so the resolver never
  // re-walks the same subgraph; InProgress guards cycles on loop-carried phis
  // (a back edge returns true; a truly foreign arm still fails the forward
  // walk).  Both live for the whole classifyAllocation call.
  DenseSet<const Value *> Denoting;
  DenseSet<const Value *> InProgress;
  bool SawCallArg = false;

  while (!Work.empty()) {
    const User *U = Work.pop_back_val();
    if (YuhuTraceEscapeAnalysis) {
        errs() << "classifyAllocation U -> ";
        U->print(errs());
        errs() << "\n";
    }
    if (!Visited.insert(U).second)
      continue;

    // Transparent address arithmetic and same-method containers: the object has
    // not escaped yet, but we must keep following where the derived value goes.
    // A write barrier's card/region arithmetic is transparent for the same reason
    // (isBarrierInst); its own stores, loads and calls are still graded below.
    //
    // A phi / select is special among the containers: it can be a second NAME for
    // the object that a downstream consumer reaches instead of the anchor.  When
    // every incoming (select) arm is the object -- the anchor, an already-registered
    // alias, a value derivesFrom sees through, or null -- the merged pointer always
    // denotes our object, so register the container in Aliases.  Without that, the
    // call/store/return branches below never recognise the object flowing through the
    // container (an interpreter-stack slot phi that re-exports %object to a runtime
    // call, say) and the anchor is misgraded NoEscape; the resulting headerless stack
    // alloca is then still a live call argument, SROA cannot fold it away, and it
    // reaches RS4GC, whose findBaseDefiningValue has no AllocaInst case (assert).
    // A merge that also carries a foreign value does NOT necessarily denote our
    // object, so it cannot be joined into Aliases (forwarding would replace the foreign
    // edge with the stack object).  But on the object edge the phi *can* be our object,
    // so everything downstream may observe it -- this is a may-escape, and the candidate
    // is refused via Handoff.PhiForeignMerge rather than aliased.
    if (const auto *PN = dyn_cast<PHINode>(U)) {
      bool HasObject = false, HasForeign = false;
      for (const Value *In : PN->incoming_values()) {
        // Recursive: a phi whose incoming chain is only more pure-copy phis
        // still denotes the object even when the walk has not yet registered
        // those inner phis in Aliases.  See isAnchorDenotation.
        if (isAnchorDenotation(Anchor, Aliases, Denoting, InProgress, In))
          HasObject = true;
        else if (!isa<ConstantPointerNull>(In))
          HasForeign = true;
      }
      if (HasObject && !HasForeign)
        Aliases.insert(PN);  // pure-copy merge: a second name for the object, safe to forward
      else if (HasObject && HasForeign)
        Out_Handoff.PhiForeignMerge = true;  // object may flow on past a foreign merge
      for (const User *UU : PN->users())
        Work.push_back(UU);
      continue;
    }
    if (const auto *SEL = dyn_cast<SelectInst>(U)) {
      bool HasObject = false, HasForeign = false;
      for (const Value *Arm : {SEL->getTrueValue(), SEL->getFalseValue()}) {
        if (isAnchorDenotation(Anchor, Aliases, Denoting, InProgress, Arm))
          HasObject = true;
        else if (!isa<ConstantPointerNull>(Arm))
          HasForeign = true;
      }
      if (HasObject && !HasForeign)
        Aliases.insert(SEL);  // pure-copy select: still the object on both arms
      else if (HasObject && HasForeign)
        Out_Handoff.PhiForeignMerge = true;  // object may flow on past a foreign merge
      for (const User *UU : SEL->users())
        Work.push_back(UU);
      continue;
    }
    if (isa<BitCastInst>(U) || isa<AddrSpaceCastInst>(U) ||
        isa<GetElementPtrInst>(U) || isa<PtrToIntInst>(U) ||
        isa<IntToPtrInst>(U) || isa<TruncInst>(U) || isBarrierInst(U)) {
      for (const User *UU : U->users())
        Work.push_back(UU);
      continue;
    }

    // Comparison (null check) consumes the object without leaking it.
    if (isa<ICmpInst>(U))
      continue;
    if (const auto *LI = dyn_cast<LoadInst>(U)) {
      // A field load is inert: reading through the object exposes nothing.
      // BUT a load from a slot we recorded as holding the object re-creates
      // the alias class -- follow where the reloaded pointer goes.
      const Value *SlotBase;
      int64_t SlotOff;
      if (asFrameSlot(LI->getPointerOperand(), DL, SlotBase, SlotOff)) {
        auto It = SpilledSlots.find(SlotBase);
        if (It != SpilledSlots.end() && It->second.count(SlotOff)) {
          for (const User *UU : U->users())
            Work.push_back(UU);
          continue;
        }
      }
      // Reading *out of* the object leaks nothing either, but it is not free for
      // the gates: a reference-typed field read proves the object can hold a live
      // oop, and a scalar clone has nowhere to keep one that the collector would
      // find.  Grading only the store side (yuhu.narrow_oop_store) hides exactly
      // the shapes where this method writes nothing: a field left at its freshly-
      // allocated null, or one filled by a hop this walk cannot attribute.  Such a
      // read is worse than a lost optimization once the allocation is deleted -- the
      // body memset goes with it and the field load yields undef, which the decode
      // turns into an arbitrary pointer.  The candidate is refused instead, which is
      // the cheap half of what C2 gets from resolving an unknown field value to
      // zerocon (opto/macro.cpp); Out_HasRefFieldRead marks this rule in the trace so
      // a lost scalarization can be told apart from a store-detected reference
      // field.  A volatile own field read is graded the same way the store branch
      // grades a volatile write: YuhuBlock::do_field_access lowers a Java volatile
      // getfield through YuhuBuilder::CreateAtomicLoad, whose isVolatile default
      // makes LoadInst::isVolatile() true, and SROA refuses to promote an alloca
      // with volatile traffic, so the clone would survive into RS4GC, which has no
      // AllocaInst case.
      if (derivesFrom(Anchor, LI->getPointerOperand(), &Aliases)) {
        if (LI->isVolatile())
          Out_HasVolatileField = true;
        if (loadsReferenceValue(LI, RefLoads)) {
          Out_HasRefField = true;
          Out_HasRefFieldRead = true;
          // Which field?  The mirror is keyed on the offset, so a read the walk cannot
          // place (an array element, a hop through an integer) is one it cannot account
          // for either -- recorded as such rather than guessed at.
          const Value *FldRoot = nullptr;
          int64_t FldOff = 0;
          if (!objectFieldOffset(LI->getPointerOperand(), DL, FldRoot, FldOff))
            Out_Facts.OffsetUnresolved = true;
          else
            Out_Facts.ReadRefOffsets.insert(FldOff);
        }
      }
      continue;
    }

    if (const auto *SI = dyn_cast<StoreInst>(U)) {
        if (SI->getMetadata("yuhu.slot.oop"))
            Slot_Oops.push_back(SI);
      const Value *Addr = SI->getPointerOperand();
      const Value *Val = SI->getValueOperand();
      bool IntoObject = derivesFrom(Anchor, Addr, &Aliases);
      bool ValIsObject = valueDenotesObject(Val, Anchor, Aliases);
      if (ValIsObject && !IntoObject) {
        const Value *SlotBase;
        int64_t SlotOff;
        if (asFrameSlot(Addr, DL, SlotBase, SlotOff)) {
          SpilledSlots[SlotBase].insert(SlotOff);
          if (SI->getMetadata("yuhu.monitor.slot")) {
            // YuhuTopLevelBlock::acquire_lock's BasicObjectLock slot.  Its readers
            // are outside the IR -- the runtime stub dereferences lock->obj() and
            // the recorder describes this location as a monitor oop -- so it is
            // neither a forwardable handoff nor a home the recorder can rebuild:
            // keep the recorded spill and let the runtime-call post-pass below
            // grade the candidate.  Lock elision Phase A: the post-pass now
            // recognizes the tagged monitorenter/monitorexit stub, so a lock-only
            // channel records Handoff.LockedConfined and falls through to NoEscape
            // (the object stays on the heap -- scalarReplace is gated off) rather
            // than the ArgEscape it forced before.  If the slot also carries an IR
            // reload, forwarding would have to rewrite a location the runtime still
            // needs filled, so refuse rather than guess.
            auto Mit = Slots.find(std::make_pair(SlotBase, SlotOff));
            if (Mit != Slots.end() && !Mit->second.Loads.empty()) {
              Reason = "object held by a frame monitor slot";
              return YuhuEscapeState::GlobalEscape;
            }
            // Lock elision Phase C.3a: remember which lock region this store opened
            // (the `!{i32 rid}` stamped on it together with its monitorenter in
            // acquire_lock).  This is the anchor's own region set, handed to
            // elideLocksForAnchor so it can select exactly this object's stub calls
            // when a second object is locked elsewhere in the method.  A store with no
            // rid operand (built before the tag carried an id) simply contributes
            // nothing, and the elision pass declines to touch an unnamed region.
            {
              jint LockRid = 0;
              if (readIntMetadataOp(SI, "yuhu.monitor.slot", 0, LockRid) && LockRid >= 0) {
                Out_Handoff.ConfinedLockRids.push_back((unsigned)LockRid);
                // Phase C.3b Tier 2: the region's monitor depth is stamped as operand 1 of
                // the same tag.  An older single-operand tag has no depth -> record 0 (the
                // outermost depth), which is the only shape that pre-ID tag could mean.
                jint LockDepth = 0;
                if (!readIntMetadataOp(SI, "yuhu.monitor.slot", 1, LockDepth) || LockDepth < 0)
                  LockDepth = 0;
                Out_Handoff.ConfinedLockDeps.push_back((unsigned)LockDepth);
              }
            }
            continue;
          }
          const bool TaggedHome = SI->getMetadata("yuhu.slot.oop") != nullptr;
          auto It = Slots.find(std::make_pair(SlotBase, SlotOff));
          if (It != Slots.end() && !It->second.Loads.empty()) {
            // Something loads this slot back, so the store is a handoff rather
            // than a one-way spill: the per-scope return slot written by
            // YuhuTopLevelBlock::handle_return, and a decache home that
            // YuhuCacher::read_value_from_frame refreshes after the call, are both
            // live shapes.  Cross the hop:
            // join each reload with the object (Aliases) and walk its readers, so a
            // putfield, a real call or a `ret` on the far side escapes exactly as if
            // the value had travelled through SSA, while a value that stays
            // confined stays NoEscape -- the `B b = B.nextFooB(); b.readField()`
            // factory idiom that judging the store by its producer tag would have
            // had to give up on.  Each reload is also recorded for scalarReplace,
            // which forwards it to the stack object; without that forwarding the
            // reader would take delivery of step 6's null.
            Out_Handoff.FollowedReload = true;
            for (LoadInst *RL : It->second.Loads) {
              // The slot must not be able to hold a third value: if it can, the
              // reload does not necessarily yield this object, and neither the
              // verdict reached through it nor a forwarding of it is ours.
              for (const StoreInst *OS : It->second.Stores) {
                const Value *OV = OS->getValueOperand();
                if (OV == Anchor || derivesFrom(Anchor, OV, &Aliases) ||
                    Aliases.count(OV) || isa<ConstantPointerNull>(OV))
                  continue;
                Out_Handoff.ForeignIncomer = true;
              }
              for (const User *RU : RL->users()) {
                // A reload merged with a foreign value in a phi / select, or handed
                // to a call, cannot be forwarded (see SlotHandoff).
                if (const auto *PN = dyn_cast<PHINode>(RU)) {
                  for (unsigned Op = 0, N = PN->getNumIncomingValues();
                       Op < N; ++Op) {
                    const Value *IV = PN->getIncomingValue(Op);
                    if (IV == RL || derivesFrom(Anchor, IV, &Aliases) ||
                        Aliases.count(IV) || isa<ConstantPointerNull>(IV))
                      continue;
                    Out_Handoff.ReloadMerge = true;
                  }
                } else if (const auto *SEL = dyn_cast<SelectInst>(RU)) {
                  if (SEL->getTrueValue() != RL &&
                      !derivesFrom(Anchor, SEL->getTrueValue(), &Aliases) &&
                      !Aliases.count(SEL->getTrueValue()) &&
                      !isa<ConstantPointerNull>(SEL->getTrueValue()))
                    Out_Handoff.ReloadMerge = true;
                  if (SEL->getFalseValue() != RL &&
                      !derivesFrom(Anchor, SEL->getFalseValue(), &Aliases) &&
                      !Aliases.count(SEL->getFalseValue()) &&
                      !isa<ConstantPointerNull>(SEL->getFalseValue()))
                    Out_Handoff.ReloadMerge = true;
                }
                if (isa<CallBase>(RU))
                  Out_Handoff.ReloadCallArg = true;
                // Enqueue the reader's users directly rather than pushing the load
                // and letting the LoadInst branch pick it up: worklist order is not
                // producer-first, so the reload may already be in Visited from a
                // visit that predates this recording -- and a silently skipped
                // reload hides whatever the far side does with the object.
                Work.push_back(RU);
              }
              Out_Handoff.Reloads.push_back(RL);
              Aliases.insert(RL);
            }
            continue;
          }
          if (SI->getMetadata("yuhu.return.slot"))
            // Tagged as a handoff but nothing reads the slot back: the result is
            // dead on this path (a caller that discards the value, or a path the
            // pending-exception check diverts away before the exit block).  No
            // reader exists, so rewriting the slot cannot be observed -- treat it
            // as the degenerate spill it turns into.
            continue;
          if (SI->getMetadata("yuhu.inlinee.arg.slot"))
            // A Path B inlinee's entry binding of a parameter slot
            // (YuhuInlineEntryCacher::process_local_slot).  After flattening this is
            // a plain store of the caller's value into the inlinee's frame, written
            // for frame fidelity, and nothing reads it: the cached YuhuValue keeps
            // the SSA value (YuhuCacher::process_local_slot early-returns on a live
            // generic_value), and the slot's deopt/GC consumer is the sibling
            // `yuhu.slot.oop` store that YuhuDecacher writes for this same offset at
            // the inlinee's first call -- which the branch above already handled when
            // a reload exists.  Same treatment as a dead return slot.  Note it is
            // recorded in SpilledSlots above, exactly as an ordinary spill is, so the
            // runtime-call post-pass still sees any helper that reaches it.
            continue;
          // Any other frame-slot store must be a deopt/GC home the decacher
          // stamped (`yuhu.slot.oop`) and that scalarReplace registers with the
          // recorder.  An untagged, unreloaded slot store is a channel nobody can
          // rebuild once the allocation is gone; step 6 would rewrite it to null
          // and whatever reads the slot would silently see a null oop.
          if (!TaggedHome) {
            Reason = "spilled to an unregistered frame slot";
            return YuhuEscapeState::GlobalEscape;
          }
          // Decache spill into the method's own frame slot: same-method, dies
          // with the frame, reconstructible from the registered home.
          continue;
        }
        Reason = "stored as a value into foreign memory";
        return YuhuEscapeState::GlobalEscape;
      }
      // A store whose address derives from the anchor writes INTO our object:
      // local.  (A self-referential field store stays local too.)
      if (IntoObject) {
        // Reference field: either a full addrspace(1) pointer, or a value the
        // write-barrier path tagged as a compressed narrowOop.  Under
        // UseCompressedOops a reference field is an i32 store that is
        // type-indistinguishable from an int field copy, so the pointer check
        // alone misses it; YuhuNarrowOopInvariant::mark_store tags exactly
        // those stores (see yuhuBlock.cpp do_field_access).  Either way the
        // field is GC-traceable, so the object is outside M3's primitive-only
        // transform (M4 territory) and must not be scalar-replaced.
        bool is_ref = (Val->getType()->isPointerTy() &&
                       Val->getType()->getPointerAddressSpace() == 1) ||
                      SI->getMetadata("yuhu.narrow_oop_store") != nullptr;
        if (is_ref) {
          Out_HasRefField = true;
          const Value *FldRoot = nullptr;
          int64_t FldOff = 0;
          if (!objectFieldOffset(Addr, DL, FldRoot, FldOff))
            Out_Facts.OffsetUnresolved = true;
          else
            Out_Facts.WrittenRefOffsets.insert(FldOff);
          // `h.f = h`, whichever of the anchor's denotations was stored: an object that
          // points at itself has no integer mirror (see RefFieldFacts).
          if (ValIsObject)
            Out_Facts.SelfRefStore = true;
        }
        // Volatile field write: SROA refuses to promote an alloca that has
        // volatile accesses (it must preserve the observable memory traffic --
        // see llvm SROA.cpp handleLoadOrStore / isVectorPromotionViableForPointer,
        // where a volatile load/store makes the slice unsplittable and blocks
        // scalarization).  The addrspace(1) scalar alloca would then survive
        // the ADCE/SROA/DSE/SimplifyCFG group into RS4GC, whose
        // findBaseDefiningValue has no AllocaInst case, so don't scalarize.
        if (SI->isVolatile())
          Out_HasVolatileField = true;
      }
      continue;
    }

    if (const auto *CB = dyn_cast<CallBase>(U)) {
      // The narrowOop encode converts our pointer to an integer: transparent
      // here; a store of the encoded value is caught by the StoreInst branch
      // because derivesFrom sees through the encode asm.
      if (CB->getMetadata("yuhu.narrow_oop_encode")) {
        for (const User *UU : U->users())
          Work.push_back(UU);
        continue;
      }
      // Trivially-delegating constructor call tagged by the builder
      // (YuhuInliner::is_confined_initializer, applied in yuhuTopLevelBlock.cpp
      //  ::do_call): the receiver cannot leak through it, so it neither sets
      // ArgEscape nor stops the walk.  Only the
      // receiver operand (always call arg index 1 for Yuhu's non-static direct
      // calls, after the x0 dummy) enjoys that guarantee, hence the check.
      if (CB->getMetadata("yuhu.init_confined") && CB->arg_size() > 1 &&
          derivesFrom(Anchor, CB->getArgOperand(1))) {
        for (const User *UU : U->users())
          Work.push_back(UU);
        continue;
      }
      // Object-initialization intrinsics that touch our own storage are part of
      // the allocation, not an escape.
      if (const Function *Callee = CB->getCalledFunction()) {
        StringRef N = Callee->getName();
        if (N.starts_with("llvm.memset") || N.starts_with("llvm.memcpy") ||
            N.starts_with("llvm.memmove")) {
          bool DerivedArg = false;
          for (const Value *A : CB->args())
            if (derivesFrom(Anchor, A)) {
              DerivedArg = true;
              break;
            }
          if (DerivedArg)
            continue;
        }
      }
      // Option #2: a Yuhu leaf_call / unwind_call helper receives the oop but
      // never publishes it (verify_oop / Math / class check / barrier / frame
      // teardown) -- transparent.  These calls return void, so there are no
      // result users to enqueue.
      if (isNonEscapingCallSite(CB))
        continue;
      // Handing the object (or one of its field addresses) to a call it cannot
      // be proven not to leak through is an escape.  For this milestone every
      // real call is treated as leaking; we still finish the walk so a stronger
      // GlobalEscape reason (a foreign store / return) is not masked.  The
      // frame-slot leak shape (a call arg rooted at an alloca we already
      // recorded as holding the anchor) is not visible here because such calls
      // are not direct users of the anchor -- it is caught by the post-pass
      // below.
      for (const Value *A : CB->args()) {
        if (A == Anchor || derivesFrom(Anchor, A, &Aliases) || Aliases.count(A)) {
          SawCallArg = true;
          break;
        }
      }
      continue;
    }

    if (isa<ReturnInst>(U)) {
      Reason = "returned to caller";
      return YuhuEscapeState::GlobalEscape;
    }
    if (isa<LandingPadInst>(U)) {
      Reason = "reachable from an exception handler";
      return YuhuEscapeState::GlobalEscape;
    }

    // Anything unrecognized is assumed to leak (conservative).
    Reason = "unrecognized use of the object";
    return YuhuEscapeState::GlobalEscape;
  }

  // M4: what the reference-field gate needs after the walk.  A field this method reads
  // as a reference but never writes has no value to mirror (the program would have seen
  // the freshly allocated null), and the alias class the walk built is what step 0
  // attributes barrier regions with.  Only the paths that fall out of the walk get here,
  // which is exactly the set the driver consults: an escaped candidate is refused before
  // any of it matters.
  for (int64_t Off : Out_Facts.ReadRefOffsets)
    if (!Out_Facts.WrittenRefOffsets.count(Off))
      Out_Facts.ReadWithoutWrite = true;
  Out_Handoff.Denotations = Aliases;

  if (SawCallArg) {
    Reason = "only passed as a call argument";
    return YuhuEscapeState::ArgEscape;
  }

  // Post-pass: monitorenter/monitorexit and any other runtime helper that
  // reaches the object through a frame-slot pointer rather than as a direct
  // oop argument never appears in the anchor's use graph, so the walk above
  // cannot see them.  Scan every call in the function once: if it hands the
  // runtime a pointer rooted at the same AllocaInst where we recorded a
  // spilled anchor, the callee can read the object back out of the frame.
  // Report ArgEscape (not GlobalEscape): the runtime may observe the oop but
  // has no path to publish it further.  Only run when a spill actually
  // happened, otherwise the rule cannot fire.  Lock elision Phase A: a tagged
  // monitorenter/monitorexit stub is a confined monitor, not a publish, so it no
  // longer demotes the candidate on its own -- see the branch below.
  if (!SpilledSlots.empty()) {
    for (const llvm::Instruction &I : instructions(*F)) {
      const auto *CB = dyn_cast<CallBase>(&I);
      if (!CB)
        continue;
      // Same transparency list as the in-walk CallBase branch.
      if (CB->getMetadata("yuhu.narrow_oop_encode") ||
          CB->getMetadata("yuhu.init_confined") ||
          isNonEscapingCallSite(CB))
        continue;
      // LLVM intrinsics (llvm.experimental.stackmap / patchpoint / lifetimes /
      // dbg.* / memset / memcpy / memmove) are metadata or self-storage, not
      // observable runtime helpers.  Yuhu's stackmap passes %extended_sp bare
      // to declare live frame roots, which is not a leak.
      if (const Function *Callee = CB->getCalledFunction()) {
        StringRef N = Callee->getName();
        if (N.starts_with("llvm."))
          continue;
      }
      bool Leak = false;
      for (const Value *A : CB->args()) {
        const Value *SB;
        int64_t SO;
        if (asFrameSlot(A, DL, SB, SO) && SpilledSlots.count(SB)) {
          Leak = true;
          break;
        }
      }
      if (!Leak)
        continue;
      // Lock elision Phase A: a tagged monitorenter/monitorexit stub reaching the
      // object through its BasicObjectLock slot is a confined monitor, not a
      // publish -- record the fact and keep scanning.  Only a NON-lock runtime
      // call reaching the frame slot demotes the candidate; a lock-only channel
      // falls through to NoEscape below (scalarReplace stays gated off).
      if (CB->getMetadata("yuhu.lock_enter") || CB->getMetadata("yuhu.lock_exit")) {
        Out_Handoff.LockedConfined = true;
        continue;
      }
      Reason = "frame slot reached by a runtime call (deopt path)";
      return YuhuEscapeState::ArgEscape;
    }

  }

  Reason = Out_Handoff.LockedConfined
               ? "confined to the method, monitor lock retained (elision candidate)"
               : "confined to the method";
  return YuhuEscapeState::NoEscape;
}

// M3 scalar-replacement transform: replace a NoEscape primitive-only heap
// allocation with a stack alloca (in the same addrspace as the original oop)
// so the TLAB bump / Eden CAS / slow-path call become dead and the field
// stores operate on stack memory.
//
// After this function returns:
//   - The anchor (phi or load) has zero uses.
//   - The fast_object phi (if any) has zero uses.
//   - All downstream GEPs/stores/loads reference the AS1 alloca directly
//     (no addrspacecast instruction is created).
//   - The fast-path heap-reservation side effects tagged !yuhu.alloc_fastpath
//     (TLAB bump store, shared-Eden CAS, heap-body memset) are erased so Eden
//     top is not advanced past an uninitialized region -- otherwise the next
//     Universe::verify trips Klass::decode_klass_not_null(0).
//   - The slow-path allocation call (tagged !yuhu.alloc_slowpath) is erased.
//     Both erasures are scoped to the instructions carrying *this candidate's*
//     allocation id (third operand of !yuhu.new, mirrored by do_new into the
//     fast/slow-path tags); see the MyAllocId / tagIsMine filter below.  A
//     method may hold several allocations while scalarReplace runs once per
//     candidate, and a whole-function scan would strip a non-scalarized
//     sibling's allocation code too, leaving its anchor to load a never-written
//     thread->vm_result (null) and fault on the first putfield.
//   - Reloads the classifier crossed (SlotHandoff.Reloads) are RAUW'd to the alloca
//     in step 1b, so a consumer that received the object through a frame slot keeps
//     denoting it after the allocation disappears; that also leaves the slot store
//     with no reader, which is what makes the nullification below legal for it.
//   - Subsequent ADCE+SROA+DSE+SimplifyCFG clean up the dead allocation code.
//
// Safety: the caller guarantees the anchor is NoEscape and primitive-only, and
// passes the frame-slot reloads the classifier crossed (see SlotHandoff).
// NoEscape means: no return, no call-arg leak, no foreign store, no
// exception-handler reach -- and none of those on the far side of a frame-slot
// handoff either, because the walk followed the reload and step 1b forwards it to
// the alloca, so the consumer still denotes the object while nobody is left to
// read step 6's null.  Primitive-only means: every own-field store
// writes a non-pointer value (i32/i64/float/double/etc), so the GC does not
// need to trace any field of the object.  Together these ensure the object
// is invisible to both the caller (no escape) and the collector (no oop
// fields), making stack placement safe.

// M3: check whether an anchor is safe to scalar-replace by SROA.
// The only patterns we can NOT fix are CallBase/InvokeInst users that
// directly consume the anchor (those would leak the pointer) and init_confined
// calls (the callee stores through the pointer but SROA cannot see inside).
// Phi chains and value-stores are handled by the transform (transitive RAUW +
// null substitution), so we just exclude cases where the object pointer is
// passed to an external call.
static bool isSROAPromotable(const llvm::Value *Anchor) {
  for (const llvm::User *U : Anchor->users()) {
      if (YuhuTraceEscapeAnalysis) {
          errs() << "isSROAPromotable U -> ";
          U->print(errs());
          errs() << "\n";
      }
    if (llvm::isa<llvm::GetElementPtrInst>(U))
      continue;
    if (llvm::isa<llvm::BitCastInst>(U) || llvm::isa<llvm::AddrSpaceCastInst>(U))
      continue;
    if (llvm::isa<llvm::PtrToIntInst>(U))
      continue;
    if (llvm::isa<llvm::ICmpInst>(U))
      continue;
    if (llvm::isa<llvm::StoreInst>(U))
      continue;  // spill: value operand replaced with null in transform
    if (llvm::isa<llvm::PHINode>(U))
      continue;  // loop-carried: transitively RAUW'd in transform
    // A Yuhu leaf_call / unwind_call helper (verify_oop_wrapper, Math / klass
    // subtype check, card-mark barrier, frame teardown) receives the anchor as
    // an argument but does not publish it -- see isNonEscapingCallSite.  It must
    // not veto promotion here: scalarReplace erases these calls (step 1.5, re-run after
    // step 5's phi RAUW) on the whole alias class, so no operand of theirs survives to
    // RS4GC.  Note this scan only sees DIRECT users: a helper reached through an
    // interpreter-local phi is judged by the PHI branch above, so the erasure -- not this
    // gate -- is what keeps such a call from pinning the alloca against SROA.  This is
    // the SAME gate as the escape classifier's; init_confined calls are NOT
    // leaf_call, so they still fall through to the conservative rejection below.
    if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(U))
      if (isNonEscapingCallSite(CB))
        continue;
    // Anything else (CallBase, InvokeInst, Select, etc.) is conservatively
    // rejected.  In particular, init_confined calls pass the anchor as an
    // argument to a non-inlined initializer whose stores SROA cannot trace.
    return false;
  }
  return true;
}

// -----------------------------------------------------------------------------
// M4.1 helpers: mirror-field enumeration + deopt operand bundle attachment.
// -----------------------------------------------------------------------------

// Byte offsets of an oop header are NOT Java fields; anything stored below
// `header_size` in a candidate alloca is either the mark word written by
// do_new's init_confined fast path or the narrow-Klass / Klass* slot.  Both
// vanish after SROA anyway (their values are undef once the allocation
// itself is dead) but the recorder would mis-attribute them as fields if we
// enumerated them, so filter at offset level.
static unsigned oopHeaderSize() {
  return (unsigned)(oopDesc::klass_offset_in_bytes() +
                    (UseCompressedClassPointers ? sizeof(narrowKlass)
                                                : sizeof(Klass*)));
}

// Follow `Ptr` through GEP / bitcast / addrspacecast chains rooted at `Alloca`
// and accumulate the constant byte offset.  Returns false if any step is
// non-constant or the chain leaves `Alloca`.  Only used to attribute a Store
// back to a specific field offset within a candidate alloca.
static bool constantOffsetFromAlloca(llvm::Value *Ptr,
                                     llvm::AllocaInst *Alloca,
                                     uint64_t &OutBytes) {
  int64_t Accum = 0;
  const llvm::DataLayout &DL = Alloca->getModule()->getDataLayout();
  while (Ptr) {
    if (Ptr == Alloca) {
      OutBytes = (uint64_t)Accum;
      return true;
    }
    if (auto *G = llvm::dyn_cast<llvm::GetElementPtrInst>(Ptr)) {
      llvm::APInt Delta(64, 0);
      if (!G->accumulateConstantOffset(DL, Delta))
        return false;
      Accum += Delta.getSExtValue();
      Ptr = G->getPointerOperand();
      continue;
    }
    if (auto *B = llvm::dyn_cast<llvm::BitCastInst>(Ptr)) {
      Ptr = B->getOperand(0);
      continue;
    }
    if (auto *A = llvm::dyn_cast<llvm::AddrSpaceCastInst>(Ptr)) {
      Ptr = A->getOperand(0);
      continue;
    }
    return false;
  }
  return false;
}

// LLVM Type -> JVM BasicType.  M4.1 is primitive-only, so pointers never
// reach this helper; the reference-typed-fields case is deferred to m41g1.
// Ambiguities (i1 vs i8 vs i16, i32 vs float-bitcast) resolve to a
// width-matching BasicType; the recorder's LocationValue builder keys off
// the width and the deopt blob's read is width-based, so a T_SHORT/T_CHAR
// or T_BYTE/T_BOOLEAN swap is bit-exact.
static uint8_t basicTypeFromLLVMType(llvm::Type *T, bool HasNarrowOopStoreTag) {
  if (T->isFloatTy())  return (uint8_t)T_FLOAT;
  if (T->isDoubleTy()) return (uint8_t)T_DOUBLE;
  if (T->isPointerTy() && T->getPointerAddressSpace() == 1) return (uint8_t)T_OBJECT; // Used by -UseCompressedOops
  if (T->isIntegerTy()) {
    switch (T->getIntegerBitWidth()) {
      case 1:  return (uint8_t)T_BOOLEAN;
      case 8:  return (uint8_t)T_BYTE;
      case 16: return (uint8_t)T_SHORT;
      case 32: return HasNarrowOopStoreTag ? (uint8_t)T_NARROWOOP : (uint8_t)T_INT; // Used by +UseCompressedOops
      case 64: return (uint8_t)T_LONG;
      default: return (uint8_t)T_ILLEGAL;
    }
  }
  return (uint8_t)T_ILLEGAL;
}

// Append `NewVals` to `CI`'s LLVM "deopt" operand bundle.  LLVM 20 exposes
// CallBase::setOperandBundleAt for replacement but has no API to *add* a
// bundle or to *extend* an existing bundle's operand list, so we recreate
// the CallInst: preserve every non-deopt bundle as-is, concatenate the
// pre-existing deopt operands (CreateExperimentalDeoptimize attaches an
// empty one already, so this is a no-op merge) with NewVals in order, then
// rebuild via CallInst::Create using the FunctionType-leading overload
// (memory 8e04ddb5: the callee-typed overload fails the "Called function
// must be a pointer!" verifier check for intrinsic callees).  Call-site
// attributes (statepoint-id among them), calling convention and attached
// metadata (!yuhu.alloc_slowpath etc.) are copied so downstream passes
// still see them.  EA runs strictly before RS4GC, so every CallBase here
// is a plain CallInst -- never llvm.experimental.gc.statepoint -- and
// recreation is safe.
static llvm::CallInst *appendDeoptBundle(llvm::CallInst *CI,
                                         llvm::ArrayRef<llvm::Value *> NewVals) {
  assert(!NewVals.empty(), "M4.1: no values to attach");

  llvm::SmallVector<llvm::OperandBundleDef, 2> Existing;
  CI->getOperandBundlesAsDefs(Existing);

  llvm::SmallVector<llvm::Value *, 8> DeoptVals;
  llvm::SmallVector<llvm::OperandBundleDef, 2> Kept;
  for (const llvm::OperandBundleDef &D : Existing) {
    if (D.getTag() == "deopt") {
      for (llvm::Value *V : D.inputs())
        DeoptVals.push_back(V);
    } else {
      Kept.push_back(D);
    }
  }
  for (llvm::Value *V : NewVals)
    DeoptVals.push_back(V);
  Kept.push_back(llvm::OperandBundleDef("deopt", DeoptVals));

  llvm::SmallVector<llvm::Value *, 8> Args;
  for (unsigned I = 0, E = CI->arg_size(); I != E; ++I)
    Args.push_back(CI->getArgOperand(I));

  llvm::CallInst *NewCI = llvm::CallInst::Create(
      CI->getFunctionType(), CI->getCalledOperand(), Args, Kept,
      CI->getName(), CI);
  NewCI->setAttributes(CI->getAttributes());
  NewCI->setCallingConv(CI->getCallingConv());
  llvm::SmallVector<std::pair<unsigned, llvm::MDNode *>, 4> MDs;
  CI->getAllMetadata(MDs);
  for (const auto &KV : MDs)
    NewCI->setMetadata(KV.first, KV.second);

  CI->replaceAllUsesWith(NewCI);
  CI->eraseFromParent();
  return NewCI;
}

// Read the string-valued "statepoint-id" function-index attribute set by
// YuhuBuilder::CreateExperimentalDeoptimize and by every AB.addAttribute
// call site in yuhuTopLevelBlock.cpp.  Returns false if the call lacks the
// attribute (helper/runtime call not tracked by Yuhu) or the value is not
// parseable.
static bool readStatepointId(llvm::CallInst *CI, uint64_t &Out) {
  if (!CI->getAttributes().hasFnAttr("statepoint-id"))
    return false;
  llvm::StringRef S = CI->getAttributeAtIndex(llvm::AttributeList::FunctionIndex,
                                              "statepoint-id")
                          .getValueAsString();
  long long V = 0;
  if (S.getAsInteger(10, V))
    return false;
  Out = (uint64_t)V;
  return true;
}

// Read the signed 32-bit constant stored at operand `Op` of the instruction
// metadata `Tag` (used for `!yuhu.new`'s pool index / allocation id and for the
// `!yuhu.alloc_fastpath` / `!yuhu.alloc_slowpath` ids).  Returns false when the
// tag is missing, shorter than Op + 1, or holds a non-constant operand, so the
// caller can fall back to the pre-M4.2 behavior.
static bool readIntMetadataOp(const llvm::Instruction *I, const char *Tag,
                              unsigned Op, jint &Out) {
  if (I == nullptr)
    return false;
  llvm::MDNode *MD = I->getMetadata(Tag);
  if (MD == nullptr || MD->getNumOperands() <= Op)
    return false;
  if (auto *CAM = llvm::dyn_cast_or_null<llvm::ConstantAsMetadata>(MD->getOperand(Op)))
    if (auto *CI = llvm::dyn_cast<llvm::ConstantInt>(CAM->getValue())) {
      Out = (jint)CI->getSExtValue();
      return true;
    }
  return false;
}

// Byte offset + JVM type of a scalar-replaced allocation's non-static instance
// field, plus whether it is a reference (T_OBJECT / T_ARRAY) as opposed to a
// primitive.  Reference fields used to be skipped here (their deopt mirror was
// unfinished); step 6b now lays a dominating default store for them too -- a
// compressed narrowOop 0 (tagged !yuhu.narrow_oop_store) or a wide ptr
// addrspace(1) null -- which is what lets the read-without-write veto be
// retired for the offsets this layout covers (see the gate in run()).
//
// do_nonstatic_fields yields fields sorted by ascending offset (see the qsort in
// instanceKlass.cpp) and the runtime FieldReassigner walks that same order,
// consuming two ObjectValue slots per long/double.  Recording both the byte
// offset and the JVM BasicType here is what lets step 8 mirror the field with a
// width that agrees with that consumer.
struct YuhuFieldInfo {
  int Offset;      // byte offset from the oop start (already past the header)
  BasicType Type;
  bool IsReference;
};

class YuhuFieldCollector : public FieldClosure {
public:
  llvm::SmallVector<YuhuFieldInfo, 8> Fields;
  void do_field(fieldDescriptor *fd) {
    BasicType bt = fd->field_type();
    Fields.push_back({fd->offset(), bt, bt == T_OBJECT || bt == T_ARRAY});
  }
};

// The klass-mirror pool index encoded in the allocation anchor's `!yuhu.new`
// metadata (operand 1), or -1 when absent.  Reads the same tag the rest of the
// pass keys the candidate off, so the Klass can be re-resolved wherever a
// candidate's field layout is needed (step 6b store emission and the
// reference-field gate) without threading the index through every caller.
static int allocKlassPoolIndex(const llvm::Instruction *Anchor) {
  if (const auto *Tag = Anchor->getMetadata("yuhu.new"))
    if (Tag->getNumOperands() >= 2)
      if (const auto *CAM = dyn_cast_or_null<ConstantAsMetadata>(Tag->getOperand(1)))
        if (const auto *CI = dyn_cast<ConstantInt>(CAM->getValue()))
          return (int)CI->getSExtValue();
  return -1;
}

// Resolve the instance Klass behind a pool index (klass-mirror handle -> Klass*),
// or nullptr when it cannot be resolved.  Callers lay no reference default store
// in that case, so the reference-field gate must keep the conservative
// read-without-write refusal.
static Klass *resolveAllocKlass(int pool_idx, YuhuDebugInformationRecorder *recorder) {
  if (pool_idx < 0 || recorder == nullptr)
    return nullptr;
  jobject Mirror = recorder->lookup_klass_mirror(pool_idx);
  oop MirrorOop = (Mirror != nullptr) ? JNIHandles::resolve(Mirror) : nullptr;
  Klass *K = (MirrorOop != nullptr) ? java_lang_Class::as_Klass(MirrorOop) : nullptr;
  if (K == nullptr || !K->oop_is_instance())
    return nullptr;
  return K;
}

// The LLVM storage type Yuhu's builder uses for a given primitive field type.
// Width must match what do_field_access lowers a getfield/putfield to (and what
// step 8's basicTypeFromLLVMType maps back), otherwise SROA sees a split range.
// T_BOOLEAN / T_BYTE both live in a byte, T_CHAR / T_SHORT in two bytes; the
// byte-exact choice is irrelevant to reassign_fields (it re-reads by width).
static llvm::Type *primitiveLLVMType(llvm::LLVMContext &Ctx, BasicType bt) {
  switch (bt) {
    case T_BOOLEAN: case T_BYTE:   return llvm::Type::getInt8Ty(Ctx);
    case T_CHAR:    case T_SHORT:  return llvm::Type::getInt16Ty(Ctx);
    case T_INT:                    return llvm::Type::getInt32Ty(Ctx);
    case T_FLOAT:                  return llvm::Type::getFloatTy(Ctx);
    case T_LONG:                   return llvm::Type::getInt64Ty(Ctx);
    case T_DOUBLE:                 return llvm::Type::getDoubleTy(Ctx);
    default:                       return nullptr; // reference / unknown
  }
}

static void scalarReplace(llvm::Instruction *Anchor, uint64_t Size, llvm::Function &F, unsigned Idx,
                          const SlotHandoff &Handoff, const BarrierPlan &Plan) {
  LLVMContext &Ctx = F.getContext();
  llvm::Type *Int8Ty = llvm::Type::getInt8Ty(Ctx);
  llvm::PointerType *AS1 = llvm::cast<llvm::PointerType>(Anchor->getType());  // addrspace(1)
  unsigned AS = AS1->getAddressSpace();

  // M4.2 (scenario 11): this candidate's allocation id, the third operand of
  // `!yuhu.new` (0 = size, 1 = klass-mirror pool index).  do_new mirrors the
  // same id into every `!yuhu.alloc_fastpath` / `!yuhu.alloc_slowpath` tag it
  // emits for this allocation.  A method may contain several allocations while
  // scalarReplace runs once per candidate: without the id-filtered erasure a
  // non-scalarized sibling loses its TLAB bump / Eden CAS / runtime call, its
  // anchor then reads a never-written thread->vm_result, and the first putfield
  // on that null takes an implicit-null SIGSEGV.  IR predating the id operand
  // (single- or two-operand `!yuhu.new`) keeps the original whole-function scan.
  jint MyAllocId = -1;
  const bool HaveAllocId = readIntMetadataOp(Anchor, "yuhu.new", 2, MyAllocId);
  auto tagIsMine = [&](const llvm::Instruction *I, const char *Tag) -> bool {
    if (!HaveAllocId)
      return true;
    jint Tid = -1;
    return readIntMetadataOp(I, Tag, 0, Tid) && Tid == MyAllocId;
  };

  // Diagnostic helper: writes the whole module (so metadata attachments
  // serialize too) to a per-step file after each major mutation inside
  // scalarReplace.  Gated on YuhuDumpIRToFile (same flag as the pre/post
  // raw dumps), so it fires exactly when the surrounding dumps are
  // requested and never in production runs.  The critical question we
  // are answering is whether step 5's transitive phi RAUW reaches the
  // loop-carried h-phi, and whether step 6's icmp-fold sees the fold
  // target as Alloca (correct) or as a null-derived load (the bug).
  // File naming mirrors the raw / RS4GC dumps: `_tmp_yuhu_ir_scalar_<fn>_<idx>_<stage>.ll`
  // (macOS/TCC rewrites the literal /tmp/ prefix into the JVM cwd).
  auto dump_stage = [&](const char *stage) {
    if (!YuhuTraceScalarReplacement || !YuhuDumpIRToFile)
      return;
    std::string fname = std::string("/tmp/yuhu_ir_scalar_") +
                        F.getName().str() + "_" +
                        std::to_string(Idx) + "_" + stage + ".ll";
    for (size_t i = 0; i < fname.length(); i++)
      if (fname[i] == ':' || fname[i] == '/' || fname[i] == ' ')
        fname[i] = '_';
    std::error_code EC;
    llvm::raw_fd_ostream OS(fname, EC, llvm::sys::fs::OF_Text);
    if (!EC) {
      F.getParent()->print(OS, nullptr);
      OS.flush();
    }
    llvm::errs() << "YuhuScalar: wrote " << fname << "\n";
  };

  // 0. Erase the write-barrier regions this candidate's reference stores grew (see
  //    analyzeBarrierRegions / eraseBarrierRegions above).  It runs before step 1 on
  //    purpose: after the anchor is rewritten every barrier node hangs off the alloca
  //    instead, and the point of the erasure is that no `ptrtoint` of the alloca survives
  //    -- one is enough for SROA to refuse the promotion, which is what makes a
  //    reference-field object scalarize at all.  A primitive-only candidate has no
  //    barrier, so its plan is empty and this is a no-op.
  //    All candidates are analyzed before any of them is rewritten (in run()), so this may
  //    only free nodes of *this* plan -- and it does: a claimed region is a closed node set
  //    (check 4) attributed to one anchor, so no other candidate's plan and no program
  //    instruction holds one of its pointers, and two candidates that claimed the same id
  //    were both vetoed in run() before getting here.
  if (!Plan.Regions.empty()) {
    eraseBarrierRegions(Plan);
    dump_stage("post_step0");
  }

  // 1. Create alloca [Size x i8] in entry block directly in addrspace(1),
  //    8-byte aligned.  By placing the alloca in the same address space as
  //    the original oop, we avoid any addrspacecast instruction.  SROA
  //    promotes the alloca into SSA registers without needing to see through
  //    a cross-AS cast, and RS4GC never encounters an unsupported cast.
  llvm::BasicBlock &Entry = F.getEntryBlock();
  llvm::AllocaInst *Alloca = new llvm::AllocaInst(
      llvm::ArrayType::get(Int8Ty, Size), AS, /*ArraySize=*/nullptr,
      llvm::Align(8), "scalar_obj");
  if (!Entry.empty())
    Alloca->insertBefore(&Entry.front());
  else
    Alloca->insertInto(&Entry, Entry.end());

  // Replace all uses of the anchor (the %object phi or slow-path load)
  // with the AS1 alloca directly.  No addrspacecast needed.
  Anchor->replaceAllUsesWith(Alloca);
  dump_stage("post_step1");

  // 1b. Forward the frame-slot reloads the classifier crossed.  A Path B inlinee
  //     hands its result over in memory: handle_return stores it into the scope's
  //     return slot and the flattened caller's exit block loads it back.  That
  //     load is rooted at the caller's %extended_sp alloca, so it is not a user of
  //     the anchor and step 1 cannot reach it -- left alone, the caller would read
  //     the null step 6 installs below.  Rewrite every such reader to the stack
  //     object instead.  Two consequences matter: the reload's uses join the rest
  //     of the transform like any other anchor-derived chain (home stores, field
  //     accesses, null checks), and no reader of the slot survives -- so step 6's
  //     nullification leaves the alloca's address out of memory, which is what
  //     keeps SROA able to promote the object and stops RS4GC (which treats a load
  //     as its own GC base, see yuhuRewriteStatepointsForGC.cpp
  //     findBaseDefiningValue) from relocating a stack address as an oop.
  for (llvm::LoadInst *RL : Handoff.Reloads)
    if (!RL->use_empty())
      RL->replaceAllUsesWith(Alloca);
  dump_stage("post_step1b");

    // Register EVERY frame-slot home of this candidate with the deopt recorder.
    // Match on the shared denotation predicate rather than on `== Alloca`: step 1 has only
    // rewritten the anchor's own uses, so a home written from an interpreter-local phi (the
    // common `Object o = new X(); ... o.f` shape -- and the only shape a `synchronized`
    // lockee ever takes, since acquire_lock stores the local) still reads `%local_N_` here and
    // is only renamed to the alloca by step 5.  Testing identity at this point registered the
    // direct stores and silently skipped the phi-routed homes, which step 6 nullifies just the
    // same, leaving those statepoints with an OopMap slot and no ObjectValue to rebuild it.
    // See valueDenotesObject.
    YuhuDebugInformationRecorder *recorder = YuhuDebugInformationRecorder::get();
    int pool_idx = -1;
    if (auto *AnchorTag = Anchor->getMetadata("yuhu.new")) {
        if (AnchorTag->getNumOperands() >= 2) {
            if (auto *CAM = dyn_cast_or_null<ConstantAsMetadata>(AnchorTag->getOperand(1))) {
                if (auto *CI = dyn_cast<ConstantInt>(CAM->getValue())) {
                    pool_idx = (int)CI->getSExtValue();
                }
            }
        }
    }
    assert(pool_idx != -1, "pool index should exist");
    for (llvm::BasicBlock &BB : F) {
        for (llvm::Instruction &I : BB) {
            auto *SI = llvm::dyn_cast<llvm::StoreInst>(&I);
            if (!SI)
                continue;
            if (!valueDenotesObject(SI->getValueOperand(), Alloca, Handoff.Denotations))
                continue;
            if (!SI->getMetadata("yuhu.slot.oop"))
                continue;
            llvm::MDNode *T = SI->getMetadata("yuhu.slot.oop");
            assert(T->getNumOperands() == 3, "Metadata should exist");
            auto *statepoint_id_meta = dyn_cast_or_null<ConstantAsMetadata>(T->getOperand(0));
            assert(statepoint_id_meta, "Should exist");
            auto *statepoint_id = dyn_cast<ConstantInt>(statepoint_id_meta->getValue());
            assert(statepoint_id, "Should exist");

            auto *slot_kind_meta = dyn_cast_or_null<ConstantAsMetadata>(T->getOperand(1));
            assert(slot_kind_meta, "Should exist");
            auto *slot_kind = dyn_cast<ConstantInt>(slot_kind_meta->getValue());
            assert(slot_kind, "Should exist");

            auto *slot_index_meta = dyn_cast_or_null<ConstantAsMetadata>(T->getOperand(2));
            assert(slot_index_meta, "Should exist");
            auto *slot_index = dyn_cast<ConstantInt>(slot_index_meta->getValue());
            assert(slot_index, "Should exist");

            recorder->attach_scalar_object(statepoint_id->getSExtValue(), Idx, pool_idx, slot_kind->getSExtValue(), slot_index->getSExtValue());
        }
    }

  // 1.5 (Option #2 companion): erase Yuhu leaf_call / unwind_call helper calls
  //     that carry this candidate's oop.  Once the anchor is scalarized there is
  //     no heap object left to verify / class-check / barrier, and if such a call
  //     survived step 2 its operand would be redirected onto the alloca, making
  //     verify_oop_wrapper abort on a stack address.  These sites carry no deopt
  //     bundle (the recorder skips add_safepoint for leaf/unwind), so removing
  //     them is safe.  Runs before step 2 so the RAUW never sees them.
  //
  //     "Carries this candidate" is the shared denotation test, not SSA identity -- the
  //     fourth site of that bug (see valueDenotesObject).  A +VerifyOops build stamps a
  //     verify_oop_wrapper(target, msg, holder, field_off, site) call at every decode,
  //     decache and putfield site, and what those pass is the INTERPRETER LOCAL, i.e. a
  //     pure-copy phi of the anchor (`%local_1_`, `%local_2_118`), for the holder operand
  //     a ptrtoint of that same phi.  derivesFrom stops at a phi, so an identity scan
  //     erased only the calls that read the anchor directly, step 5 renamed the rest onto
  //     the alloca, and a call user is exactly what isAllocaPromotable refuses: SROA left
  //     the stack object alive, and RS4GC's findBaseDefiningValue has no AllocaInst case
  //     ("missing instruction case in findBaseDefiningValue").  Without +VerifyOops no
  //     such call exists, which is why the assert was flag-dependent.
  //
  //     The lambda is also re-run after step 5 (see below), where identity is exact again.
  auto eraseAnchorLeafCalls = [&](const char *Stage) {
    llvm::SmallVector<llvm::CallBase *, 4> LeafCalls;
    for (llvm::BasicBlock &BB : F)
      for (llvm::Instruction &I : BB) {
        auto *CB = llvm::dyn_cast<llvm::CallBase>(&I);
        if (CB == nullptr || !isNonEscapingCallSite(CB))
          continue;
        // Every candidate-touching helper returns void; deleting one whose result is
        // still live would dangle its users, so leave it to the classifier's refusal.
        if (!CB->use_empty())
          continue;
        bool touchesAnchor = false;
        for (const llvm::Value *A : CB->args())
          if (valueDenotesObject(A, Alloca, Handoff.Denotations)) {
            touchesAnchor = true;
            break;
          }
        if (touchesAnchor)
          LeafCalls.push_back(CB);
      }
    for (llvm::CallBase *CB : LeafCalls) {
      CB->dropAllReferences();
      CB->eraseFromParent();
    }
    if (YuhuTraceScalarReplacement && !LeafCalls.empty())
      errs() << "YuhuScalar: erased " << LeafCalls.size()
             << " leaf_call site(s) carrying the candidate at " << Stage << "\n";
  };
  eraseAnchorLeafCalls("step 1.5");
  dump_stage("post_step1_5");

  // 2. Replace all uses of the fast-path allocation value.  In the
  //    TLAB+Eden phi case this is the %fast_object phi; in the TLAB-only case
  //    it is the raw tlab_object IntToPtr.  Both carry the initialize-block
  //    users (ptrtoint/memset chain, mark_addr GEP, klass store).  Replacing
  //    their uses with Alloca ensures those stores write to the alloca, making
  //    the allocation instructions dead (ADCE removes them).
  //    Skip the slow_object incoming: erasing the slow-path call (step 6)
  //    makes it dead via ADCE.
  if (llvm::PHINode *ObjPhi = llvm::dyn_cast<llvm::PHINode>(Anchor)) {
    for (unsigned i = 0, e = ObjPhi->getNumIncomingValues(); i < e; ++i) {
      llvm::Value *Inc = ObjPhi->getIncomingValue(i);
      // Skip loads from vm_result (the slow path): those are handled by
      // erasing the alloc_slowpath call in step 6.
      if (llvm::LoadInst *LI = llvm::dyn_cast<llvm::LoadInst>(Inc)) {
        // Check if this load is reachable from a tagged slow-path call by
        // looking for a dominating store to the same address.  Conservative:
        // skip anything that is a load to avoid interfering with the thread
        // register pattern used by get_vm_result.
        (void)LI;
        continue;
      }
      // Skip constants and arguments.  Only rewrite instruction-derived values
      // that represent the fast-path allocation.
      if (llvm::isa<llvm::Constant>(Inc) || llvm::isa<llvm::Argument>(Inc))
        continue;
      Inc->replaceAllUsesWith(Alloca);
    }
  }
  dump_stage("post_step2");

  // 3. Erase fast-path allocation side effects tagged by do_new via
  //     `!yuhu.alloc_fastpath`: the TLAB bump store, the shared-Eden CAS,
  //     and the heap-body memset.  None of them take an operand reachable
  //     through the anchor after InstCombine folds `inttoptr(phi(i64))` on
  //     the raw bump values, so step 3's RAUW cannot disconnect them from
  //     the heap.  If left in place, the bump advances thread->tlab_alloc_top
  //     (or shared Eden top on the CAS path) past a Size-byte region whose
  //     klass header was redirected to the alloca and whose body was then
  //     zero-filled by memset; the next Universe::verify iterates [bottom,
  //     top()) via MutableSpace::verify, hits the zero narrow-klass, and
  //     aborts with "narrow klass value can never be zero".
  {
    llvm::Type *Int1Ty = llvm::Type::getInt1Ty(Ctx);
    llvm::SmallVector<llvm::Instruction *, 4> Tagged;
    for (llvm::BasicBlock &BB : F)
      for (llvm::Instruction &I : BB)
        if (I.getMetadata("yuhu.alloc_fastpath") && tagIsMine(&I, "yuhu.alloc_fastpath"))
          Tagged.push_back(&I);
    for (llvm::Instruction *I : Tagged) {
      if (llvm::AtomicCmpXchgInst *CAS =
              llvm::dyn_cast<llvm::AtomicCmpXchgInst>(I)) {
        // Replace each extractvalue of the CAS with a constant: index 0
        // (previous value) → null of its type, index 1 (success flag) →
        // true so got_heap's br collapses to br initialize under the
        // trailing SimplifyCFG pass, leaving retry/heap_alloc unreachable.
        llvm::SmallVector<llvm::ExtractValueInst *, 2> EVs;
        for (llvm::User *U : CAS->users())
          if (auto *EV = llvm::dyn_cast<llvm::ExtractValueInst>(U))
            EVs.push_back(EV);
        for (llvm::ExtractValueInst *EV : EVs) {
          llvm::Value *Repl;
          if (EV->getNumIndices() == 1 && EV->getIndices()[0] == 1)
            Repl = llvm::ConstantInt::getTrue(Int1Ty);
          else
            Repl = llvm::Constant::getNullValue(EV->getType());
          EV->replaceAllUsesWith(Repl);
          EV->eraseFromParent();
        }
        if (!CAS->use_empty())
          CAS->replaceAllUsesWith(llvm::UndefValue::get(CAS->getType()));
        CAS->eraseFromParent();
      } else {
        // Plain store (TLAB bump) or llvm.memset call: void result, no SSA
        // users to fix up, so dropAllReferences + eraseFromParent is enough.
        I->dropAllReferences();
        I->eraseFromParent();
      }
    }
  }
  dump_stage("post_step3");

  // 4. Erase the ptrtoint→inttoptr→memset chain rooted at Alloca.  do_new()
  //    zeroes the freshly allocated object via:
  //      %i = ptrtoint ptr addrspace(1) %fast_object to i64
  //      %p = inttoptr i64 %i to ptr            (addrspace 0)
  //      call void @llvm.memset(p, 0, size, align)
  //    After step 3 redirected %fast_object's users to Alloca, this chain now
  //    references Alloca giving it a non-GEP user.  SROA cannot promote the
  //    alloca past a ptrtoint, so we must erase the chain unconditionally; the
  //    explicit field stores (mark word, klass, Java fields) already cover
  //    every live byte.
  {
    llvm::SmallVector<llvm::PtrToIntInst *, 4> PTIs;
    for (llvm::User *U : Alloca->users())
      if (auto *PTI = llvm::dyn_cast<llvm::PtrToIntInst>(U))
        PTIs.push_back(PTI);
    for (llvm::PtrToIntInst *PTI : PTIs) {
      llvm::SmallVector<llvm::IntToPtrInst *, 2> ITOs;
      for (llvm::User *U : PTI->users())
        if (auto *ITO = llvm::dyn_cast<llvm::IntToPtrInst>(U))
          ITOs.push_back(ITO);
      for (llvm::IntToPtrInst *ITO : ITOs) {
        // Erase llvm intrinsic users (memset) of this inttoptr.
        llvm::SmallVector<llvm::CallInst *, 2> MSCs;
        for (llvm::User *U : ITO->users())
          if (auto *CI = llvm::dyn_cast<llvm::CallInst>(U))
            if (CI->getCalledFunction() &&
                CI->getCalledFunction()->getName().starts_with("llvm."))
              MSCs.push_back(CI);
        for (llvm::CallInst *CI : MSCs)
          CI->eraseFromParent();
        // Now ITO should have no remaining users.
        if (ITO->use_empty())
          ITO->eraseFromParent();
      }
      if (PTI->use_empty()) {
        PTI->dropAllReferences();
        PTI->eraseFromParent();
      }
    }
  }
  dump_stage("post_step4");

  // 5. Transitive phi-chain elimination.  The local-variable phis created by
  //    the interpreter loop carry the object pointer across iterations.  After
  //    RAUW, those phis have Alloca as an incoming value (or transitively derive
  //    from another such phi).  Since the pointer is loop-invariant (allocated
  //    once, never overwritten), every phi in the chain is redundant: replace
  //    all their uses with Alloca directly, making them dead.
  {
    llvm::SmallVector<llvm::PHINode *, 8> Worklist;
    llvm::SmallPtrSet<llvm::PHINode *, 8> Visited;
    for (llvm::User *U : Alloca->users())
      if (auto *PN = llvm::dyn_cast<llvm::PHINode>(U))
        if (Visited.insert(PN).second)
          Worklist.push_back(PN);
    while (!Worklist.empty()) {
      llvm::PHINode *PN = Worklist.pop_back_val();
      PN->replaceAllUsesWith(Alloca);
      // After RAUW, PN is dead.  Other phis that used PN now use Alloca,
      // so re-scan Alloca's users for newly-appeared phis.
      for (llvm::User *U : Alloca->users())
        if (auto *NP = llvm::dyn_cast<llvm::PHINode>(U))
          if (Visited.insert(NP).second)
            Worklist.push_back(NP);
    }
  }
  dump_stage("post_step5");

  // 5b. Backstop for the helper-call erasure of step 1.5.  Step 5 just renamed every
  //     phi it could reach onto the alloca, so an operand that step 1.5 could not resolve
  //     -- one the classifier never joined into the alias class, e.g. a merge it did not
  //     visit at all -- now matches by identity.  Runs on an already-rewritten value graph,
  //     hence no dependence on the classifier being complete, and for the shapes on record
  //     (decode / decache verify sites over interpreter locals) it erases nothing, because
  //     step 1.5 already resolved them through Handoff.Denotations.  What it protects is the
  //     invariant RS4GC cannot enforce itself: a scalar alloca must reach it with no
  //     surviving call user, or the promotion is lost and findBaseDefiningValue asserts.
  eraseAnchorLeafCalls("step 5b");

  // 6. Nullify spill stores and fold ICmp null-checks where Alloca is the
  //    non-address operand.  Spill stores write the oop pointer into frame
  //    slots for deopt; after scalar replacement the object lives on the
  //    stack, so the slot is meaningless.  ICmp null-checks on a non-null
  //    alloca fold based on the predicate (`eq` → false, `ne` → true); the
  //    typical Yuhu do_zero_check shape is `icmp eq %x, null` branching to
  //    zero: on true, so the fold must be false to keep the not_zero: path.
  //    Folding removes the last non-GEP users of Alloca.
  {
    llvm::Constant *Null = llvm::ConstantPointerNull::get(AS1);

    // Collect all non-GEP users of Alloca in one pass, then fix them.
    // Step 5 RAUW'd phis; those dead phis still reference Alloca as an incoming
    // operand but have zero users — ADCE will remove them later.  Ignore them.
    llvm::SmallVector<llvm::StoreInst *, 8> ValStores;
    llvm::SmallVector<llvm::ICmpInst *, 4> NullChecks;
    for (llvm::User *U : Alloca->users()) {
      if (auto *SI = llvm::dyn_cast<llvm::StoreInst>(U)) {
        if (SI->getValueOperand() == Alloca) {
          // Tripwire for the invariant classifyAllocation enforces: the only
          // frame-slot stores of a replaced object are decache homes the recorder
          // was told about (`yuhu.slot.oop`, attached at step 1 with the same
          // valueDenotesObject test), handoff slots
          // (`yuhu.return.slot`) or inlinee parameter bindings
          // (`yuhu.inlinee.arg.slot`), and in every one of those cases step 1b
          // forwarded each reload of the slot to the alloca; either way nothing reads
          // the nullified value.  A reloaded slot that a foreign value can reach, that
          // merges into a phi, or whose reload reaches a call or the outer `ret` makes
          // the driver refuse the candidate instead.  Monitor slots
          // (`yuhu.monitor.slot`) are deliberately NOT on this list: the runtime reads
          // the lockee back out of that frame location, so a locked object may only be
          // scalarized once the elision pass has erased its BasicObjectLock stores
          // (eraseMonitorSlotStores, which covers the same alias class).  Tripping here
          // means a lock was un-deferred without its slot store going, or a new
          // slot-writing channel appeared: say so at compile time instead of shipping a
          // silently null-returning factory.
          assert(SI->getMetadata("yuhu.slot.oop") ||
                 SI->getMetadata("yuhu.return.slot") ||
                 SI->getMetadata("yuhu.inlinee.arg.slot"),
                 "scalar-replaced object spilled to an unregistered frame slot");
          ValStores.push_back(SI);
        }
      } else if (auto *IC = llvm::dyn_cast<llvm::ICmpInst>(U)) {
        NullChecks.push_back(IC);
      }
      // Ignore PHINodes: dead phis are handled by ADCE.
    }
    for (llvm::StoreInst *SI : ValStores)
      SI->setOperand(0, Null);  // operand 0 = stored value
    // Choose the folded constant per predicate: the alloca is never null,
    // so `icmp eq alloca, null` is false (do_zero_check's typical shape --
    // Yuhu's zero: arm is taken when the predicate is true, i.e. when X *is*
    // null) and `icmp ne alloca, null` is true.  Folding both to `true` from
    // an earlier revision inverted the check and turned every scalarized
    // getfield into an unconditional throw_NullPointerException, erasing the
    // entire loop body under the trailing SimplifyCFG.
    llvm::Value *False =
        llvm::ConstantInt::getFalse(llvm::Type::getInt1Ty(Ctx));
    llvm::Value *True =
        llvm::ConstantInt::getTrue(llvm::Type::getInt1Ty(Ctx));
    for (llvm::ICmpInst *IC : NullChecks) {
      llvm::Value *Fold =
          (IC->getPredicate() == llvm::ICmpInst::ICMP_EQ) ? False : True;
      IC->replaceAllUsesWith(Fold);
    }
  }
  dump_stage("post_step6");

  // 6a. Widen reference-field slots (stale-narrowOop fix).  Under +UseCompressedOops
  //     the builder stores a compressed reference field as
  //     `store i32 ..., !yuhu.narrow_oop_store`, and step 8 mirrors that i32 into the
  //     deopt operand bundle.  An i32 is not a GC pointer, so RS4GC never relocates it:
  //     after a full GC moves the delegate the mirror (and every in-code read that
  //     flowed through the getfield decode) holds a stale encoding -> oopDesc::mark()
  //     SIGSEGV.  Fix: represent each reference field of the clone as a full
  //     `ptr addrspace(1)` (8 bytes), exactly like the -UseCompressedOops path that
  //     already works end-to-end (basicTypeFromLLVMType -> T_OBJECT, recorder ->
  //     Location::oop / set_oop, reassign_fields re-encodes at the real heap store).
  //     The clone is re-laid-out with reference slots widened *in place* and ascending,
  //     so the step 8 mirror order still matches the InstanceKlass::do_nonstatic_fields
  //     walk reassign_fields performs.  Every field-access GEP is remapped to its clone
  //     offset; each narrow store becomes a store of the wide oop recovered from the
  //     narrow_oop_encode chain; each narrow load's decode is bypassed by a wide load.
  //     Write barriers were already erased in step 0 (a scalar object never enters the
  //     heap, so none are needed).  If any reference access cannot be rewritten we leave
  //     the candidate untouched (the old, still-unsafe, narrow mirror) rather than emit
  //     half-converted IR.
  bool Widened = false;
  llvm::DenseMap<uint64_t, uint64_t> WidenMap; // JVM field offset -> clone offset
  {
    const unsigned HS = oopHeaderSize();
    if (UseCompressedOops) {
      Klass *K = resolveAllocKlass(pool_idx, recorder);
      YuhuFieldCollector Collector;
      if (K != nullptr)
        InstanceKlass::cast(K)->do_nonstatic_fields(&Collector);
      bool HasRef = false;
      for (const YuhuFieldInfo &Fld : Collector.Fields)
        if (Fld.IsReference && (uint64_t)Fld.Offset >= HS) {
          HasRef = true;
          break;
        }
      if (HasRef) {
        llvm::DenseSet<uint64_t> RefJvmOffsets;
        uint64_t Clone = HS;
        bool LayoutOk = true;
        llvm::DenseMap<uint64_t, uint64_t> M;
        for (const YuhuFieldInfo &Fld : Collector.Fields) {
          uint64_t JvmOff = (uint64_t)Fld.Offset;
          if (JvmOff < HS)
            continue;
          unsigned W;
          if (Fld.IsReference) {
            W = 8; // a full oop slot, matching the wide (-UseCompressedOops) model
            RefJvmOffsets.insert(JvmOff);
          } else {
            llvm::Type *PT = primitiveLLVMType(Ctx, Fld.Type);
            if (PT == nullptr) { LayoutOk = false; break; }
            W = (unsigned)F.getDataLayout().getTypeStoreSize(PT);
          }
          // The clone is a private stack layout, independent of the Klass's packed
          // heap layout: only reference slots grow (4 -> 8); primitives keep their
          // natural store size (bool 1, short 2, int 4, long/double 8).  Each slot
          // is aligned to min(width, 8) atop the 8-aligned alloca, so an 8-byte
          // pointer access is always 8-aligned and never overlaps a neighbour -- no
          // misaligned access and no SROA overlapping-slice promotion failure (the
          // reason we relayout ascending rather than just widening in place).  M is
          // keyed by the JVM/compressed offset (how the builder addressed the field)
          // and valued by the clone offset every access is remapped onto.
          unsigned Al = W < 8 ? W : 8;
          if (Al > 1)
            Clone = (Clone + (Al - 1)) & ~(uint64_t)(Al - 1);
          M[JvmOff] = Clone;
          Clone += W;
        }
        uint64_t NewSize = (Clone + 7) & ~(uint64_t)7;

        // Given the i32 value a narrow reference store wrote, recover the wide
        // oop that produced it.  do_field_access narrows via
        //   trunc(i64->i32) <- [lshr <-] <opaque encode asm>(oop)
        // (base==NULL) or trunc <- lshr <- CreateOpaqueBaseSub(oop) (base!=NULL);
        // the encode asm carries `!yuhu.narrow_oop_encode` and its operand 0 is
        // the ptr addrspace(1).  A stored constant 0 is a compressed null -> a
        // wide null pointer.  Returns nullptr if the shape is not recognised.
        auto recoverWideOop = [&](llvm::Value *V0) -> llvm::Value * {
          llvm::SmallVector<llvm::Value *, 4> Work;
          llvm::SmallPtrSet<llvm::Value *, 8> Seen;
          Work.push_back(V0);
          while (!Work.empty()) {
            llvm::Value *V = Work.pop_back_val();
            if (!Seen.insert(V).second)
              continue;
            if (llvm::isa<llvm::ConstantPointerNull>(V) && V->getType() == AS1)
              return V;
            if (auto *CI = llvm::dyn_cast<llvm::ConstantInt>(V)) {
              if (CI->isZero())
                return llvm::ConstantPointerNull::get(AS1);
              continue;
            }
            if (auto *CB = llvm::dyn_cast<llvm::CallBase>(V)) {
              if (CB->getMetadata("yuhu.narrow_oop_encode") && CB->arg_size() >= 1) {
                llvm::Value *A = CB->getArgOperand(0);
                if (A->getType() == AS1)
                  return A;
                Work.push_back(A);
              }
              continue;
            }
            if (auto *C = llvm::dyn_cast<llvm::CastInst>(V)) {
              Work.push_back(C->getOperand(0));
              continue;
            }
            if (auto *BO = llvm::dyn_cast<llvm::BinaryOperator>(V)) {
              Work.push_back(BO->getOperand(0));
              continue;
            }
          }
          return nullptr;
        };
        // Given a narrow i32 field load, find the wide ptr addrspace(1) the
        // builder's decode_heap_oop produced from it (the inttoptr at the end of
        //   zext <- opaque lsl asm <- [add base] <- inttoptr).
        // Replacing that value with a direct wide load makes the field's SSA
        // value a relocatable pointer; the old decode scaffolding dies to ADCE.
        auto findDecodeResult = [&](llvm::LoadInst *L) -> llvm::Value * {
          llvm::SmallVector<llvm::Value *, 8> Work;
          llvm::SmallPtrSet<llvm::Value *, 16> Seen;
          Work.push_back(L);
          while (!Work.empty()) {
            llvm::Value *V = Work.pop_back_val();
            for (llvm::User *U : V->users()) {
              if (!Seen.insert(U).second)
                continue;
              if (auto *ITP = llvm::dyn_cast<llvm::IntToPtrInst>(U))
                if (ITP->getType()->getPointerAddressSpace() == 1)
                  return ITP;
              if (llvm::isa<llvm::CastInst>(U) || llvm::isa<llvm::BinaryOperator>(U) ||
                  llvm::isa<llvm::CallBase>(U))
                Work.push_back(U);
            }
          }
          return nullptr;
        };

        struct RStore { llvm::StoreInst *SI; llvm::Value *Wide; uint64_t NewOff; };
        struct RLoad  { llvm::LoadInst *LI; llvm::Value *Dec; uint64_t NewOff; };
        struct RPrim  { llvm::Instruction *AI; unsigned OpIdx; uint64_t NewOff; };
        llvm::SmallVector<RStore, 4> RStores;
        llvm::SmallVector<RLoad, 4>  RLoads;
        llvm::SmallVector<RPrim, 4>  RPrims;
        bool PlanOk = LayoutOk;
        if (PlanOk) {
          for (llvm::BasicBlock &BB : F) {
            for (llvm::Instruction &I : BB) {
              if (auto *SI = llvm::dyn_cast<llvm::StoreInst>(&I)) {
                uint64_t O = 0;
                if (!constantOffsetFromAlloca(SI->getPointerOperand(), Alloca, O))
                  continue;
                if (O < HS)
                  continue;
                auto It = M.find(O);
                if (It == M.end())
                  continue;
                if (RefJvmOffsets.count(O)) {
                  llvm::Value *W = recoverWideOop(SI->getValueOperand());
                  if (W == nullptr) { PlanOk = false; break; }
                  RStores.push_back({SI, W, It->second});
                } else if (It->second != O) {
                  RPrims.push_back({SI, 1, It->second});
                }
              } else if (auto *LI = llvm::dyn_cast<llvm::LoadInst>(&I)) {
                uint64_t O = 0;
                if (!constantOffsetFromAlloca(LI->getPointerOperand(), Alloca, O))
                  continue;
                if (O < HS)
                  continue;
                auto It = M.find(O);
                if (It == M.end())
                  continue;
                if (RefJvmOffsets.count(O)) {
                  llvm::Value *D = findDecodeResult(LI);
                  if (D == nullptr) { PlanOk = false; break; }
                  RLoads.push_back({LI, D, It->second});
                } else if (It->second != O) {
                  RPrims.push_back({LI, 0, It->second});
                }
              }
            }
            if (!PlanOk)
              break;
          }
        }
        if (PlanOk) {
          // Reference stores: a StoreInst yields no SSA value, so its users are
          // only the operands it reads -- replacement is therefore direct.  The
          // IRBuilder is positioned at R.SI, so NS is inserted immediately before
          // the old narrow store at the same program point; erasing R.SI right
          // after completes the swap.  NS needs no persistent handle: step 8
          // rediscovers the field by scanning alloca-rooted stores, not through a
          // saved pointer.  The truncate/encode-asm chain that fed R.SI loses its
          // last user here and is swept by the ADCE that runs after EA.
          for (const RStore &R : RStores) {
            llvm::IRBuilder<> B(R.SI);
            llvm::Value *Addr = B.CreateConstGEP1_64(Int8Ty, Alloca, R.NewOff, "scalar_ref");
            llvm::StoreInst *NS = B.CreateStore(R.Wide, Addr);
            NS->setAlignment(llvm::Align(8));
            R.SI->eraseFromParent();
          }
          // Reference loads: unlike a store, a load produces an SSA value that the
          // builder's decode_heap_oop chain still consumes (zext -> opaque lsl asm
          // -> inttoptr), so R.LI cannot be erased here -- it has live users.
          // The value the program actually reads is the terminating inttoptr
          // (R.Dec); redirecting its uses to the new wide load NL makes every
          // consumer read the pointer directly, and the old narrow load plus the
          // whole decode chain become dead, removed by the same ADCE pass.  Net
          // effect equals a replace, but tearing down the chain node-by-node now
          // is unnecessary and riskier than letting ADCE do it.
          for (const RLoad &R : RLoads) {
            llvm::IRBuilder<> B(R.LI);
            llvm::Value *Addr = B.CreateConstGEP1_64(Int8Ty, Alloca, R.NewOff, "scalar_ref");
            llvm::LoadInst *NL = B.CreateLoad(AS1, Addr);
            NL->setAlignment(llvm::Align(8));
            R.Dec->replaceAllUsesWith(NL);
          }
          for (const RPrim &R : RPrims) {
            llvm::IRBuilder<> B(R.AI);
            llvm::Value *Addr = B.CreateConstGEP1_64(Int8Ty, Alloca, R.NewOff, "scalar_fld");
            R.AI->setOperand(R.OpIdx, Addr);
          }
          Alloca->setAllocatedType(llvm::ArrayType::get(Int8Ty, NewSize));
          Size = NewSize;
          WidenMap = std::move(M);
          Widened = true;
          if (YuhuTraceScalarReplacement)
            errs() << "YuhuScalarStep6a: " << F.getName() << " idx=" << Idx
                   << " widened ref slots stores=" << RStores.size()
                   << " loads=" << RLoads.size() << " newsize=" << NewSize << "\n";
        } else if (YuhuTraceScalarReplacement) {
          errs() << "YuhuScalarStep6a: " << F.getName() << " idx=" << Idx
                 << " REFUSED widen (unrecoverable ref access), keeping narrow mirror\n";
        }
      }
    }
  }
  dump_stage("post_step6a");

  // 6b. Give every primitive instance field of the scalar object a defined
  //     default at creation, restoring what do_new's erased heap memset used to
  //     provide.  A field the compiled scope never writes has no reaching store,
  //     so the post-EA SROA collapses its alloca load to `undef` and the value
  //     feeding the computation (and, through step 8, the deopt mirror) is garbage
  //     -- the observed warm-syncCall +20 and the reassign_fields illegal-index
  //     abort.  Rather than fold each such read to a constant (the previous
  //     approach), emit a real store of the JVM type-zero into every primitive
  //     field, placed right after the alloca so it dominates every read.  This:
  //       * forwards the default to any read with no later store, and the real
  //         putfield value to reads that follow one -- so a field written in only
  //         one CFG branch is still correct on the unstored path (flow-sensitive,
  //         unlike a read-site fold);
  //       * gives step 8 a store to mirror, so the ObjectValue the deopt blob
  //         rebuilds has an entry per primitive field, matching the
  //         InstanceKlass::do_nonstatic_fields walk reassign_fields performs.
  //     The field set and order come from the Klass layout (ascending offset) so
  //     widths agree with that consumer.  Reference fields are skipped: their
  //     deopt mirror (Location kind, GC root claim, compressed-vs-wide encoding)
  //     is unfinished and stays on the existing refusal path.  If the mirror or
  //     Klass cannot be resolved we simply skip (defensive).
  {
    const unsigned FieldStart = oopHeaderSize();
    YuhuFieldCollector Collector;
    if (Klass *K = resolveAllocKlass(pool_idx, recorder))
      InstanceKlass::cast(K)->do_nonstatic_fields(&Collector);
    // Insert immediately after the alloca so the defaults dominate every use.
    llvm::Instruction *InitBefore = Alloca->getNextNode();
    llvm::IRBuilder<> InitB(&Entry);
    if (InitBefore != nullptr)
      InitB.SetInsertPoint(InitBefore);
    else
      InitB.SetInsertPoint(&Entry, Entry.end());
    for (const YuhuFieldInfo &Fld : Collector.Fields) {
      uint64_t Off = (uint64_t)Fld.Offset;
      // Step 6a re-lays the clone with widened (8-byte) reference slots; every
      // field -- reference *and* primitive that a widened predecessor shifted --
      // must default-init at its clone offset, not the JVM offset, so its store
      // agrees with the remapped getfield/putfield accesses and SROA slices.
      if (Widened) {
        auto WIt = WidenMap.find(Off);
        if (WIt != WidenMap.end())
          Off = WIt->second;
      }
      // Pick the LLVM storage type so it matches exactly what do_field_access
      // lowers this field's getfield/putfield to (YuhuContext::to_arrayType): a
      // primitive's integer/float width, a compressed reference as i32, or a wide
      // reference as a ptr addrspace(1).  A mismatch splits the SROA range and
      // mis-types the step 8 mirror.  When step 6a widened the reference slots
      // the field is a full oop (ptr addrspace(1)) even under +UseCompressedOops.
      llvm::Type *Ty;
      bool narrowStore = false;
      if (Fld.IsReference) {
        if (Widened || !UseCompressedOops) {
          Ty = AS1;                        // wide oop field: a ptr addrspace(1) null
        } else {
          Ty = llvm::Type::getInt32Ty(Ctx); // narrowOop; null compresses to the constant 0
          narrowStore = true;
        }
      } else {
        Ty = primitiveLLVMType(Ctx, Fld.Type);
        if (Ty == nullptr)
          continue; // unknown primitive (defensive)
      }
      uint64_t Sz = F.getDataLayout().getTypeStoreSize(Ty);
      if (Off < FieldStart || Off + Sz > Size)
        continue; // outside the field body (defensive)
      if (YuhuTraceScalarReplacement) {
        errs() << "YuhuScalarStep6b: " << F.getName() << " idx=" << Idx
               << " zero-init " << (Fld.IsReference ? "reference" : "primitive")
               << " field @" << Off << "\n";
      }
      // A reference default needs no write / pre barrier: the stored value is
      // null (nothing for a card table or SATB to note) and the object is fresh
      // and confined.  The narrow_oop_store tag is what marks the i32 store as a
      // reference mirror for step 8; a wide store is self-describing (pointer).
      llvm::Value *Addr = InitB.CreateConstGEP1_64(Int8Ty, Alloca, Off);
      llvm::StoreInst *SI =
          InitB.CreateStore(llvm::Constant::getNullValue(Ty), Addr);
      if (narrowStore)
        YuhuNarrowOopInvariant::mark_store(SI);
    }
  }
  dump_stage("post_step6b");

  // 7. Erase the slow-path allocation call.  The call is void-returning (it
  //    writes to thread->vm_result which the now-dead load read back), so it
  //    has no SSA value users.  We find it via its metadata tag.
  llvm::SmallVector<llvm::CallInst *, 2> SlowCalls;
  for (llvm::BasicBlock &BB : F) {
    for (llvm::Instruction &I : BB) {
      if (auto *CI = llvm::dyn_cast<llvm::CallInst>(&I))
        if (CI->getMetadata("yuhu.alloc_slowpath") && tagIsMine(CI, "yuhu.alloc_slowpath"))
          SlowCalls.push_back(CI);
    }
  }
  for (llvm::CallInst *CI : SlowCalls) {
    // Detach argument operands (may be inline-constant klass metadata) then
    // erase.  The exception-check that follows in the same block reads from
    // thread fields independent of this call; it becomes unreachable once
    // ADCE + SimplifyCFG remove the dead phi predecessors.
    CI->dropAllReferences();
    CI->eraseFromParent();
  }
  dump_stage("post_step7");

  // 8. M4.1: attach the object's live primitive fields as LLVM "deopt"
  //    operand-bundle entries on every deopt-capable call site so the
  //    recorder can reconstruct the object on Deoptimize / uncommon_trap.
  //    Enumeration is over stores whose pointer derives from Alloca and whose
  //    constant byte offset sits at or beyond the oop header (mark word +
  //    narrow-Klass / Klass*); self-referential oop stores were nullified in
  //    step 6 and their value operand is now a constant pointer, so the
  //    primitive-type filter below also rejects them.  Dedupe by offset --
  //    a loop-carried field is stored from multiple sites; the single mirror
  //    load we emit reads whatever SROA promotes to the top of the join, so
  //    one bundle slot per offset is correct.
  //
  //    SROA runs after us (see YuhuIRTransformer::runGCPasses order EA ->
  //    ADCE -> SROA -> DSE -> SimplifyCFG -> RS4GC) and promotes the alloca
  //    into SSA field values; our load-before-call pattern collapses to a
  //    direct SSA reference into the bundle (verified offline on the M4.1
  //    probe: bundle operand becomes `%seed` instead of a load from `%fld1`).
  //    RS4GC then preserves the "deopt" bundle alongside the new "gc-live"
  //    bundle it appends, so the flat stackmap Location array we hand to the
  //    recorder starts with M mirror slots followed by N gc-live slots; the
  //    recorder's DeoptBundle.mirror_fields carries the M partition count
  //    implicitly via its length.
  {
    struct FieldRecord {
      uint64_t Offset;
      llvm::Type *VT;
      uint8_t BT;
    };
    const unsigned HeaderSize = oopHeaderSize();
    llvm::SmallVector<FieldRecord, 8> FieldList;
    llvm::DenseSet<uint64_t> SeenOffsets;
    for (llvm::BasicBlock &BB : F) {
      for (llvm::Instruction &I : BB) {
        auto *SI = llvm::dyn_cast<llvm::StoreInst>(&I);
        if (!SI)
          continue;
        if (YuhuTraceScalarReplacement) {
          errs() << "step8 SI -> ";
          SI->print(errs());
          errs() << "\n";
        }
        uint64_t Off = 0;
        if (!constantOffsetFromAlloca(SI->getPointerOperand(), Alloca, Off))
          continue;
        if (Off < HeaderSize)
          continue;
        llvm::Type *VT = SI->getValueOperand()->getType();
        assert(VT->isIntegerTy() || VT->isFloatTy() || VT->isDoubleTy() ||
               (VT->isPointerTy() && VT->getPointerAddressSpace() == 1) ||
               SI->getMetadata("yuhu.narrow_oop_store") != nullptr, "Field should have correct type");

        uint8_t BT = basicTypeFromLLVMType(VT, SI->getMetadata("yuhu.narrow_oop_store") != nullptr);
        if (BT == (uint8_t)T_ILLEGAL)
          continue;
        if (!SeenOffsets.insert(Off).second)
          continue;
        FieldList.push_back({Off, VT, BT});
      }
    }

    // Order the mirror by ascending field offset to match the InstanceKlass::
    // do_nonstatic_fields walk that Deoptimization::reassign_fields performs at
    // deopt time: it reads ObjectValue::field_at(i) in that exact order and
    // consumes two slots per long/double.  Store-scan order is program order,
    // which need not agree, so without this the deopt path could restore a field
    // into the wrong slot (the observed values would silently land misaligned).
    std::sort(FieldList.begin(), FieldList.end(),
              [](const FieldRecord &A, const FieldRecord &B) { return A.Offset < B.Offset; });

    if (!FieldList.empty()) {
      if (YuhuTraceScalarReplacement) {
        errs() << "YuhuScalarStep8: " << F.getName() << " idx=" << Idx
               << " fields=" << FieldList.size() << "\n";
      }
      // Iterate every statepoint-tagged call.  Skipping call sites that lack
      // a DeoptBundle (leaf_call / unwind_call) is not merely defensive --
      // attaching a bundle the recorder never reads back would inflate the
      // stackmap's Location array with mirror entries no partition formula
      // accounts for, and the verifier pass in m41e2 would then flag it.
      for (llvm::BasicBlock &BB : F) {
        // Snapshot instructions first: appendDeoptBundle erases the old
        // CallInst and inserts a new one at the same position, which would
        // invalidate any iterator that steps through BB in-place.
        llvm::SmallVector<llvm::CallInst *, 8> Calls;
        for (llvm::Instruction &I : BB)
          if (auto *CI = llvm::dyn_cast<llvm::CallInst>(&I))
            Calls.push_back(CI);
        for (llvm::CallInst *CI : Calls) {
          if (CI->getParent() == nullptr)
            continue;  // already erased by a previous candidate's pass
          uint64_t SiteId = 0;
          if (!readStatepointId(CI, SiteId))
            continue;
          if (recorder->lookup_deopt_bundle(SiteId) == nullptr)
            continue;
          // Emit one load per field, right before the call.
          llvm::IRBuilder<> IRB(CI);
          llvm::SmallVector<llvm::Value *, 8> NewVals;
          NewVals.reserve(FieldList.size());
          for (const FieldRecord &FR : FieldList) {
            llvm::Value *Addr = IRB.CreateConstGEP1_64(Int8Ty, Alloca, FR.Offset);
            NewVals.push_back(IRB.CreateLoad(FR.VT, Addr));
          }
          // Pass now owns NewVals entries via the bundle; do not delete.
          (void)appendDeoptBundle(CI, NewVals);
          // Record mirror field descriptors on the DeoptBundle.  Later
          // candidates in the same compile append their own group to the same
          // list; recorder reads bundle->mirror_fields in order to partition
          // stackmap locations into [mirror ++ gc-live] and to reconstruct
          // per-object ObjectValues in m41e1.
          //
          // M4.3: the group is labelled with this candidate's Idx so several
          // scalarized objects sharing one call site stay separable, and the
          // recorder's attach is idempotent per (site, object) because distinct
          // llvm::CallInsts may carry the same statepoint id.
          GrowableArray<MirrorFieldInfo *> fields;
          for (const FieldRecord &FR : FieldList) {
            fields.append(new (Thread::current()->resource_area())
                MirrorFieldInfo((int)Idx, (int)FR.Offset, FR.BT));
          }
          if (YuhuTraceScalarReplacement) {
            const DeoptBundle *B = recorder->lookup_deopt_bundle(SiteId);
            const int already = (B != nullptr && B->mirror_fields != nullptr)
                                    ? B->mirror_fields->length() : 0;
            errs() << "YuhuScalarStep8: " << F.getName() << " idx=" << Idx
                   << " site=" << SiteId << " group=" << FieldList.size()
                   << " mirrors_before=" << already << "\n";
          }
          recorder->attach_mirror_fields(SiteId, (int)Idx, &fields);
        }
      }
    }
  }
  dump_stage("post_step8");

  if (YuhuTraceScalarReplacement) {
    errs() << "YuhuScalarReplace: " << F.getName()
           << "  replaced " << Size << "-byte allocation with alloca\n";
  }
}

// -----------------------------------------------------------------------------
// Lock elision Phase B.1/B.2.
//
// Erase the monitorenter/monitorexit runtime stub calls for a confined
// allocation.  The object stays heap-allocated (unlike scalar replacement); only
// the locking side effects are removed, which is the classic lock-elision win and
// is sound because a NoEscape object is never reachable by another thread, so its
// monitor can never be contended and its happens-before edges are vacuous.
//
// The correctness bar is deoptimization: if the frame deopts while the monitor is
// logically held, HotSpot's relock_objects() re-acquires every MonitorValue marked
// eliminated and asserts a non-eliminated owner is already locked.  If we removed
// the lock but left a bundle that claims the lock WITHOUT the eliminated bit, that
// assert trips.  Phase B.1 elided ONLY when no safepoint was reachable while the
// lock was held, so no surviving bundle claimed it.  Phase B.2 removes that
// restriction: a region that holds the monitor across a deopt-capable safepoint is
// also elided, and each such safepoint's DeoptBundle is marked via
// record_scalar_lock_owner_at_depth() so the recorder emits MonitorValue(eliminated=true).
// relock_objects() then calls ObjectSynchronizer::slow_enter to re-acquire the
// erased monitor before resuming in the interpreter, instead of asserting the
// (now unlocked) owner.  The object stays heap-allocated and the !yuhu.monitor.slot
// store survives (RS4GC does not DSE stores to allocas), so the relock reads the
// correct lock object from the frame slot.
//
// Scope is deliberately narrow and conservative:
//   * only THIS object's own lock regions are touched, identified by the region ids
//     collected from its `!yuhu.monitor.slot` stores (Rids): a monitorenter is ours if its
//     `!yuhu.lock_enter` carries one of these ids, and a monitorexit is ours if its
//     `yuhu.lock_exit` carries the SAME id (acquire_lock records the id per monitor depth
//     in the per-compile YuhuStack and release_lock mirrors it onto the exit, so a region's
//     normal and
//     exceptional exits are both attributed by rid -- never by slot, because Yuhu reuses
//     one BasicObjectLock slot per depth and a sibling lockee's calls share it).  Exits are
//     gathered by a function-wide rid scan, not by walking successors, since the exceptional
//     exit block may have no in-IR predecessor here.  A *foreign* lock (an enter or exit
//     whose id is not one of ours) reachable inside one of our regions is a nested-
//     synchronized shape.  Phase C.3b Tier 1 elides THROUGH it (skips the sibling's calls,
//     which that region's own pass erases) only when no deopt-capable safepoint survives in
//     our span -- an entirely call-free nested region; a nested region WITH a surviving
//     safepoint needs a per-monitor owner list in the DeoptBundle (Tier 2) -> refuse.  Independent
//     (disjoint) blocks over distinct objects carry distinct ids
//     and never see each other's calls, which is the C.3a case;
//   * there must be both an enter and an exit inside this compiled scope (the
//     monitorenter/monitorexit are block-structured and share the BasicObjectLock);
//   * every deopt-capable call reachable from an enter along a path that does not
//     first pass an exit has its bundle marked eliminated (Phase B.2).  "Deopt-capable"
//     is determined authoritatively by
//     reading the "statepoint-id" function-index attribute and querying the
//     recorder's CallSiteType: unwind_call (num_monitors already fudged/released to
//     0 in the bundle) and leaf_call (recorder skips add_safepoint so no OopMap or
//     deopt handler at this PC) are safe; vm_call, safepoint_poll, java_call,
//     deopt_call and inlinee_call can trigger a relock_objects that asserts the
//     erased monitor was held.
static bool couldDeoptHoldingMonitor(const CallBase *CB, uint64_t *SidOut = nullptr) {
  if (const Function *Cal = CB->getCalledFunction()) {
    StringRef N = Cal->getName();
    // llvm.* intrinsics (lifetimes, memintrinsics) are not Yuhu-tracked call
    // sites: they carry no statepoint-id and cannot trigger a deopt.
    if (N.starts_with("llvm."))
      return false;
  }
  // Authoritative determination: read the "statepoint-id" function-index attribute
  // that call_vm / safepoint_poll / check_null / java_call / go_unwind emission sites
  // attach to every deopt-capable call, then look up the recorder's CallSiteType.
  // A call without the attribute is a pure helper (InlineAsm encode, unregistered
  // computation) that cannot trigger a deopt at this PC.
  if (!CB->getAttributes().hasFnAttr("statepoint-id"))
    return false;
  StringRef SID = CB->getAttributes()
                      .getAttributeAtIndex(AttributeList::FunctionIndex,
                                           "statepoint-id")
                      .getValueAsString();
  long long V = 0;
  if (SID.getAsInteger(10, V))
    return false;
  CallSiteType CST = YuhuDebugInformationRecorder::get()
      ->get_call_site_type_by_statepoint_id(static_cast<uint64_t>(V));
  // unwind_call: the enter site's check_pending_exception fudges num_monitors(-1)
  // before the bundle is registered, and release_lock decrements before its call.
  // The bundle at an unwind_call describes zero held monitors -> relock_objects
  // never re-acquires, so this is not a hazard.
  if (CST == CallSiteType::unwind_call)
    return false;
  // leaf_call: the recorder skips add_safepoint / end_safepoint for leaf_call, so
  // no OopMap and no deopt handler is reachable at the call's return PC.  LLVM
  // wraps it in a gc.statepoint (the frame is GC-stoppable for register
  // allocation), but the runtime deopt path cannot be entered at that PC ->
  // relock_objects is never consulted with the monitor held.  Safe to elide past.
  if (CST == CallSiteType::leaf_call)
    return false;
  // vm_call / safepoint_poll / java_call / deopt_call / inlinee_call: can trigger
  // a deopt with the monitor logically held -> Phase B.2 marks this bundle eliminated.
  if (SidOut)
    *SidOut = static_cast<uint64_t>(V);
  return true;
}

// Phase C.3b Tier 2: one structure per synchronized block (region) of an anchor.  A lockee
// may own several regions (re-entrant / multiple blocks), each with its OWN monitor depth and
// its OWN set of held safepoints, so the data is kept per region and never aggregated.
//   Rid   -- the region id stamped on the enter/monitor.slot/exit tags (acquire_lock mints one
//            per monitorenter); identifies which enter/exit calls belong to this block.
//   Depth -- this region's monitor nesting depth (operand 1 of the tag, == num_monitors() at
//            acquire time, 0 = outermost).  The owner is bound at THIS depth, not a max.
//   Sids  -- every deopt-capable safepoint reachable while this monitor is held, INCLUDING
//            those nested inside a deeper child region (this monitor is held across them too).
struct LockRegion {
  unsigned Rid = 0;
  unsigned Depth = 0;
  SmallVector<uint64_t, 4> Sids;
};

static bool elideLocksForAnchor(Function &F,
                                const SmallVectorImpl<unsigned> &Rids,
                                const SmallVectorImpl<unsigned> &Deps,
                                SmallVectorImpl<LockRegion> *RegionsOut) {
  // (1) This object's regions are exactly those named by Rids, collected from its
  //     monitor-slot stores in classifyAllocation.  Both the monitorenter stub call and
  //     every matching monitorexit (the normal one AND the exceptional one, which lives in
  //     a different, same-slot-reused handler block) carry the SAME region id -- minted by
  //     acquire_lock and mirrored onto the exit by release_lock through the YuhuState depth
  //     array.  So a region's calls are attributed purely by rid, and the exits are found by
  //     a function-wide scan -- NOT by walking successors -- because the javac exceptional
  //     monitorexit block can have no in-IR predecessor at this stage yet must still be
  //     erased.  Dropping the old whole-function "every monitor slot writes this anchor"
  //     veto is what makes an independent second lockee elidable (Phase C.3a).
  //
  //     Phase C.3b Tier 2: Deps[i] is Rids[i]'s monitor nesting depth (operand 1 of the
  //     yuhu.monitor.slot tag, stamped by acquire_lock from num_monitors()).  Depth is a
  //     PER-REGION property: one lockee may be re-acquired at several depths (the legal shape
  //     synchronized(a){ synchronized(b){ synchronized(a){} } } gives a at depths 0 AND 2 with
  //     b at depth 1), so there is no single "anchor depth" and no max over Deps.  Each region
  //     is attributed / bound at its OWN tagged depth, read per-enter below (tagDepth).
  if (Rids.empty())
    return false;  // Phase A flagged it, but no named monitor region is present

  DenseSet<unsigned> RidSet(Rids.begin(), Rids.end());
  auto tagRid = [](const llvm::Instruction *I, const char *Tag) -> int {
    jint R = -1;
    if (readIntMetadataOp(I, Tag, 0, R) && R >= 0)
      return (int)R;
    return -1;  // a call stamped before the region id existed -> unattributable
  };
  // Phase C.3b Tier 2: operand 1 of the same tag is the monitor depth.  An enter/exit for one
  // of OUR rids carries it too; a pre-depth tag reads back as 0 (the only meaning it could
  // have).  Read per call so the walk can compare a foreign sibling's depth against ours.
  auto tagDepth = [](const llvm::Instruction *I, const char *Tag) -> unsigned {
    jint D = 0;
    if (readIntMetadataOp(I, Tag, 1, D) && D > 0)
      return (unsigned)D;
    return 0;
  };

  SmallPtrSet<CallBase *, 8> Enters;
  SmallPtrSet<CallBase *, 8> Exits;
  for (llvm::Instruction &I : instructions(F)) {
    auto *CB = dyn_cast<CallBase>(&I);
    if (CB == nullptr)
      continue;
    if (CB->getMetadata("yuhu.lock_enter")) {
      int R = tagRid(CB, "yuhu.lock_enter");
      if (R >= 0 && RidSet.count((unsigned)R))
        Enters.insert(CB);
    } else if (CB->getMetadata("yuhu.lock_exit")) {
      int R = tagRid(CB, "yuhu.lock_exit");
      if (R >= 0 && RidSet.count((unsigned)R))
        Exits.insert(CB);
    }
  }
  if (Enters.empty() || Exits.empty())
    return false;  // no monitorenter/monitorexit pair carries this object's region ids

  // (2)+(3) Region walk: attribute safepoints PER REGION (per enter / per rid).  Forward from
  //     each enter along real successors, stopping where one of OUR exits sits (past it this
  //     lock is released).  A foreign enter DEEPER than this region (FD > Ed) is a nested child:
  //     its own elision pass erases its calls, so we skip the enter/exit instruction but KEEP
  //     walking its body -- this monitor stays held across the child's safepoints, so they go
  //     into THIS region's Sids and the child's into the child's.  A foreign enter/exit at our
  //     depth or shallower (FD <= Ed) is a sibling/enclosing boundary, outside our span -> stop.
  //     Each region carries its OWN tagged depth (Ed), which is the position its owner is bound
  //     at in the shared bundle; a bundle held by several eliminated regions ends up with one
  //     owner per depth, and a depth no confined region claims is emitted live (the eliminated
  //     flag is now resolved per monitor, see bundle_monitor_eliminated_at).  Disjoint blocks
  //     never trip this: a sibling's calls carry a different rid and lie past our exit, unreached.
  for (CallBase *E : Enters) {
    const int Er = tagRid(E, "yuhu.lock_enter");  // >= 0 and in RidSet by construction
    const unsigned Ed = tagDepth(E, "yuhu.lock_enter");  // THIS region's own monitor depth (per-enter, never aggregated)
    LockRegion Region;
    Region.Rid = (Er >= 0) ? (unsigned)Er : 0u;
    Region.Depth = Ed;
    DenseSet<uint64_t> RegionSeen;
    BasicBlock *StartBB = E->getParent();
    SmallVector<BasicBlock *, 8> Work;
    SmallPtrSet<const BasicBlock *, 16> Visited;
    Work.push_back(StartBB);
    bool ReachedExit = false;
    while (!Work.empty()) {
      BasicBlock *BB = Work.pop_back_val();
      if (!Visited.insert(BB).second)
        continue;
      bool EndsHere = false;
      // The region begins AT this enter: instructions before it in the enter's own block
      // (loop bookkeeping, or a sibling region that fully precedes us on the same slot) are
      // not under this monitor, so skip them.  Any other block in the region is inside it.
      bool Started = (BB != StartBB);
      for (llvm::Instruction &I : *BB) {
        if (&I == E)
          Started = true;
        if (!Started)
          continue;
        auto *CB = dyn_cast<CallBase>(&I);
        if (CB == nullptr)
          continue;
        if (CB->getMetadata("yuhu.lock_enter")) {
          if (tagRid(CB, "yuhu.lock_enter") == Er)
            continue;  // this enter itself (or a back-edge re-reaching it)
          if (tagDepth(CB, "yuhu.lock_enter") > Ed)
            continue;  // nested child region: skip its enter call, keep walking its body (we hold across it)
          EndsHere = true;  // sibling / enclosing lock at our depth or shallower: outside our span
          break;
        }
        if (CB->getMetadata("yuhu.lock_exit")) {
          if (tagRid(CB, "yuhu.lock_exit") == Er) {
            ReachedExit = true;
            EndsHere = true;
            break;  // our own release: stop here; a sibling enter later in this block is outside us
          }
          if (tagDepth(CB, "yuhu.lock_exit") > Ed)
            continue;  // a nested child's release (its enter was skipped above); still inside our span
          // An enclosing region's release reached without our own (an exception edge that
          // bypasses our exit): past it the frame no longer holds our monitor -> stop.
          EndsHere = true;
          break;
        }
        uint64_t Sid = 0;
        if (couldDeoptHoldingMonitor(CB, &Sid) && RegionSeen.insert(Sid).second)
          Region.Sids.push_back(Sid);  // this region holds the monitor across Sid (nested children included)
      }
      if (EndsHere)
        continue;  // stop expanding at the release / sibling boundary
      for (BasicBlock *Succ : successors(BB))
        Work.push_back(Succ);
    }
    if (!ReachedExit)
      return false;  // this enter's release is not in the compiled scope -> leave it held
    if (RegionsOut)
      RegionsOut->push_back(Region);
  }

  // (4) Erase this object's attributed lock calls only -- the enters and exits matched by
  //     rid above (every region exit, including the CFG-unreachable exceptional one).
  //     A sibling lockee's calls carry different rids and stay.  Each returns void and has
  //     no users, so removal is a straight eraseFromParent.
  for (CallBase *CB : Enters)
    CB->eraseFromParent();
  for (CallBase *CB : Exits)
    CB->eraseFromParent();

  // (5) The caller reads RegionsOut: each region carries its own Depth + Sids, which drive both
  //     the per-depth eliminated/owner marking (record_scalar_lock_owner_at_depth) and the
  //     scalarization gate ("every region is safepoint-free, or all of its safepoints carry the
  //     lockee").  No flat safepoint list or count is needed any more.
  return true;
}

// Lock elision Phase C.1: erase every BasicObjectLock slot store
// (YuhuTopLevelBlock::acquire_lock's !yuhu.monitor.slot).  It runs only after
// elideLocksForAnchor has erased the monitorenter/monitorexit stub calls for a
// provably safepoint-free region, so no deopt bundle still references the lockee frame
// location (the EAM_MONITOR_FUDGE enter/exit bundles already report 0 held monitors).
// With the stub calls gone nothing reads the slot, its pointer operands become dead and
// ADCE collects them, and the object becomes a plain NoEscape candidate that
// scalarReplace can turn into an alloca -- the full lock-elision + scalarization win.
// Phase C.3a scoped this to the anchor: a method may lock several distinct objects, so
// only the stores that write THIS candidate are erased; a sibling lockee's BasicObjectLock
// store survives for its own elision turn in the driver loop below.  "Writes this candidate"
// must be the classifier's own denotation test (valueDenotesObject), not SSA identity: the
// ids in Rids were collected with exactly that test, and acquire_lock stores the interpreter
// local -- usually a phi of the anchor -- so an identity scan attributes the region, elides
// the stub calls and un-defers the candidate, then leaves the store behind for scalarReplace
// step 5 to rename onto the alloca and step 6 to assert on.
static void eraseMonitorSlotStores(Function &F, llvm::Instruction *Anchor,
                                   const DenseSet<const Value *> &Aliases) {
  SmallVector<llvm::StoreInst *, 4> Stores;
  for (llvm::Instruction &I : instructions(F))
    if (auto *SI = dyn_cast<llvm::StoreInst>(&I))
      if (SI->getMetadata("yuhu.monitor.slot") &&
          valueDenotesObject(SI->getValueOperand(), Anchor, Aliases))
        Stores.push_back(SI);
  for (llvm::StoreInst *SI : Stores)
    SI->eraseFromParent();
}

// Lock elision Phase C.2: extract the statepoint id a yuhu.slot.oop home store registers
// its object at (metadata operand 0, same shape scalarReplace's attach reads at step 1).
// Used by the elision loop's eligibility guard: a marked in-region safepoint can only
// scalarize the lockee if some home store registers the candidate at that very site,
// because the site's DeoptBundle is where attach_scalar_object will create the
// ObjectValue that the eliminated MonitorValue binds its owner to.
static bool slotOopStatepointId(const StoreInst *SI, uint64_t *SidOut) {
  const MDNode *T = SI->getMetadata("yuhu.slot.oop");
  if (T == nullptr || T->getNumOperands() < 1)
    return false;
  const auto *CAM = dyn_cast_or_null<ConstantAsMetadata>(T->getOperand(0));
  if (CAM == nullptr)
    return false;
  const auto *CI = dyn_cast<ConstantInt>(CAM->getValue());
  if (CI == nullptr)
    return false;
  *SidOut = static_cast<uint64_t>(CI->getSExtValue());
  return true;
}

} // end anonymous namespace

namespace llvm {

PreservedAnalyses YuhuEscapeAnalysisPass::run(Function &F,
                                              FunctionAnalysisManager &FAM) {
  if (F.isDeclaration())
    return PreservedAnalyses::all();

  unsigned Total = 0, NoEsc = 0, ArgEsc = 0, GlobEsc = 0;

  // Collect NoEscape+primitive allocations for the M3 transform.
  // DeferToElision: a confined-monitor object that is otherwise scalarizable (Phase
  // C.1).  It is reserved in ScalarCandidates but MUST NOT be scalar-replaced until the
  // elision pass below confirms its synchronized region is safepoint-free (it then
  // clears the flag and erases the BasicObjectLock store); otherwise it stays a heap
  // object (Phase B.1/B.2).  The final transform loop skips candidates still deferred.
  struct Candidate { Instruction *Anchor; uint64_t Size; SmallVector<const StoreInst*, 32> SlotOops; bool OopSlotHasDifferentAllocas; SlotHandoff Handoff; BarrierPlan Plan; bool SharedBarrierRegion; bool DeferToElision; };
  SmallVector<Candidate, 4> ScalarCandidates;

  // Lock elision Phase B/C: anchors of NoEscape objects whose only demotion was a
  // confined monitor, paired with the reserved ScalarCandidates index (-1 when the
  // object is not otherwise scalarizable).  elideLocksForAnchor erases the stub calls
  // for every entry; entries with a reserved index are ALSO scalarized when the region
  // turns out safepoint-free (Phase C.1).
  struct LockCand { Instruction *Anchor; int ScalarIdx; SmallVector<unsigned, 2> Rids; SmallVector<unsigned, 2> Deps; };
  SmallVector<LockCand, 4> LockCandidates;

  // Map of every frame-slot load/store in this (post-inlining) function, so the
  // walk can cross a spill -> reload hop instead of having to guess whether
  // anybody reads a slot back.
  const SlotIndex Slots = buildSlotIndex(F, F.getDataLayout());

  // Loads whose narrow word the builder materialises into an oop, so the walk can
  // recognise a reference-typed field READ as well as a reference-typed store
  // (see collectReferenceLoads).
  DenseSet<const llvm::LoadInst *> RefLoads;
  collectReferenceLoads(F, RefLoads);

  for (Instruction &I : instructions(F)) {
    MDNode *Tag = I.getMetadata("yuhu.new");
    if (!Tag)
      continue;
    ++Total;

    uint64_t Size = 0;
    SmallVector<const StoreInst*, 32> SlotOops;
    SlotHandoff Handoff;
    // M4.2: `!yuhu.new` now carries (size, klass_pool_idx).  Read size from
    // operand 0 and tolerate the legacy single-operand shape from older IR.
    if (Tag->getNumOperands() >= 1) {
      if (const auto *CAM =
              dyn_cast_or_null<ConstantAsMetadata>(Tag->getOperand(0)))
        if (const auto *CI = dyn_cast<ConstantInt>(CAM->getValue()))
          Size = CI->getZExtValue();
    }

    const char *Reason = "n/a";
    bool HasRefField = false;
    bool HasRefFieldRead = false;
    bool HasVolatileField = false;
    RefFieldFacts Facts;
    YuhuEscapeState St = classifyAllocation(&I, F.getDataLayout(), &F, Reason, HasRefField, HasRefFieldRead, HasVolatileField, SlotOops, Slots, RefLoads, Handoff, Facts);
    // A handoff the transform cannot honor has no sound rewriting: nullifying the
    // store breaks the reader, forwarding breaks whatever else shares the slot or
    // receives the pointer.  A reload that is exclusive to this object is fine --
    // step 1b forwards it -- whether or not the slot is also a registered home.
    if (St != YuhuEscapeState::GlobalEscape &&
        (Handoff.ForeignIncomer || Handoff.ReloadMerge || Handoff.ReloadCallArg ||
         Handoff.PhiForeignMerge)) {
      St = YuhuEscapeState::GlobalEscape;
      if (Handoff.ForeignIncomer)
        Reason = "frame handoff slot also holds a foreign value";
      else if (Handoff.ReloadMerge)
        Reason = "frame handoff reload merged with a foreign value";
      else if (Handoff.ReloadCallArg)
        Reason = "frame handoff reload passed to a call";
      else
        Reason = "object merged with a foreign value in a control-flow node";
    }
    switch (St) {
      case YuhuEscapeState::NoEscape:   ++NoEsc; break;
      case YuhuEscapeState::ArgEscape:  ++ArgEsc; break;
      default:                          ++GlobEsc; break;
    }

    bool primitiveOnly = !HasRefField;
    // M4: the reference-field gate.  A candidate with reference fields is scalarized only
    // once the transform can account for every one of them: nothing that mirrors a stack
    // address (a self-referential store), no access whose offset it cannot name, and an
    // erasable write barrier for the stores it is about to move onto the stack.  A read of
    // a field no write in the method covers is no longer fatal: step 6b now lays a
    // dominating default null store on every reference field the Klass declares (a narrow
    // 0 under UseCompressedOops, a wide ptr addrspace(1) null otherwise), so such a read
    // yields null instead of undef -- but only when the Klass resolves and names that
    // offset, otherwise the veto stands.  Any unmet condition and the object keeps the M3
    // verdict, i.e. it stays heap-allocated because the collector can trace its fields.
    // There is no switch for this: YuhuScalarReplacement turns the transform on and the
    // facts above decide per candidate, so a shape the mirroring cannot carry is refused
    // instead of mis-compiled.
    BarrierPlan Plan;
    const bool RefCandidate = YuhuScalarReplacement && HasRefField &&
                              St == YuhuEscapeState::NoEscape && !HasVolatileField;
    if (RefCandidate)
      analyzeBarrierRegions(F, &I, Handoff.Denotations, Plan);
    bool refFieldsOk = false;
    const char *Refusal = nullptr;
    if (RefCandidate) {
      // Retire the read-without-write veto only when step 6b will actually cover
      // every read-without-write offset with a default null store, i.e. the Klass
      // resolves and the offset is a declared reference field.  A read at an offset
      // the layout does not name keeps the veto (defensive: no store => still undef).
      bool ReadWithoutWriteStillFatal = Facts.ReadWithoutWrite;
      if (Facts.ReadWithoutWrite) {
        YuhuDebugInformationRecorder *R = YuhuDebugInformationRecorder::get();
        if (Klass *K = resolveAllocKlass(allocKlassPoolIndex(&I), R)) {
          YuhuFieldCollector Layout;
          InstanceKlass::cast(K)->do_nonstatic_fields(&Layout);
          DenseSet<int> InitRefs;
          for (const YuhuFieldInfo &FI : Layout.Fields)
            if (FI.IsReference)
              InitRefs.insert(FI.Offset);
          bool AllCovered = true;
          for (int64_t Off : Facts.ReadRefOffsets)
            if (!InitRefs.count((int)Off)) { AllCovered = false; break; }
          if (AllCovered)
            ReadWithoutWriteStillFatal = false;
        }
      }
      // A candidate whose reference fields are only READ (never written) has no
      // write-barrier region to erase, so the Plan checks must not veto it -- the
      // default null store already carries every read.  The barrier-understanding
      // checks apply only when the method actually writes a reference field.
      const bool AnyRefWrite = !Facts.WrittenRefOffsets.empty();
      if (Facts.SelfRefStore)
        Refusal = "self-referential field store";
      else if (Facts.OffsetUnresolved)
        Refusal = "reference field at an unresolved offset";
      else if (ReadWithoutWriteStillFatal)
        Refusal = "reference field read but never written";
      else if (AnyRefWrite && Plan.Regions.empty())  // a reference write needs an erasable barrier
        Refusal = "reference store has no tagged write-barrier region";
      else if (AnyRefWrite && !Plan.Understood)
        Refusal = Plan.Why;
      else
        refFieldsOk = true;
    }
    // Everything scalarization needs EXCEPT the confined-monitor veto.  (Note the
    // lock-stub call takes monitor_addr, not the anchor, so isSROAPromotable never sees a
    // lock-stub CallBase user; the !yuhu.monitor.slot store is a StoreInst user it already
    // accepts.  A +VerifyOops build DOES add a verify_oop_wrapper(anchor) CallBase user --
    // isSROAPromotable lets it through via isNonEscapingCallSite and scalarReplace erases it
    // on the candidate's alias class, at step 1.5 and again after step 5.)
    const bool ScalarBase = YuhuScalarReplacement && St == YuhuEscapeState::NoEscape &&
                            (primitiveOnly || refFieldsOk) && !HasVolatileField &&
                            isSROAPromotable(&I);
    // Lock elision Phase A/B: while the lock stub is still emitted, a confined monitor
    // keeps the object on the heap -- the BasicObjectLock slot holds a real oop the
    // runtime reads back, so scalarizing to an alloca would lock stack memory.
    bool willReplace = ScalarBase && !Handoff.LockedConfined;
    // Phase C.1 lifts that veto for a confined object that is OTHERWISE scalarizable
    // under +YuhuLockElision -- the same field-support level as the plain path
    // (primitive-only OR reference fields, now that reference-field mirrors are
    // reconstructed at deopt through Location::narrowoop / Location::oop).  The elision
    // pass below erases the stub calls and, ONLY when the region is provably safepoint-free
    // (no bundle claims the monitor), also erases the slot store and scalarizes.  A region
    // that keeps the monitor across a safepoint (Phase B.2) keeps the object on the heap.
    // Reserved now, confirmed or dropped by the elision pass via Candidate::DeferToElision.
    // willReplace and LockedScalarCandidate are mutually exclusive (they test !LockedConfined vs
    // LockedConfined), so an anchor produces at most one ScalarCandidates entry.
    const bool LockedScalarCandidate = ScalarBase && Handoff.LockedConfined && YuhuLockElision;

    if (YuhuTraceEscapeAnalysis) {
      errs() << "YuhuEscapeAnalysis: " << F.getName() << "  alloc size=" << Size
             << " -> " << escapeStateName(St);
      if (willReplace && !refFieldsOk)
        errs() << "  (primitive-only, scalar-replaced"
               << (Handoff.FollowedReload ? ", via frame handoff" : "") << ")";
      else if (willReplace)
        // Not the "scalar-replaced" wording of the primitive-only line: test_escape_ref_fields.sh
        // separates the two arms by that literal -- it requires it for the primitive-only control
        // and forbids it for every method a fact refuses -- and this line has to carry the
        // region count, which a primitive-only object has no business printing.
        errs() << "  (reference fields mirrored, scalar replacement applied, "
               << Plan.Claimed << " of " << Plan.Total
               << " write-barrier region(s) erased)";
      else if (St == YuhuEscapeState::NoEscape && !primitiveOnly && LockedScalarCandidate)
        // The reference-field facts already permit scalarization (refFieldsOk, so
        // ScalarBase held); the ONLY thing keeping the object on the heap at this line
        // is the confined lock, and the anchor is handed to the Phase C elision pass as
        // a deferred ScalarCandidates entry.  It is scalarized there if the region proves
        // safe -- the decision is pending, not negative, so this must NOT reuse the
        // "not scalarized" refusal wording (the following YuhuLockElision line reports
        // the actual elide-and-scalarize outcome).
        errs() << "  (reference fields, confined lock -- scalarization pending elision, "
               << Plan.Claimed << " of " << Plan.Total
               << (Plan.Understood ? " write-barrier region(s) erasable"
                                   : " write-barrier region(s), NOT erasable")
               << ")";
      else if (St == YuhuEscapeState::NoEscape && !primitiveOnly) {
        // Genuinely refused here: a fact vetoed the candidate, or SROA cannot promote it,
        // and there is no deferred elision path.  Even so this is the classifier's verdict,
        // not a runtime guarantee -- scalarReplace may still decline in a later step.
        errs() << "  (has reference field, not scalarized"
               << (HasRefFieldRead ? ", read as an object" : "");
        if (Refusal != nullptr)
          errs() << ", " << Refusal;
        if (Plan.Total > 0)
          errs() << ", " << Plan.Claimed << " of " << Plan.Total
                 << (Plan.Understood ? " write-barrier region(s) erasable"
                                     : " write-barrier region(s), NOT erasable");
        errs() << ")";
      }
      else if (St == YuhuEscapeState::NoEscape && HasVolatileField)
        errs() << "  (volatile field, not SROA-promotable)";
      else
        errs() << "  (" << Reason << ")";
      errs() << "\n";
    }

    // ONE entry per anchor, decided by a single disjoint predicate pair:
    //   willReplace (unlocked)   -> committed immediately (DeferToElision=false);
    //   LockedScalarCandidate (locked) -> committed DEFERRED (DeferToElision=true), rewritten only
    //                                once the elision pass below proves the region
    //                                safepoint-free; otherwise it drops back to heap.
    // Because the two are mutually exclusive on Handoff.LockedConfined, an anchor is never
    // pushed to ScalarCandidates twice, so it can never be scalarized twice below.
    const bool Defer = LockedScalarCandidate;
    if (willReplace || Defer)
      ScalarCandidates.push_back({&I, Size, SlotOops, false, Handoff, Plan, false, /*DeferToElision=*/Defer});
    // Lock elision Phase B/C: queue every confined-monitor NoEscape anchor for stub-call
    // erasure regardless.  Those with a reserved deferred slot (Defer) are ALSO scalarized
    // when the region turns out safepoint-free; the rest stay heap-allocated (B.1/B.2).
    if (YuhuLockElision && St == YuhuEscapeState::NoEscape && Handoff.LockedConfined) {
      const int SIdx = Defer ? (int)ScalarCandidates.size() - 1 : -1;
      LockCandidates.push_back({&I, SIdx, Handoff.ConfinedLockRids, Handoff.ConfinedLockDeps});
    }
  }

  // M4 step 0 guard: no two candidates may claim the same barrier region.  They cannot,
  // because the only way one region derives from two anchors is a store of one object
  // into the other's field, and that store sends the value's anchor to GlobalEscape
  // ("stored as a value into foreign memory") long before step 0 runs.  It is still
  // worth vetoing rather than trusting the argument: the erasure frees the region's
  // instructions, so a duplicated id would leave the second candidate holding dangling
  // pointers.  Same shape as the slot-sharing pass below.
  for (unsigned Idx = 0; Idx < ScalarCandidates.size(); ++Idx)
    for (unsigned NextIdx = Idx + 1; NextIdx < ScalarCandidates.size(); ++NextIdx)
      for (const BarrierRegion &R : ScalarCandidates[Idx].Plan.Regions)
        for (const BarrierRegion &S : ScalarCandidates[NextIdx].Plan.Regions)
          if (R.Id == S.Id) {
            ScalarCandidates[Idx].SharedBarrierRegion = true;
            ScalarCandidates[NextIdx].SharedBarrierRegion = true;
          }

  // If yuhu.slot.oop is derived from different allocas, then we shouldn't scalarize these oops.
  for (unsigned Idx = 0; Idx < ScalarCandidates.size(); ++Idx) {
      for (const StoreInst* SI : ScalarCandidates[Idx].SlotOops) {
          for (unsigned NextIdx = Idx + 1; NextIdx < ScalarCandidates.size(); ++NextIdx) {
              if (!llvm::is_contained(ScalarCandidates[NextIdx].SlotOops, SI))
                  continue;
              ScalarCandidates[Idx].OopSlotHasDifferentAllocas = true;
              ScalarCandidates[NextIdx].OopSlotHasDifferentAllocas = true;
          }
      }
  }

  unsigned NumOfOopSlotHasDifferentAllocas = 0;
  for (const Candidate &cand : ScalarCandidates) {
      if (cand.OopSlotHasDifferentAllocas)
          ++NumOfOopSlotHasDifferentAllocas;
  }

  if (YuhuTraceEscapeAnalysis && Total > 0) {
    errs() << "YuhuEscapeAnalysis: " << F.getName() << " summary: " << Total
           << " allocation(s) = " << NoEsc << " NoEscape" << " (OopSlotHasDifferentAllocas = "
           << NumOfOopSlotHasDifferentAllocas << "), " << ArgEsc << " ArgEscape, " << GlobEsc << " GlobalEscape\n";
  }

  // Lock elision Phase B/C: for each confined-monitor candidate, drop the
  // monitorenter/monitorexit runtime stub calls.  B.1 applied only when the region
  // held no other safepoint; B.2 extends it to regions that deopt with the monitor
  // logically held by marking those safepoints' bundles eliminated, so relock_objects
  // re-acquires the erased lock.  B leaves the object heap-allocated.  C.1 goes further:
  // when a B-elided region turns out safepoint-free (NumMarked == 0) AND the object was
  // reserved as a deferred scalar candidate, erase the BasicObjectLock slot store too and
  // un-defer it so the transform below scalarizes it -- no surviving bundle references
  // the lockee, so the erase + scalarization is deopt-safe.  A region that needed B.2
  // marking (NumMarked > 0) keeps the object on the heap (its bundle still claims the
  // monitor), which is exactly why the confirmation is gated on NumMarked == 0.
  // Runs before the early return because erasing calls/invalidating IR must mark the
  // analysis results unpreserved even for objects that never reach the transform.
  //
  // Phase C.2 lifts the NumMarked == 0 gate: when every marked in-region safepoint's
  // bundle registers the lockee as a scalar object (a yuhu.slot.oop home store exists at
  // that statepoint id, the exact sites step 1's attach_scalar_object feeds), bind the
  // eliminated MonitorValue's owner to the lockee's ObjectValue and drop the monitor-slot
  // OopMap root claim, so realloc_objects materializes the lockee and relock_objects
  // slow_enters it at deopt.  The slot store can then be erased like C.1.
  //
  // Phase C.3b Tier 2 extends this to NESTED regions: each synchronized block is one
  // LockRegion {rid, depth, sids}, and its owner is bound AT ITS OWN DEPTH via
  // record_scalar_lock_owner_at_depth.  A bundle held by several eliminated regions gets one
  // owner per depth; a depth no confined region claims (an enclosing non-escaped lock) stays
  // live and is emitted with eliminated=false, so relock_objects asserts it is already locked
  // rather than slow_entering it.  Each anchor records only its own regions, so the passes are
  // independent and order-insensitive -- no group commit.  A region that is held across a
  // safepoint but whose lockee cannot be scalarized records the heap-eliminated sentinel
  // (object stays heap, owner read from the surviving slot) -- the per-depth form of B.2.
  bool LockElided = false;
  YuhuDebugInformationRecorder *Rec = YuhuDebugInformationRecorder::get();
  const int kHeapEliminatedLockOwner = -2;  // eliminated at this depth but lockee stayed a heap object (B.2): owner from the frame slot, root claim kept
  for (LockCand &LC : LockCandidates) {
    SmallVector<LockRegion, 4> Regions;
    const bool Elided = elideLocksForAnchor(F, LC.Rids, LC.Deps, &Regions);

    // Does this anchor have a reserved, un-refused deferred scalar candidate at all?
    const bool ScalarOK = LC.ScalarIdx >= 0 &&
                          !ScalarCandidates[LC.ScalarIdx].OopSlotHasDifferentAllocas &&
                          !ScalarCandidates[LC.ScalarIdx].SharedBarrierRegion;

    // The lockee is registered as a scalar home at a statepoint exactly when scalarReplace's
    // attach predicate fires -- the shared valueDenotesObject test over this candidate's alias
    // class, the same one step 1 now uses (keep the two in sync: a site this guard counts but
    // step 1 skips would bind an eliminated MonitorValue to an ObjectValue that was never
    // created).  SlotOops itself only proves the anchor is one of the operands, so re-check
    // the stored value here (the classifier collects by reachability).
    auto lockeeRegisteredAt = [&](uint64_t Sid) -> bool {
      const DenseSet<const Value *> &CandAliases =
          ScalarCandidates[LC.ScalarIdx].Handoff.Denotations;
      for (const StoreInst *SI : ScalarCandidates[LC.ScalarIdx].SlotOops) {
        if (!valueDenotesObject(SI->getValueOperand(), LC.Anchor, CandAliases))
          continue;
        uint64_t StoreSid = 0;
        if (slotOopStatepointId(SI, &StoreSid) && StoreSid == Sid)
          return true;
      }
      return false;
    };

    bool ConfirmedScalar = false;
    bool ConfirmedScalarMarked = false;
    unsigned NumMarked = 0;
    if (Elided) {
      // "Let it go" only when EVERY region is safepoint safe: it holds no deopt-capable
      // safepoint, or every safepoint it holds -- including a nested child's, which this monitor
      // is also held across -- registers this lockee as a scalar home.  All regions of one
      // anchor share one object, so the decision is all-or-nothing per anchor (an object is
      // either scalar-replaced everywhere or heap everywhere).  lockeeRegisteredAt is reached
      // only when ScalarOK held, so LC.ScalarIdx is a valid index.
      bool AllRegionsSafe = ScalarOK;
      bool HasAnySafepoint = false;
      DenseSet<uint64_t> Distinct;
      for (const LockRegion &R : Regions) {
        for (uint64_t Sid : R.Sids) {
          HasAnySafepoint = true;
          Distinct.insert(Sid);
          if (AllRegionsSafe && !lockeeRegisteredAt(Sid))
            AllRegionsSafe = false;
        }
      }
      NumMarked = static_cast<unsigned>(Distinct.size());
      // Bind each region's eliminated monitor at its OWN depth: the anchor's ObjectValue when
      // scalarizing, else the heap-eliminated sentinel (per-depth B.2).  A region with no
      // safepoint records nothing (pure B.1/C.1).
      const int Owner = AllRegionsSafe ? LC.ScalarIdx : kHeapEliminatedLockOwner;
      for (const LockRegion &R : Regions)
        for (uint64_t Sid : R.Sids)
          Rec->record_scalar_lock_owner_at_depth(Sid, (int)R.Depth, Owner);
      // Erase the BasicObjectLock store + un-defer only when every region is safe; the object
      // then scalar-replaces and realloc_objects materializes the lockee at deopt.
      if (AllRegionsSafe) {
        eraseMonitorSlotStores(F, LC.Anchor,
                               ScalarCandidates[LC.ScalarIdx].Handoff.Denotations);
        ScalarCandidates[LC.ScalarIdx].DeferToElision = false;
        if (HasAnySafepoint)
          ConfirmedScalarMarked = true;
        else
          ConfirmedScalar = true;
      }
    }
    if (YuhuTraceLockElision) {
      errs() << "YuhuLockElision: " << F.getName() << "  ";
      if (!Elided)
        errs() << "retained the lock (no matched enter/exit pair, or unbalanced scope)";
      else if (ConfirmedScalar)
        errs() << "elided a confined monitor lock and scalarized the object (safepoint-free region: Phase C.1)";
      else if (ConfirmedScalarMarked)
        // More than one region bound here means a NESTED shape elided across a surviving
        // safepoint (Phase C.3b Tier 2); a single region is the plain across-safepoint C.2.
        errs() << "elided a confined monitor lock and scalarized the object across " << NumMarked
               << " safepoint(s) (Phase " << (Regions.size() > 1 ? "C.3b nested" : "C.2") << ")";
      else if (NumMarked == 0)
        errs() << "elided a confined monitor lock (safepoint-free region)";
      else
        errs() << "elided a confined monitor lock (" << NumMarked
               << " safepoint(s) marked eliminated)";
      errs() << "\n";
    }
    if (Elided)
      LockElided = true;
  }

  // Only run the transform when at least one candidate will actually be scalar-replaced
  // (not refused for slot sharing, not refused for a shared barrier region, not still
  // deferred to an elision that did not confirm, and not refused by the commit-gate
  // backstop below), or when some lock was elided above.  Compute WillCommit for every
  // candidate in this single pass so the decision here and the transform loop agree.
  bool AnyScalarWillRun = false;
  SmallVector<bool, 4> WillCommit(ScalarCandidates.size(), false);
  for (unsigned Idx = 0; Idx < ScalarCandidates.size(); ++Idx) {
    const Candidate &C = ScalarCandidates[Idx];
    if (C.OopSlotHasDifferentAllocas || C.SharedBarrierRegion || C.DeferToElision)
      continue;
    // Backstop: an object still passed to a call the transform cannot erase would
    // leave its headerless stack alloca live into RS4GC (no AllocaInst case in
    // findBaseDefiningValue).  classifyAllocation normally already grades this
    // ArgEscape; this catches any residual path (e.g. a nested phi chain the
    // single forward pass reached out of order).
    if (anchorReachesSurvivingCall(C.Anchor)) {
      if (YuhuTraceEscapeAnalysis)
        errs() << "Yuhu EA: scalar replacement refused for " << F.getName()
               << " -- object still live at a surviving call (alias re-scan)\n";
      continue;
    }
    WillCommit[Idx] = true;
    AnyScalarWillRun = true;
  }
  if (!AnyScalarWillRun && !LockElided)
    return PreservedAnalyses::all();

  // M3 scalar-replacement transform: rewrite each candidate from a heap
  // allocation into a stack alloca + SROA.  See the plan file and the
  // YuhuScalarReplacement flag description for the full contract.
  // Idx keeps per-candidate IR dumps distinct when a method has several
  // scalarizable allocations (otherwise every dump overwrites the last).
  for (unsigned Idx = 0; Idx < ScalarCandidates.size(); ++Idx)
      if (WillCommit[Idx])
          scalarReplace(ScalarCandidates[Idx].Anchor, ScalarCandidates[Idx].Size, F, Idx,
                        ScalarCandidates[Idx].Handoff, ScalarCandidates[Idx].Plan);

  return PreservedAnalyses::none();
}

} // end namespace llvm
