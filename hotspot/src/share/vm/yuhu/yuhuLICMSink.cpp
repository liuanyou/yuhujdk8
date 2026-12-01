/*
 * Copyright (c) 2024, Yuhu Compiler Project
 * DO NOT ALTER OR REMOVE COPYRIGHT NOTICES OR THIS FILE HEADER.
 *
 * This code is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License version 2 only.
 *
 * See yuhuLICMSink.hpp for the full rationale. In short: re-materialize the
 * interior Java-oop addresses (addrspace(1) getelementptr values) that LICM /
 * IndVarSimplify hoisted into a loop preheader at each of their uses, so no
 * derived pointer is ever live across a safepoint call -- which is what stops
 * the stackmap->OopMap recorder from rooting base+offset as an exact oop.
 *
 * NB: HotSpot declares its own global ::Instruction, so every LLVM Instruction
 * reference below is spelled llvm::Instruction on purpose.
 */

#include "precompiled.hpp"
#include "yuhu/yuhuLICMSink.hpp"
#include "yuhu/yuhu_globals.hpp"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/MemorySSA.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/User.h"
#include "llvm/Support/raw_ostream.h"

using namespace llvm;

namespace {

// A derived Java-oop address: a getelementptr whose result is a pointer in the
// addrspace(1) heap segment. Such a value is always base+offset (a field or
// element address), never a legitimate object reference (which points at the
// object start).
bool isDerivedOopAddr(const Value *V) {
  const auto *GEP = dyn_cast<GetElementPtrInst>(V);
  if (GEP == nullptr)
    return false;
  const auto *PT = dyn_cast<PointerType>(GEP->getType());
  return PT != nullptr && PT->getAddressSpace() == 1;
}

// Recursively clone the derived-address sub-expression rooted at V so that a
// fresh copy sits immediately before "Before". Operands that are themselves
// derived GEPs (a chain of constant field offsets) are cloned too; every other
// operand (the exact base oop from an inttoptr, integer indices, constants) is
// a loop-invariant value that dominates the whole loop body, so it is reused
// directly and still dominates the clone. Returns nullptr only if a dependence
// cycle is detected -- a genuine varying induction pointer that cannot be
// duplicated this way -- in which case the caller leaves the original in place.
Value *cloneDerived(GetElementPtrInst *V, llvm::Instruction *Before,
                    DenseMap<GetElementPtrInst *, Value *> &Cache,
                    DenseSet<GetElementPtrInst *> &InFlight) {
  auto Hit = Cache.find(V);
  if (Hit != Cache.end())
    return Hit->second;
  if (InFlight.count(V))
    return nullptr; // cycle: refuse to materialize a varying recurrence

  InFlight.insert(V);
  GetElementPtrInst *New = cast<GetElementPtrInst>(V->clone());
  bool Ok = true;
  for (unsigned I = 0, E = New->getNumOperands(); I != E; ++I) {
    auto *Op = dyn_cast<GetElementPtrInst>(New->getOperand(I));
    if (Op == nullptr || !isDerivedOopAddr(Op))
      continue; // invariant operand: keep as-is
    Value *NO = cloneDerived(Op, Before, Cache, InFlight);
    if (NO == nullptr) {
      Ok = false;
      break;
    }
    New->setOperand(I, NO);
  }
  InFlight.erase(V);

  if (!Ok) {
    New->deleteValue();
    return nullptr;
  }
  New->insertBefore(Before->getIterator());
  Cache[V] = New;
  return New;
}

} // anonymous namespace

PreservedAnalyses YuhuSinkDerivedOopAddrPass::run(
    Loop &L, LoopAnalysisManager & /*LAM*/,
    LoopStandardAnalysisResults & /*LSAR*/, LPMUpdater & /*U*/) {

  if (!YuhuSinkDerivedOopAddr)
    return PreservedAnalyses::all();

  BasicBlock *Header = L.getHeader();
  BasicBlock *Preheader = L.getLoopPreheader();
  if (Header == nullptr || Preheader == nullptr)
    return PreservedAnalyses::all();

  // Candidate hoisted derived addresses: addrspace(1) GEPs sitting in the
  // preheader whose every use is an in-loop, non-phi instruction. Re-materializing
  // them at their uses makes each interior address local to the instruction
  // that consumes it, so it is dead across every call in the loop -- regardless
  // of whether LICM hoisted a field address or IndVarSimplify emitted a
  // %scevgep. Base-oop hoists (inttoptr / loads) and loop-variant element GEPs
  // already living in the body are deliberately not touched.
  SmallVector<GetElementPtrInst *, 8> Cands;
  for (llvm::Instruction &I : *Preheader) {
    auto *GEP = dyn_cast<GetElementPtrInst>(&I);
    if (GEP == nullptr || !isDerivedOopAddr(GEP))
      continue;
    if (GEP->use_begin() == GEP->use_end())
      continue; // already dead: nothing can root it

    bool Remat = true;
    for (User *U : GEP->users()) {
      auto *UI = dyn_cast<llvm::Instruction>(U);
      if (UI == nullptr || isa<PHINode>(UI) || !L.contains(UI->getParent())) {
        Remat = false; // phi or outside-loop use would break dominance
        break;
      }
    }
    if (Remat)
      Cands.push_back(GEP);
  }
  if (Cands.empty())
    return PreservedAnalyses::all();

  bool Changed = false;
  for (GetElementPtrInst *GEP : Cands) {
    // Snapshot the distinct consuming instructions: each receives its own copy
    // placed immediately before it, so the derived value's live range never
    // spans an intervening call.
    SmallVector<llvm::Instruction *, 4> Users;
    DenseSet<llvm::Instruction *> Seen;
    for (User *U : GEP->users()) {
      auto *UI = dyn_cast<llvm::Instruction>(U);
      if (UI != nullptr && !isa<PHINode>(UI) && Seen.insert(UI).second)
        Users.push_back(UI);
    }
    if (Users.empty())
      continue;

    // Replace uses one instruction at a time. If a clone ever fails (cycle),
    // the remaining uses still read the original, which stays valid.
    for (llvm::Instruction *UI : Users) {
      DenseMap<GetElementPtrInst *, Value *> Cache;
      DenseSet<GetElementPtrInst *> InFlight;
      Value *NV = cloneDerived(GEP, UI, Cache, InFlight);
      if (NV == nullptr)
        continue;
      UI->replaceUsesOfWith(GEP, NV);
    }

    if (GEP->use_begin() == GEP->use_end()) {
      GEP->eraseFromParent();
      Changed = true;
    }
  }

  if (!Changed)
    return PreservedAnalyses::all();

  // Control flow and every memory access are untouched: only pure address
  // arithmetic (addrspace(1) GEPs, which are not memory accesses) was
  // duplicated and each consumer's pointer operand redirected to a
  // definitionally-equal clone, so the MemorySSA dependence graph stays
  // valid.  The enclosing LoopPassManager runs with UseMemorySSA=true and
  // REQUIRES every loop pass to preserve MemorySSA (it cannot be recomputed
  // mid-LPM), so it must be listed explicitly here alongside the CFG set.
  PreservedAnalyses PA;
  PA.preserveSet<CFGAnalyses>();
  PA.preserve<MemorySSAAnalysis>();
  return PA;
}
