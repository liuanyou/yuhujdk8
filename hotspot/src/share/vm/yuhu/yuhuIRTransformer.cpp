/*
 * Copyright (c) 2024, Yuhu Compiler Project
 * DO NOT ALTER OR REMOVE COPYRIGHT NOTICES OR THIS FILE HEADER.
 *
 * This code is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License version 2 only.
 */

#include "precompiled.hpp"
#include "yuhu/llvmHeaders.hpp"
#include "yuhu/yuhuIRTransformer.hpp"
#include "yuhu/yuhuInvariants.hpp"
#include "yuhu/yuhuRewriteStatepointsForGC.hpp"
#include "yuhu/yuhuLICMSink.hpp"
#include "yuhu/yuhuEscapeAnalysis.hpp"
#include "yuhu/yuhu_globals.hpp"
#include "llvm/IR/PassManager.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Passes/StandardInstrumentations.h"
#include "llvm/Transforms/Scalar/PlaceSafepoints.h"
#include "llvm/Transforms/Scalar/SimplifyCFG.h"
#include "llvm/Transforms/InstCombine/InstCombine.h"
#include "llvm/IR/Verifier.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Constants.h"
#include "llvm/Support/raw_ostream.h"
// Loop-optimization passes (used only when yuhu-comp-level == 6):
#include "llvm/Transforms/Scalar/LoopRotation.h"
#include "llvm/Transforms/Scalar/IndVarSimplify.h"
#include "llvm/Transforms/Scalar/LICM.h"
#include "llvm/Transforms/Scalar/LoopUnrollPass.h"
#include "llvm/Transforms/Scalar/LoopPassManager.h"
// Scalar-replacement passes (M3, gated on YuhuScalarReplacement):
#include "llvm/Transforms/Scalar/ADCE.h"
#include "llvm/Transforms/Scalar/SROA.h"
#include "llvm/Transforms/Scalar/DeadStoreElimination.h"

using namespace llvm;

// Returns the compilation level stored by compile_method() as a module flag,
// or CompLevel_yuhu_optimized (6) when the flag is absent (e.g., older IR
// or modules compiled before this mechanism was added).
// globalDefinitions.hpp defines: CompLevel_yuhu_fast=5, CompLevel_yuhu_optimized=6.
//static uint32_t yuhu_comp_level(const Module& M) {
//    if (auto* flag = M.getModuleFlag("yuhu-comp-level")) {
//        if (auto* val = mdconst::dyn_extract<ConstantInt>(flag)) {
//            return (uint32_t)val->getZExtValue();
//        }
//    }
//    return 6;  // safe default: apply optimized-tier passes if flag missing
//}

// GC heap references live in addrspace(1). A ptr<->integer cast on addrspace(1)
// strands the reference in an integer that RS4GC liveness cannot relocate, so it
// is only safe at the two audited boundaries: the compressed-oop encode/decode
// pair (whose shift is hidden in side-effecting inline asm) and the __oop_slot_*
// constant materialisation. Every OTHER hit is a frontend site that should
// migrate to GEP-based addressing on ptr addrspace(1). (Advisory scan only; the
// module DataLayout no longer carries a -ni marker, so this is not a
// well-formedness check -- it is a GC-escape review aid under YuhuTraceIRCompilation.)
static const unsigned GC_ADDRSPACE = 1;

