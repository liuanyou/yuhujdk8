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
//
// M3: also reports whether the object has any reference-typed own-field store
// via Out_HasRefField.  The scalar-replacement transform consumes this flag to
// exclude objects whose fields include a ptr addrspace(1) (the collector must
// still trace those references, so stack-allocation is unsafe for them).  The
// header stores (mark word = i64, klass = i64 after narrow-klass encoding) do
// NOT trigger the flag because their value types are integers.
//
// M4.3: the anchor-home guard below needs the same metadata reader that step 8
// uses; defined further down next to its other callers.
static bool readIntMetadataOp(const llvm::Instruction *I, const char *Tag,
                              unsigned Op, jint &Out);

// M4.3: a NoEscape verdict additionally requires the anchor to have a recorded
// deopt home whenever it was spilled into a frame slot -- see the anchor-home
// guard at the end of this function.  Frame-state visibility without a home is
// unreconstructable, so it degrades to ArgEscape rather than NoEscape.  The
// `!yuhu.astore_slot` / `!yuhu.astack_slot` stamps are emitted under
// YuhuEscapeAnalysis (together with `!yuhu.new` itself), while the guard itself
// only runs when YuhuScalarReplacement enables the materialization it protects.
YuhuEscapeState classifyAllocation(const Value *Anchor, const llvm::DataLayout &DL,
                                   const Function *F, const char *&Reason,
                                   bool &Out_HasRefField) {
  Out_HasRefField = false;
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
      if (IntoObject && Val->getType()->isPointerTy() &&
          Val->getType()->getPointerAddressSpace() == 1)
        Out_HasRefField = true;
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

    // M4.3 guard: anything that reached a frame slot is interpreter-visible at a
    // safepoint, so a deopt there MUST be able to materialize it again.  Step 8
    // can only do that through a recorded home: `!yuhu.astore_slot` (bytecode
    // astore, stamped in YuhuBlock::set_local) or `!yuhu.astack_slot` (inlinee
    // entry_state arg, stamped in the YuhuInlineBlock constructor and in
    // do_call's Path-B arg binding), plus a registered klass mirror in operand 1
    // of `!yuhu.new`.  A spill with no home makes step 8 skip
    // attach_scalar_object silently: the ObjectValue never enters the pool, the
    // reconstructed frame loses the object, and the first field access reads
    // whatever the decacher left there.  Refuse instead of mis-reconstructing.
    //
    // Only meaningful when the scalarizing transform is actually enabled: with
    // YuhuScalarReplacement off, EA is analysis-only, step 8 never attaches and
    // do_new deliberately records pool index -1, so applying the rule there
    // would downgrade verdicts for a flag that cannot affect correctness.
    //
    // The converse is NOT a hazard, which is why the trigger is "spilled" rather
    // than "live across a call": an anchor that survives a call purely as an SSA
    // temporary is absent from the reconstructed frame state, so the interpreter
    // recomputes it from the surviving state and nothing needs materializing.
      const llvm::Instruction *AnchorI = llvm::dyn_cast<llvm::Instruction>(Anchor);
      jint SlotAstore = -1, SlotAStack = -1, KlassPoolIdx = -1;
      readIntMetadataOp(AnchorI, "yuhu.astore_slot", 0, SlotAstore);
      readIntMetadataOp(AnchorI, "yuhu.astack_slot", 0, SlotAStack);
      readIntMetadataOp(AnchorI, "yuhu.new", 1, KlassPoolIdx);
      if (SlotAstore < 0 && SlotAStack < 0) {
        Reason = "spilled to a frame slot with no recorded anchor home "
                 "(deopt could not reconstruct it)";
        return YuhuEscapeState::ArgEscape;
      }
      if (KlassPoolIdx < 0) {
        Reason = "spilled to a frame slot without a klass mirror "
                 "(ObjectValue cannot be built)";
        return YuhuEscapeState::ArgEscape;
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
//   - Subsequent ADCE+SROA+DSE+SimplifyCFG clean up the dead allocation code.
//
// Safety: the caller guarantees the anchor is NoEscape and primitive-only.
// NoEscape means: no return, no call-arg leak, no foreign store, no
// exception-handler reach.  Primitive-only means: every own-field store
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

static void scalarReplace(llvm::Instruction *Anchor, uint64_t Size, llvm::Function &F, unsigned Idx) {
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
    if (!YuhuDumpIRToFile)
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
    if (YuhuTraceEscapeAnalysis)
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

  // 2. Replace all uses of the anchor (the %object phi or slow-path load)
  //    with the AS1 alloca directly.  No addrspacecast needed.
  Anchor->replaceAllUsesWith(Alloca);
  dump_stage("post_step2");

  // 3. Replace all uses of the fast-path allocation value.  In the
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
  dump_stage("post_step3");

  // 3b. Erase fast-path allocation side effects tagged by do_new via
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
  dump_stage("post_step3b");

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
        if (SI->getValueOperand() == Alloca)
          ValStores.push_back(SI);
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
      YuhuDebugInformationRecorder *rec = YuhuDebugInformationRecorder::get();
      if (YuhuTraceEscapeAnalysis) {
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
          if (rec->lookup_deopt_bundle(SiteId) == nullptr)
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
          if (YuhuTraceEscapeAnalysis) {
            YuhuDebugInformationRecorder *r = YuhuDebugInformationRecorder::get();
            const DeoptBundle *B = r->lookup_deopt_bundle(SiteId);
            const int already = (B != nullptr && B->mirror_fields != nullptr)
                                    ? B->mirror_fields->length() : 0;
            errs() << "YuhuScalarStep8: " << F.getName() << " idx=" << Idx
                   << " site=" << SiteId << " group=" << FieldList.size()
                   << " mirrors_before=" << already << "\n";
          }
          rec->attach_mirror_fields(SiteId, (int)Idx, &fields);
          // M4.2: read klass mirror pool index from operand 1 of `!yuhu.new`
          // and slot index from operand 0 of `!yuhu.astore_slot`.  Both are
          // instruction metadata carried verbatim across LLVM cloning passes
          // (AlwaysInliner / LoopUnroll / LoopRotate), so this works for
          // inlined-internal allocations as well as top-level ones.
          //
          // M4.3 (multi-object / multi-home): each home tag is now a flat list of
          // (i32 slot, i32 scope-pool-index) pairs, and BOTH tags are consumed.
          // Step 6 rewrote every spill store of the anchor to null, so every home
          // must be reconstructable: an object that is `astore`'d in the caller and
          // then passed as an inlinee's receiver has a home in each scope.  The old
          // "prefer astore, drop astack" rule kept only the caller's slot, and a
          // deopt whose innermost scope was the inlinee reconstructed a null
          // receiver -> NPE at the callee's first field access.  Each pair is
          // labelled with the scope that owns the slot so the recorder can pick the
          // right inline-chain entry instead of always chain[0].
          {
            jobject klass_mirror = NULL;
            int slot_index = -1;
            uint8_t slot_kind = (uint8_t)ScalarSlotKind_Local;
            if (auto *AnchorTag = Anchor->getMetadata("yuhu.new")) {
              if (AnchorTag->getNumOperands() >= 2) {
                if (auto *CAM = dyn_cast_or_null<ConstantAsMetadata>(AnchorTag->getOperand(1))) {
                  if (auto *CI = dyn_cast<ConstantInt>(CAM->getValue())) {
                    int pool_idx = (int)CI->getSExtValue();
                    klass_mirror = rec->lookup_klass_mirror(pool_idx);
                  }
                }
              }
            }
            GrowableArray<ScalarSlotBinding *> Bindings(Thread::current()->resource_area(),
                                                        4, 0, (ScalarSlotBinding *)NULL);
            auto collectHomes = [&](const char *Tag, uint8_t Kind) {
              llvm::MDNode *T = Anchor->getMetadata(Tag);
              if (T == nullptr)
                return;
              for (unsigned o = 0; o + 1 < T->getNumOperands(); o += 2) {
                auto *SlotM = dyn_cast_or_null<ConstantAsMetadata>(T->getOperand(o));
                auto *ScopeM = dyn_cast_or_null<ConstantAsMetadata>(T->getOperand(o + 1));
                if (SlotM == nullptr)
                  continue;
                auto *SlotC = dyn_cast<ConstantInt>(SlotM->getValue());
                if (SlotC == nullptr)
                  continue;
                int Slot = (int)SlotC->getSExtValue();
                int ScopeIdx = -1;
                if (ScopeM != nullptr) {
                  if (auto *ScopeC = dyn_cast<ConstantInt>(ScopeM->getValue()))
                    ScopeIdx = (int)ScopeC->getSExtValue();
                }
                bool Duplicate = false;
                for (int b = 0; b < Bindings.length(); ++b) {
                  if (Bindings.at(b)->slot_index == Slot
                      && Bindings.at(b)->scope_index == ScopeIdx) {
                    Duplicate = true;
                    break;
                  }
                }
                if (Duplicate)
                  continue;
                Bindings.append(new (Thread::current()->resource_area())
                    ScalarSlotBinding(Slot, Kind, ScopeIdx));
              }
            };
            // Local first so it stays the primary binding reported by the trace.
            collectHomes("yuhu.astore_slot", (uint8_t)ScalarSlotKind_Local);
            collectHomes("yuhu.astack_slot", (uint8_t)ScalarSlotKind_InlineeArg);
            if (Bindings.length() > 0) {
              slot_index = Bindings.at(0)->slot_index;
              slot_kind = Bindings.at(0)->slot_kind;
            }
            if (klass_mirror != NULL && slot_index >= 0) {
              if (YuhuTraceEscapeAnalysis) {
                // M4.2 (scenario 11): make the binding source observable -- a
                // Local slot is the classic `astore` shape (M4.1), InlineeArg is
                // the expression-stack / receiver shape that only the
                // `!yuhu.astack_slot` stamp can produce.  M4.3: list every home.
                errs() << "YuhuScalarStep8: " << F.getName() << " idx=" << Idx
                       << " slot=" << slot_index
                       << " kind="
                       << (slot_kind == (uint8_t)ScalarSlotKind_InlineeArg
                               ? "InlineeArg" : "Local")
                       << " homes=" << Bindings.length();
                for (int b = 0; b < Bindings.length(); ++b) {
                  errs() << " [" << Bindings.at(b)->slot_index << ":"
                         << (Bindings.at(b)->slot_kind == (uint8_t)ScalarSlotKind_InlineeArg
                                 ? "arg" : "loc")
                         << "/scope" << Bindings.at(b)->scope_index << "]";
                }
                errs() << "\n";
              }
              rec->attach_scalar_object(SiteId, (int)Idx, klass_mirror, slot_index,
                                        slot_kind, &Bindings);
            }
          }
        }
      }
    }
  }
  dump_stage("post_step8");

  if (YuhuTraceEscapeAnalysis) {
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
  struct Candidate { Instruction *Anchor; uint64_t Size; };
  SmallVector<Candidate, 4> ScalarCandidates;

  for (Instruction &I : instructions(F)) {
    MDNode *Tag = I.getMetadata("yuhu.new");
    if (!Tag)
      continue;
    ++Total;

    uint64_t Size = 0;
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
    YuhuEscapeState St = classifyAllocation(&I, F.getDataLayout(), &F, Reason, HasRefField);
    switch (St) {
      case YuhuEscapeState::NoEscape:   ++NoEsc; break;
      case YuhuEscapeState::ArgEscape:  ++ArgEsc; break;
      default:                          ++GlobEsc; break;
    }

    bool primitiveOnly = !HasRefField;
    bool willReplace = YuhuScalarReplacement && St == YuhuEscapeState::NoEscape &&
                       primitiveOnly && isSROAPromotable(&I);

    if (YuhuTraceEscapeAnalysis) {
      errs() << "YuhuEscapeAnalysis: " << F.getName() << "  alloc size=" << Size
             << " -> " << escapeStateName(St);
      if (willReplace)
        errs() << "  (primitive-only, scalar-replaced)";
      else
        errs() << "  (" << Reason << ")";
      errs() << "\n";
    }

    if (willReplace)
      ScalarCandidates.push_back({&I, Size});
  }

  if (YuhuTraceEscapeAnalysis && Total > 0) {
    errs() << "YuhuEscapeAnalysis: " << F.getName() << " summary: " << Total
           << " allocation(s) = " << NoEsc << " NoEscape, " << ArgEsc
           << " ArgEscape, " << GlobEsc << " GlobalEscape\n";
  }

  if (ScalarCandidates.empty())
    return PreservedAnalyses::all();

  // M3 scalar-replacement transform: rewrite each candidate from a heap
  // allocation into a stack alloca + SROA.  See the plan file and the
  // YuhuScalarReplacement flag description for the full contract.
  // Idx keeps per-candidate IR dumps distinct when a method has several
  // scalarizable allocations (otherwise every dump overwrites the last).
  for (unsigned Idx = 0; Idx < ScalarCandidates.size(); ++Idx)
    scalarReplace(ScalarCandidates[Idx].Anchor, ScalarCandidates[Idx].Size,
                  F, Idx);

  return PreservedAnalyses::none();
}

} // end namespace llvm
