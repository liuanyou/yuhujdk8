/*
 * Copyright (c) 2024, Yuhu Compiler Project
 * DO NOT ALTER OR REMOVE COPYRIGHT NOTICES OR THIS FILE HEADER.
 *
 * This code is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License version 2 only.
 *
 * YuhuLICMSink - Post-LICM repair pass.
 *
 * Neutralizes one specific, unsafe class of LICM hoist: an interior Java-oop
 * address (a getelementptr in the addrspace(1) heap address space) that LICM
 * hoisted out of the loop body into the preheader.
 */

#ifndef SHARE_VM_YUHU_YUHULICMSINK_HPP
#define SHARE_VM_YUHU_YUHULICMSINK_HPP

#include "yuhu/llvmHeaders.hpp"

#include "llvm/IR/PassManager.h"
#include "llvm/Analysis/LoopAnalysisManager.h"
#include "llvm/Transforms/Scalar/LoopPassManager.h"

namespace llvm {

class Loop;
class LPMUpdater;

//===----------------------------------------------------------------------===//
//
// YuhuSinkDerivedOopAddrPass
//
// Why this exists
// ---------------
// A Java reference (an "oop") always points at the START of a heap object.
// HotSpot's JDK8 OopMap has no derived-pointer concept, and the Yuhu
// stackmap -> OopMap recorder (yuhuDebugInformationRecorder.cpp) calls
// set_oop() on every pointer location a safepoint reports, treating each as an
// EXACT object reference.
//
// Yuhu lowers a bounds-checked field / array access such as
// ArrayList.forEach's `elementData.length` as a loop-body
// `getelementptr i8, ptr addrspace(1) <array>, i64 12`. That GEP result is an
// INTERIOR address (array base + header offset), not a real object reference.
// On its own it is harmless: it is recomputed each iteration and is dead by
// the time the loop's call (the invokeinterface safepoint) runs, so it never
// enters that safepoint's root set.
//
// LICM, however, sees the GEP as loop-invariant (its base operand is invariant
// and a GEP is speculatable) and hoists it into the preheader. The interior
// address then survives the call, RS4GC keeps it via gc-live / gc.relocate,
// the backend spills it to a stack slot, and the recorder roots `base + 0xc`
// as an exact oop. Under a moving collector (G1/ZGC) the base is relocated and
// the stale interior address is never fixed up -> the GC reads a bogus object
// header and the mutator SIGSEGVs.
//
// Supporting true derived-pointer roots is the long-term fix, but it buys
// nothing here: after a safepoint a moving collector must reload the base and
// re-apply the offset anyway, which is exactly the work the non-hoisted GEP was
// already doing. The cheap, correct lever is to prevent the hoist.
//
// Rather than fork LLVM's 2900-line LICM (whose copy would collide with the
// already-linked llvm::LICMPass / LNICMPass / sinkRegion / createLICMPass /
// LoopInvariantCodeMotion symbols), this pass runs immediately after the stock
// LICMPass and re-materializes the harmful hoist: every loop-invariant
// addrspace(1) getelementptr sitting in a preheader is cloned to just before
// each of its uses and the original is erased, so no interior address ever
// spans a call. Doing it per-use (rather than moving the def into the loop
// header) is what makes it robust for large, call-rich loops -- a header
// placement would keep the interior pointer live across the intervening
// invokes and RS4GC would relocate (root) it anyway. The same construction
// neutralizes IndVarSimplify's %scevgep (verified offline: on TypeMappedAnnotation
// ::asMap it is a constant-offset `gep(base, 20)` in bci_47.preheader with a
// single load user), so IndVarSimplify can be enabled without the derived-
// pointer crash. Every other LICM transformation (scalar hoisting, load
// promotion, must-alias SROA, hoisting of the exact base oop) is left untouched.
//
// Placement: add to the LoopPassManager right after LICMPass, inside the
// YuhuLoopOptimization tier-6 group in YuhuIRTransformer::runGCPasses.
//
//===----------------------------------------------------------------------===//
class YuhuSinkDerivedOopAddrPass
    : public PassInfoMixin<YuhuSinkDerivedOopAddrPass> {
public:
  PreservedAnalyses run(Loop &L, LoopAnalysisManager &LAM,
                        LoopStandardAnalysisResults &LSAR, LPMUpdater &U);
};

} // end namespace llvm

#endif // SHARE_VM_YUHU_YUHULICMSINK_HPP