static void reportNonIntegralPointerCasts(Module &M) {
    unsigned escapes = 0;
    for (Function &F : M) {
        if (F.isDeclaration()) continue;
        for (BasicBlock &BB : F) {
            for (llvm::Instruction &I : BB) {
                if (auto *PTI = dyn_cast<PtrToIntInst>(&I)) {
                    if (PTI->getPointerAddressSpace() == GC_ADDRSPACE) {
                        if (YuhuTraceIRCompilation) {
                            errs() << "Yuhu GC-escape: ptrtoint on addrspace(1) in "
                                   << F.getName() << " block " << BB.getName()
                                   << ": " << I << "\n";
                        }
                        escapes++;
                    }
                } else if (auto *ITP = dyn_cast<IntToPtrInst>(&I)) {
                    if (ITP->getAddressSpace() == GC_ADDRSPACE) {
                        if (YuhuTraceIRCompilation) {
                            errs() << "Yuhu GC-escape: inttoptr to addrspace(1) in "
                                   << F.getName() << " block " << BB.getName()
                                   << ": " << I << "\n";
                        }
                        escapes++;
                    }
                }
                // ConstantExpr forms (e.g. inttoptr (i64 ... to ptr addrspace(1)))
                // as direct operands - these the verifier would also reject
                for (Use &U : I.operands()) {
                    auto *CE = dyn_cast<ConstantExpr>(U.get());
                    if (CE == NULL) continue;
                    if (CE->getOpcode() == llvm::Instruction::IntToPtr &&
                        CE->getType()->getPointerAddressSpace() == GC_ADDRSPACE) {
                        if (YuhuTraceIRCompilation) {
                            errs() << "Yuhu GC-escape: inttoptr ConstantExpr to addrspace(1) in "
                                   << F.getName() << " block " << BB.getName()
                                   << ": " << I << "\n";
                        }
                        escapes++;
                    } else if (CE->getOpcode() == llvm::Instruction::PtrToInt &&
                               CE->getOperand(0)->getType()->getPointerAddressSpace() == GC_ADDRSPACE) {
                        if (YuhuTraceIRCompilation) {
                            errs() << "Yuhu GC-escape: ptrtoint ConstantExpr on addrspace(1) in "
                                   << F.getName() << " block " << BB.getName()
                                   << ": " << I << "\n";
                        }
                        escapes++;
                    }
                }
            }
        }
    }
    if (escapes > 0) {
        if (YuhuTraceIRCompilation) {
            errs() << "Yuhu GC-escape: " << escapes
                   << " addrspace(1) pointer cast(s) in module " << M.getName()
                   << " - review: only the opaque encode/decode and __oop_slot_* sites are audited\n";
        }
    }
}

static void saveIRToFile(Module &M) {
    std::string ir_filename = std::string("/tmp/yuhu_ir_RS4GC");

    // Iterate through all functions in the module
    for (auto &F : M.functions()) {
        if (F.isDeclaration()) continue;  // Skip declarations

        // Get the function name
        std::string func_name = F.getName().str();

        // This is the unmangled name, e.g., "java.lang.String::indexOf"
        errs() << "Processing function: " << func_name << "\n";

        ir_filename += "_" + func_name;

        break;
    }

    ir_filename += ".ll";
    // Replace invalid filename characters
    for (size_t i = 0; i < ir_filename.length(); i++) {
        if (ir_filename[i] == ':' || ir_filename[i] == '/' || ir_filename[i] == ' ') {
            ir_filename[i] = '_';
        }
    }

    std::error_code EC;
    llvm::raw_fd_ostream ir_file(ir_filename, EC, llvm::sys::fs::OF_Text);
    if (!EC) {
        // Print the entire module (not just the function) to include metadata definitions
        // This ensures metadata nodes used by llvm.read_register are properly serialized
        llvm::Module* mod = &M;
        if (mod != NULL) {
            mod->print(ir_file, nullptr);
        }
        ir_file.flush();
        tty->print_cr("Yuhu: IR written to %s (use 'opt -verify %s' to analyze)",
                      ir_filename.c_str(), ir_filename.c_str());
        tty->flush();
    } else {
        tty->print_cr("Yuhu: Failed to write IR to %s: %s",
                      ir_filename.c_str(), EC.message().c_str());
        tty->flush();
    }
}

