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

// Raw LLVM headers stay after every HotSpot include (house rule documented in
// yuhuInvariants.cpp): a raw LLVM header pulls <cassert> and would clobber
// HotSpot's two-argument assert() used by the ci/*.hpp headers reached above.
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/raw_ostream.h"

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
bool derivesFrom(const Value *Base, const Value *V) {
  SmallVector<const Value *, 16> Work;
  Work.push_back(V);
  DenseSet<const Value *> Seen;
  while (!Work.empty()) {
    const Value *Cur = Work.pop_back_val();
    if (Cur == Base)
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

// Walk the anchor's use graph.  Returns NoEscape if the object stays fully
// confined, ArgEscape if it is only ever handed to a call, and GlobalEscape as
// soon as any leak is seen.  Reason names the first decisive escape.
YuhuEscapeState classifyAllocation(const Value *Anchor, const llvm::DataLayout &DL,
                                   const Function *F, const char *&Reason) {
  SmallVector<const User *, 32> Work;
  for (const User *U : Anchor->users())
    Work.push_back(U);

  DenseSet<const Value *> Visited;
  // Frame slots the object (or a derivation of it) was spilled into, keyed by
  // alloca base + constant byte offset.  A load from a recorded slot yields
  // the object again, so its users must join the walk: without this, a
  // spill -> reload -> putstatic publish would read as a false NoEscape.
  SmallDenseMap<const Value *, SmallDenseSet<int64_t, 4>, 4> SpilledSlots;
  bool SawCallArg = false;

  while (!Work.empty()) {
    const User *U = Work.pop_back_val();
    if (!Visited.insert(U).second)
      continue;

    // Transparent address arithmetic and same-method containers: the object has
    // not escaped yet, but we must keep following where the derived value goes.
    if (isa<PHINode>(U) || isa<SelectInst>(U) || isa<BitCastInst>(U) ||
        isa<AddrSpaceCastInst>(U) || isa<GetElementPtrInst>(U) ||
        isa<PtrToIntInst>(U) || isa<IntToPtrInst>(U)) {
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
      continue;
    }

    if (const auto *SI = dyn_cast<StoreInst>(U)) {
      const Value *Addr = SI->getPointerOperand();
      const Value *Val = SI->getValueOperand();
      bool IntoObject = derivesFrom(Anchor, Addr);
      bool ValIsObject = (Val == Anchor) || derivesFrom(Anchor, Val);
      if (ValIsObject && !IntoObject) {
        const Value *SlotBase;
        int64_t SlotOff;
        if (asFrameSlot(Addr, DL, SlotBase, SlotOff)) {
          // Decache spill into the method's own frame slot: same-method, dies
          // with the frame.  Record it so reloads are followed (see above).
          SpilledSlots[SlotBase].insert(SlotOff);
          continue;
        }
        Reason = "stored as a value into foreign memory";
        return YuhuEscapeState::GlobalEscape;
      }
      // A store whose address derives from the anchor writes INTO our object:
      // local.  (A self-referential field store stays local too.)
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
        if (A == Anchor || derivesFrom(Anchor, A)) {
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

} // end anonymous namespace

namespace llvm {

PreservedAnalyses YuhuEscapeAnalysisPass::run(Function &F,
                                              FunctionAnalysisManager &FAM) {
  if (F.isDeclaration())
    return PreservedAnalyses::all();

  unsigned Total = 0, NoEsc = 0, ArgEsc = 0, GlobEsc = 0;

  for (Instruction &I : instructions(F)) {
    MDNode *Tag = I.getMetadata("yuhu.new");
    if (!Tag)
      continue;
    ++Total;

    uint64_t Size = 0;
    if (Tag->getNumOperands() == 1) {
      if (const auto *CAM =
              dyn_cast_or_null<ConstantAsMetadata>(Tag->getOperand(0)))
        if (const auto *CI = dyn_cast<ConstantInt>(CAM->getValue()))
          Size = CI->getZExtValue();
    }

    const char *Reason = "n/a";
    YuhuEscapeState St = classifyAllocation(&I, F.getDataLayout(), &F, Reason);
    switch (St) {
      case YuhuEscapeState::NoEscape:   ++NoEsc; break;
      case YuhuEscapeState::ArgEscape:  ++ArgEsc; break;
      default:                          ++GlobEsc; break;
    }

    if (YuhuTraceEscapeAnalysis) {
      errs() << "YuhuEscapeAnalysis: " << F.getName() << "  alloc size=" << Size
             << " -> " << escapeStateName(St) << "  (" << Reason << ")\n";
    }
  }

  if (YuhuTraceEscapeAnalysis && Total > 0) {
    errs() << "YuhuEscapeAnalysis: " << F.getName() << " summary: " << Total
           << " allocation(s) = " << NoEsc << " NoEscape, " << ArgEsc
           << " ArgEscape, " << GlobEsc << " GlobalEscape\n";
  }

  // Analysis-only milestone: the IR is untouched, so everything is preserved.
  return PreservedAnalyses::all();
}

} // end namespace llvm
