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
#include "oops/oop.hpp"          // oopDesc::mark_offset_in_bytes, klass_offset_in_bytes
#include "memory/universe.hpp"    // UseCompressedClassPointers
#include "utilities/globalDefinitions.hpp" // BasicType (T_INT/T_LONG/...) and sizeof(narrowKlass)
#include "runtime/thread.hpp"     // Thread::current()->resource_area()
#include "memory/resourceArea.hpp" // ResourceObj / ResourceMark

// Raw LLVM headers stay after every HotSpot include (house rule documented in
// yuhuInvariants.cpp): a raw LLVM header pulls <cassert> and would clobber
// HotSpot's two-argument assert() used by the ci/*.hpp headers reached above.
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/BasicBlock.h"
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

#include <string>
#include <system_error>
#include <utility>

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

// True for the nodes a GC write barrier stamped `yuhu.write_barrier` with: the
// address arithmetic that turns a reference field's address into its card-table
// entry (ptrtoint -> lshr card_shift -> gep off byte_map_base) or, for G1, into
// the region-crossing test and the remembered-set card index (ptrtoint -> xor ->
// lshr).  Like the narrowOop encode asm, this is bookkeeping *about* the object,
// not a use of it: nothing is handed to code outside the method, and the only
// value that reaches memory is a constant card age written to the card table, and
// the queue-full leaf call's argument is that card address, not the object.
// Without the stamp the walk's conservative default graded every reference
// putfield as "unrecognized use of the object" -> GlobalEscape (Serial / Parallel),
// or ArgEscape from the G1 runtime call, hiding the reference-field verdict it had
// just earned.  Emission side: mark_barrier_inst in yuhuBuilder.cpp, which leaves
// the barrier's field load and card stores untagged on purpose so they keep being
// graded -- the SATB pre barrier's load is a real reference read, and a store of
// the object must stay visible.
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
  // Informational: at least one reload was followed (used by the trace output).
  bool FollowedReload = false;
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
YuhuEscapeState classifyAllocation(const Value *Anchor, const llvm::DataLayout &DL,
                                   const Function *F, const char *&Reason,
                                   bool &Out_HasRefField, bool &Out_HasRefFieldRead,
                                   bool &Out_HasVolatileField,
                                   SmallVector<const StoreInst*, 32> &Slot_Oops,
                                   const SlotIndex &Slots,
                                   const DenseSet<const llvm::LoadInst *> &RefLoads,
                                   SlotHandoff &Out_Handoff) {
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
  bool SawCallArg = false;

  while (!Work.empty()) {
    const User *U = Work.pop_back_val();
    if (!Visited.insert(U).second)
      continue;

    // Transparent address arithmetic and same-method containers: the object has
    // not escaped yet, but we must keep following where the derived value goes.
    // A write barrier's card/region arithmetic is transparent for the same reason
    // (isBarrierInst); its own stores, loads and calls are still graded below.
    if (isa<PHINode>(U) || isa<SelectInst>(U) || isa<BitCastInst>(U) ||
        isa<AddrSpaceCastInst>(U) || isa<GetElementPtrInst>(U) ||
        isa<PtrToIntInst>(U) || isa<IntToPtrInst>(U) || isBarrierInst(U)) {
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
      bool ValIsObject = (Val == Anchor) || derivesFrom(Anchor, Val, &Aliases) ||
                         Aliases.count(Val);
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
            // keep the recorded spill and let the runtime-call post-pass below grade
            // the candidate (monitorenter receives the adjacent BasicObjectLock
            // address, so the object lands on ArgEscape and step 6 never runs).  If
            // the slot also carries an IR reload, forwarding would have to rewrite a
            // location the runtime still needs filled, so refuse rather than guess.
            auto Mit = Slots.find(std::make_pair(SlotBase, SlotOff));
            if (Mit != Slots.end() && !Mit->second.Loads.empty()) {
              Reason = "object held by a frame monitor slot";
              return YuhuEscapeState::GlobalEscape;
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
        if (is_ref)
          Out_HasRefField = true;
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
  // happened, otherwise the rule cannot fire.
  if (!SpilledSlots.empty()) {
    for (const llvm::Instruction &I : instructions(*F)) {
      const auto *CB = dyn_cast<CallBase>(&I);
      if (!CB)
        continue;
      // Same transparency list as the in-walk CallBase branch.
      if (CB->getMetadata("yuhu.narrow_oop_encode") ||
          CB->getMetadata("yuhu.init_confined"))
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
      if (Leak) {
        Reason = "frame slot reached by a runtime call (lock or deopt path)";
        return YuhuEscapeState::ArgEscape;
      }
    }

  }

  Reason = "confined to the method";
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
static uint8_t basicTypeFromLLVMType(llvm::Type *T) {
  if (T->isFloatTy())  return (uint8_t)T_FLOAT;
  if (T->isDoubleTy()) return (uint8_t)T_DOUBLE;
  if (T->isIntegerTy()) {
    switch (T->getIntegerBitWidth()) {
      case 1:  return (uint8_t)T_BOOLEAN;
      case 8:  return (uint8_t)T_BYTE;
      case 16: return (uint8_t)T_SHORT;
      case 32: return (uint8_t)T_INT;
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

static void scalarReplace(llvm::Instruction *Anchor, uint64_t Size, llvm::Function &F, unsigned Idx,
                          const SlotHandoff &Handoff) {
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

    // collect metadata values of yuhu.local.oop and yuhu.stack.oop tags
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
            if (SI->getValueOperand() != Alloca)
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
          // was told about (`yuhu.slot.oop`, attached before step 1), handoff slots
          // (`yuhu.return.slot`) or inlinee parameter bindings
          // (`yuhu.inlinee.arg.slot`), and in every one of those cases step 1b
          // forwarded each reload of the slot to the alloca; either way nothing reads
          // the nullified value.  A reloaded slot that a foreign value can reach, that
          // merges into a phi, or whose reload reaches a call or the outer `ret` makes
          // the driver refuse the candidate instead.  Monitor slots
          // (`yuhu.monitor.slot`) are deliberately NOT on this list: the runtime reads
          // the lockee back out of that frame location, so a locked object must never
          // be scalarized.  Tripping here means a new slot-writing channel appeared:
          // say so at compile time instead of shipping a silently
          // null-returning factory.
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
        uint64_t Off = 0;
        if (!constantOffsetFromAlloca(SI->getPointerOperand(), Alloca, Off))
          continue;
        if (Off < HeaderSize)
          continue;
        llvm::Type *VT = SI->getValueOperand()->getType();
        if (!VT->isIntegerTy() && !VT->isFloatTy() && !VT->isDoubleTy())
          continue;
        uint8_t BT = basicTypeFromLLVMType(VT);
        if (BT == (uint8_t)T_ILLEGAL)
          continue;
        if (!SeenOffsets.insert(Off).second)
          continue;
        FieldList.push_back({Off, VT, BT});
      }
    }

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

} // end anonymous namespace

namespace llvm {

PreservedAnalyses YuhuEscapeAnalysisPass::run(Function &F,
                                              FunctionAnalysisManager &FAM) {
  if (F.isDeclaration())
    return PreservedAnalyses::all();

  unsigned Total = 0, NoEsc = 0, ArgEsc = 0, GlobEsc = 0;

  // Collect NoEscape+primitive allocations for the M3 transform.
  struct Candidate { Instruction *Anchor; uint64_t Size; SmallVector<const StoreInst*, 32> SlotOops; bool OopSlotHasDifferentAllocas; SlotHandoff Handoff; };
  SmallVector<Candidate, 4> ScalarCandidates;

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
    YuhuEscapeState St = classifyAllocation(&I, F.getDataLayout(), &F, Reason, HasRefField, HasRefFieldRead, HasVolatileField, SlotOops, Slots, RefLoads, Handoff);
    // A handoff the transform cannot honor has no sound rewriting: nullifying the
    // store breaks the reader, forwarding breaks whatever else shares the slot or
    // receives the pointer.  A reload that is exclusive to this object is fine --
    // step 1b forwards it -- whether or not the slot is also a registered home.
    if (St != YuhuEscapeState::GlobalEscape &&
        (Handoff.ForeignIncomer || Handoff.ReloadMerge || Handoff.ReloadCallArg)) {
      St = YuhuEscapeState::GlobalEscape;
      if (Handoff.ForeignIncomer)
        Reason = "frame handoff slot also holds a foreign value";
      else if (Handoff.ReloadMerge)
        Reason = "frame handoff reload merged with a foreign value";
      else
        Reason = "frame handoff reload passed to a call";
    }
    switch (St) {
      case YuhuEscapeState::NoEscape:   ++NoEsc; break;
      case YuhuEscapeState::ArgEscape:  ++ArgEsc; break;
      default:                          ++GlobEsc; break;
    }

    bool primitiveOnly = !HasRefField;
    bool willReplace = YuhuScalarReplacement && St == YuhuEscapeState::NoEscape &&
                       primitiveOnly && !HasVolatileField && isSROAPromotable(&I);

    if (YuhuTraceEscapeAnalysis) {
      errs() << "YuhuEscapeAnalysis: " << F.getName() << "  alloc size=" << Size
             << " -> " << escapeStateName(St);
      if (willReplace)
        errs() << "  (primitive-only, scalar-replaced"
               << (Handoff.FollowedReload ? ", via frame handoff" : "") << ")";
      else if (St == YuhuEscapeState::NoEscape && !primitiveOnly)
        errs() << "  (has reference field, not scalarized"
               << (HasRefFieldRead ? ", read as an object" : "") << ")";
      else if (St == YuhuEscapeState::NoEscape && HasVolatileField)
        errs() << "  (volatile field, not SROA-promotable)";
      else
        errs() << "  (" << Reason << ")";
      errs() << "\n";
    }

    if (willReplace)
      ScalarCandidates.push_back({&I, Size, SlotOops, false, Handoff});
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
  for (Candidate cand : ScalarCandidates) {
      if (cand.OopSlotHasDifferentAllocas)
          ++NumOfOopSlotHasDifferentAllocas;
  }

  if (YuhuTraceEscapeAnalysis && Total > 0) {
    errs() << "YuhuEscapeAnalysis: " << F.getName() << " summary: " << Total
           << " allocation(s) = " << NoEsc << " NoEscape" << " (OopSlotHasDifferentAllocas = "
           << NumOfOopSlotHasDifferentAllocas << "), " << ArgEsc << " ArgEscape, " << GlobEsc << " GlobalEscape\n";
  }

  if (ScalarCandidates.empty() || NumOfOopSlotHasDifferentAllocas == ScalarCandidates.size())
    return PreservedAnalyses::all();

  // M3 scalar-replacement transform: rewrite each candidate from a heap
  // allocation into a stack alloca + SROA.  See the plan file and the
  // YuhuScalarReplacement flag description for the full contract.
  // Idx keeps per-candidate IR dumps distinct when a method has several
  // scalarizable allocations (otherwise every dump overwrites the last).
  for (unsigned Idx = 0; Idx < ScalarCandidates.size(); ++Idx)
      if (!ScalarCandidates[Idx].OopSlotHasDifferentAllocas)
          scalarReplace(ScalarCandidates[Idx].Anchor, ScalarCandidates[Idx].Size, F, Idx,
                        ScalarCandidates[Idx].Handoff);

  return PreservedAnalyses::none();
}

} // end namespace llvm