llvm::Expected<llvm::orc::ThreadSafeModule> YuhuIRTransformer::runGCPasses(llvm::orc::ThreadSafeModule TSM,
                                       llvm::orc::MaterializationResponsibility &MR) {
    TSM.withModuleDo([](Module &M) {
        if (YuhuTraceIRCompilation) {
            errs() << "=== Running GC Passes on module: " << M.getName() << " ===\n";
        }

        // Inventory frontend-emitted GC-pointer/integer escapes BEFORE any pass
        // runs: InstCombine would fold/move them and RS4GC inserts legitimate
        // internal ptrtoint casts that would show up as false positives
        reportNonIntegralPointerCasts(M);

        // 1. 创建 PassBuilder 和 StandardInstrumentations
        PassInstrumentationCallbacks PIC;
        StandardInstrumentations SI(M.getContext(), true);
        SI.registerCallbacks(PIC);

        PassBuilder PB;

        // 2. 创建各种分析管理器（LLVM 20 的正确方式）
        LoopAnalysisManager LAM;
        FunctionAnalysisManager FAM;
        CGSCCAnalysisManager CGAM;
        ModuleAnalysisManager MAM;

        // 3. 注册分析管理器
        PB.registerLoopAnalyses(LAM);
        PB.registerFunctionAnalyses(FAM);
        PB.registerCGSCCAnalyses(CGAM);
        PB.registerModuleAnalyses(MAM);
        PB.crossRegisterProxies(LAM, FAM, CGAM, MAM);

        // 4. 创建 ModulePassManager
        ModulePassManager MPM;

        // 5. 添加 GC 相关的 Pass

        // 可选：添加清理 Pass
        FunctionPassManager FPM;

        // Tier-6 loop optimization pass group.
        //
        // Runs LoopRotate, IndVarSimplify and LICM before InstCombine/SimplifyCFG
        // so scalar cleanup folds the artifacts those passes create (e.g., the
        // preheader added by LoopRotate, the canonical-form IVs emitted by
        // IndVarSimplify), and before RS4GC so the statepoint pass sees the
        // final call structure.
        //
        // Gated on:
        //   YuhuLoopOptimization  — product flag, default OFF.
        //   yuhu_comp_level(M)==6 — module flag written by compile_method();
        //                           absent in tier-5 IR (fast tier skips this block).
        //
        // Loop passes operate on Loop objects; they are wrapped in a LoopPassManager
        // and bridged into FPM via createFunctionToLoopPassAdaptor.
        if (YuhuLoopOptimization /*&& yuhu_comp_level(M) == 6*/) {
            LoopPassManager LPM;
            // LoopRotate: converts bottom-tested bytecode loops (if_icmp; goto)
            // into top-tested form with a preheader.  LICM requires a preheader
            // to have a safe hoist destination, so Rotate must come first.
            LPM.addPass(LoopRotatePass());
            // IndVarSimplify: canonicalizes induction variables (width, sign,
            // trip-count expressions) and may materialize a Java-oop field/GEP
            // chain as a loop-invariant interior address in the preheader
            // (%scevgep = <base> + <const offset>).
            //
            // Enabled by default.  Left alone it would be unsafe: the interior
            // address stays live across the many statepoints between the
            // preheader and its use, RS4GC relocates it, and the Yuhu backend
            // roots every gc-live stackmap location as an EXACT oop (JDK8 OopMap
            // has no base+offset derived-pointer concept) -> a moving collector
            // corrupts it -> SIGSEGV.  The post-LICM YuhuSinkDerivedOopAddrPass
            // below re-materializes such addrspace(1) GEPs at their uses before
            // RS4GC runs, so no interior pointer is ever live across a call.
            // Disable only to A/B against the pre-fix pipeline.
            if (YuhuIndVarSimplify) {
                LPM.addPass(IndVarSimplifyPass());
            }
            // LICM: hoists loop-invariant loads, arithmetic, and null-check
            // calls into the preheader.  JVM bytecode field accesses inside
            // loops (e.g., this.array.length) are the primary beneficiaries.
            LPM.addPass(LICMPass(LICMOptions()));
            // Post-LICM repair: LICM also hoists loop-invariant addrspace(1)
            // getelementptr values (interior / field addresses such as the
            // elementData.length access) into the preheader.  Those are NOT
            // real oops -- a Java reference always points at an object start --
            // yet JDK8 OopMaps have no derived-pointer concept, so once such an
            // interior address is live across the loop's call RS4GC relocates it
            // and the recorder roots it as an EXACT oop, which a moving
            // collector then corrupts.  YuhuSinkDerivedOopAddrPass re-interiorizes
            // (sinks back into the loop header) exactly those hoisted GEPs,
            // leaving every other LICM transformation intact.  Gated on
            // YuhuSinkDerivedOopAddr (default ON).
            LPM.addPass(YuhuSinkDerivedOopAddrPass());
            FPM.addPass(createFunctionToLoopPassAdaptor<LoopPassManager>(
                std::move(LPM),
                /*UseMemorySSA=*/           true,
                /*UseBlockFrequencyInfo=*/  false,
                /*UseBranchProbabilityInfo=*/ false));
            // LoopUnrollPass: full unroll for constant-trip-count loops;
            // runtime unroll (peeling + interleaving) for dynamic loops at
            // default OptLevel=2.  It is a FunctionPass so it goes directly
            // in FPM after the adaptor -- this gives it the canonical loop
            // form produced by LoopRotate and the invariant-free body after
            // LICM.  InstCombine follows to fold duplicated arithmetic.
            //
            // No llvm.loop.unroll.count metadata is required: the pass uses
            // a cost model at OptLevel=2.  The only gate is that the loop
            // must not carry llvm.loop.unroll.disable metadata, which Yuhu
            // never emits.
            //
            // Statepoint ID duplication: unrolled copies of a call_vm share
            // the builder-assigned ID.  CallSiteExtractorPlugin resolves
            // patchpoint targets from machine-code placeholders (not from
            // !yuhu.call_sites), so all copies are patched correctly.
            // Deopt bundles carry the same bytecode index for every copy --
            // all copies represent the same bytecode instruction.
            FPM.addPass(LoopUnrollPass());
        }

        // Escape analysis (activity 089, Approach A).  Runs on builder-fresh IR --
        // BEFORE InstCombine/SimplifyCFG -- so every `!yuhu.*` instruction tag it depends
        // on (yuhu.new allocation anchors, yuhu.write_barrier region stamps, the
        // yuhu.slot.oop / yuhu.return.slot / yuhu.inlinee.arg.slot frame homes, and the
        // yuhu.alloc_fastpath / yuhu.alloc_slowpath side-effect markers) is still attached
        // exactly as the barrier / decacher / do_new builders emitted it.  InstCombine
        // recreates folded instructions (e.g. it merges the exception- and normal-path
        // return-slot stores into a single store of a freshly built phi) and drops those
        // tags, which is precisely what an earlier revision of EA worked around with an
        // "adopt untagged region nodes" fixpoint and what tripped the scalarReplace step-6
        // unregistered-slot assert.  Feeding EA the unoptimized IR removes the need to
        // trust builder metadata across the scalar middle-end.  M3 (YuhuScalarReplacement)
        // rewrites NoEscape allocations into stack allocas and runs ADCE/SROA/DSE to
        // promote them into SSA registers.
        if (YuhuEscapeAnalysis) {
            FPM.addPass(YuhuEscapeAnalysisPass());
            if (YuhuScalarReplacement) {
                FPM.addPass(ADCEPass());
                FPM.addPass(SROAPass(SROAOptions::ModifyCFG));
                FPM.addPass(DSEPass());
            }
        }
        // Canonicalizing scalar middle-end.  This InstCombine + SimplifyCFG pair used to
        // sit ahead of escape analysis; it is moved here so EA sees the intact builder
        // tags above, but it still runs strictly before RS4GC, which needs a folded,
        // simplified CFG.  When escape analysis is off the ordering is unchanged
        // (loop group -> InstCombine -> SimplifyCFG -> RS4GC).
        FPM.addPass(InstCombinePass());
        FPM.addPass(SimplifyCFGPass());
        // PlaceSafepointsPass inserts gc.safepoint_poll for loops,
        // then YuhuRewriteStatepointsForGC converts to gc.statepoint
//        FPM.addPass(PlaceSafepointsPass());

        MPM.addPass(createModuleToFunctionPassAdaptor(std::move(FPM)));

        // 6. 运行 Pass Manager -- the middle-end prefix on its own, and checked
        // before RS4GC runs, because RS4GC drops the builder's mark off the
        // stores it rewrites (measured on dumped IR: the encode marks survive a
        // run through this pipeline, the store marks do not).  Scanning after it
        // would find no marked store at all and report that as clean.
        MPM.run(M, MAM);

        // Observer for the narrowOop encode invariant (activity 082).  The
        // deciding check runs earlier, on a throwaway clone of the same IR, for
        // the one thing this callback cannot do: there is no ciEnv left here to
        // record a compile failure against, since this runs from inside ORC
        // materialization.  Checking the same point of the same pipeline here as
        // well is what says the clone is a faithful stand-in -- the two lines
        // disagree only if cloning or the extra pass run changed the answer.
        if (YuhuCheckNarrowOopInvariant) {
            unsigned marked = YuhuNarrowOopInvariant::count_marked_stores(M);
            unsigned violations = YuhuNarrowOopInvariant::scan(M, /*report=*/true);
            if (YuhuTraceIRCompilation) {
                errs() << "Yuhu narrowOop invariant: " << marked
                       << " reference-field store(s) seen before RS4GC in module "
                       << M.getName() << ", " << violations << " violation(s)\n";
            }
            if (violations > 0) {
                errs() << "Yuhu narrowOop invariant: " << violations
                       << " reference-field store(s) without an encode left in module "
                       << M.getName() << " after the middle-end\n";
            }
        }

        ModulePassManager rs4gc;
        rs4gc.addPass(YuhuRewriteStatepointsForGC());
        rs4gc.run(M, MAM);

        // 7. 验证 IR
        if (verifyModule(M, &errs())) {
            if (YuhuTraceIRCompilation) {
                errs() << "Module verification failed after GC passes!\n";
            }
        }

        if (YuhuDumpIRToFile) {
            saveIRToFile(M);
        }

        if (YuhuTraceIRCompilation) {
            errs() << "=== GC passes completed ===\n";
        }
    });

    return std::move(TSM);
}
