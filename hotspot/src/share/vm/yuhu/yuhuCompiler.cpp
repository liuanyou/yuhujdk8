/*
 * Copyright (c) 1999, 2013, Oracle and/or its affiliates. All rights reserved.
 * Copyright 2008, 2009, 2010, 2011 Red Hat, Inc.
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

#include "precompiled.hpp"
#include "ci/ciEnv.hpp"
#include "ci/ciMethod.hpp"
#include "code/debugInfoRec.hpp"
#include "code/dependencies.hpp"
#include "code/exceptionHandlerTable.hpp"
#include "code/oopRecorder.hpp"
#include "compiler/abstractCompiler.hpp"
#include "compiler/oopMap.hpp"
#include "yuhu/llvmHeaders.hpp"
#include <functional>  // For std::function used in unique_ptr deleter
#include "yuhu/yuhuORCPlugins.hpp"
#include "yuhu/yuhuTracingIRCompiler.hpp"
#include "yuhu/yuhuBuilder.hpp"
#include "yuhu/yuhuCodeBuffer.hpp"
#include "yuhu/yuhuCompiler.hpp"
#include "yuhu/yuhuContext.hpp"
#include "yuhu/yuhuEntry.hpp"
#include "yuhu/yuhuFunction.hpp"
#include "yuhu/yuhuDebugInformationRecorder.hpp"
#include "yuhu/yuhuNativeWrapper.hpp"
#include "yuhu/yuhuPrologueAnalyzer.hpp"
#include "yuhu/yuhu_globals.hpp"
#include "runtime/sharedRuntime.hpp"
#include "runtime/deoptimization.hpp"
#include "utilities/debug.hpp"

#include "asm/yuhu/yuhu_macroAssembler.hpp"
#include "code/codeCache.hpp"
#include "oops/method.hpp"
#include "c1/c1_Runtime1.hpp"
#include "runtime/sharedRuntime.hpp"
#include "yuhu/yuhuIRTransformer.hpp"
#include "yuhu/yuhuInvariants.hpp"
#include "yuhu/yuhuRuntime.hpp"
#include "yuhu/yuhuInlinePlanner.hpp"

#pragma push_macro("assert")
#ifdef assert
#undef assert
#endif

#include "llvm/IR/PassManager.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Transforms/IPO/AlwaysInliner.h"
#include "llvm/Transforms/IPO/GlobalDCE.h"

#pragma pop_macro("assert")

#include <fnmatch.h>
#include <cstring>
#include <set>

using namespace llvm;

namespace {
  cl::opt<std::string>
  MCPU("mcpu");

  cl::list<std::string>
  MAttrs("mattr",
         cl::CommaSeparated);
}

struct YuhuCompiler::Impl {
    // Each thread generating IR needs its own context.  The normal
    // context is used for bytecode methods.  There is one normal context
    // per compiler thread (lazily created, reached through TLS; see
    // context() below) because llvm::LLVMContext/Module mutation during
    // IR construction is not thread safe.  The native context is used for
    // JNI methods, and is protected from multiple simultaneous accesses
    // by the adapter handler library lock.
private:
    YuhuContext* _normal_context;   // prototype: seeds triple/DataLayout
    YuhuContext* _native_context;
    // The calling compiler thread's own context (nullptr until first use).
    // Plain C++11 thread-local storage: one cell per thread, created lazily
    // by that thread in context(); no pthread key involved.
    static thread_local YuhuContext* _self_context;
    // DataLayout string applied to _normal_context's module; captured so
    // that lazily created per-thread contexts are configured identically.
    std::string _normal_data_layout;
    // The LLVM execution engine is the JIT we use to generate native
    // code.  It is thread safe, but we need to protect it with a lock
    // of our own because otherwise LLVM's lock and HotSpot's locks
    // interleave and deadlock.
    // Note: We use ORC JIT (LLVM 11+), which requires LLVM 11 or later.
    // LLVM 20 is recommended and fully supported.
private:
    Monitor*               _execution_engine_lock;
    // ORC JIT (LLVM 11+) - recommended for LLVM 20
    std::unique_ptr<llvm::orc::LLJIT> _jit;

    // Per-method back-off for LLVM-IR inlining (Path B).  If compile_method
    // ever detects an alwaysinline inlinee that LLVM failed to flatten, it
    // records the caller here so the retry skips Path B and compiles
    // normally, instead of repeating the same failing inlining decision every
    // time the method gets hot (record_failure alone leaves ciEnv::_compilable
    // at MethodCompilable, so the method stays re-queueable forever).  Keyed
    // by the caller's Method*, compared by address only (never dereferenced).
    // Guarded by its own Monitor; the set is embedded so it frees with Impl.
    Monitor*               _llvm_inline_disabled_lock;
    std::set<Method*>      _llvm_inline_disabled;

public:
    Impl() {
        // Create the lock to protect the memory manager and execution engine
        // CRITICAL: This lock must have a rank higher than CompileThread_lock (nonleaf+5)
        // to avoid deadlock detection errors. The lock is acquired in generate_native_code()
        // which is called from compile_method() that runs in a compiler thread that may
        // already hold CompileThread_lock. Therefore, this lock must be acquired AFTER
        // CompileThread_lock in the lock order, meaning it needs a higher rank.
        _execution_engine_lock = new Monitor(Mutex::nonleaf + 6, "YuhuExecutionEngineLock");
        _llvm_inline_disabled_lock = new Monitor(Mutex::nonleaf + 6, "YuhuLLVMInlineDisabledLock");

        MutexLocker locker(execution_engine_lock());

        // Make LLVM safe for multithreading
        // LLVM 20+ removed llvm_start_multithreaded() - LLVM is always multithreaded
        // No need to call it anymore
#if LLVM_VERSION_MAJOR < 20
        if (!llvm_start_multithreaded())
    fatal("llvm_start_multithreaded() failed");
#endif

        // Initialize the native target (AArch64)
        // CRITICAL: Must initialize targets before creating ExecutionEngine
#ifdef TARGET_ARCH_aarch64
        // LLVM 20+ uses LLVMInitialize*Target() instead of Initialize*Target()
#if LLVM_VERSION_MAJOR >= 20
        // Explicitly initialize AArch64 target components
        LLVMInitializeAArch64Target();
        LLVMInitializeAArch64TargetInfo();
        LLVMInitializeAArch64TargetMC();
        LLVMInitializeAArch64AsmPrinter();  // Note: No "Target" in the middle
        LLVMInitializeAArch64AsmParser();
        LLVMInitializeAArch64Disassembler();

        // Also initialize native target (may be needed for some components)
        InitializeNativeTarget();
        InitializeNativeTargetAsmPrinter();
        InitializeNativeTargetAsmParser();
#else
        InitializeAArch64Target();
  InitializeAArch64TargetInfo();
  InitializeAArch64TargetMC();
  InitializeAArch64TargetAsmPrinter();
  InitializeAArch64AsmParser();
  InitializeAArch64Disassembler();

  // Also initialize native target
  InitializeNativeTarget();
  InitializeNativeTargetAsmPrinter();
  InitializeNativeTargetAsmParser();
#endif

        // CRITICAL: Force link MCJIT and Interpreter to ensure they are available
        // This is required when using static libraries or to ensure proper linking
        LLVMLinkInMCJIT();
        LLVMLinkInInterpreter();
#else
        InitializeNativeTarget();
  InitializeNativeTargetInfo();
  InitializeNativeTargetMC();
  InitializeNativeTargetAsmPrinter();
  InitializeNativeTargetAsmParser();
  InitializeNativeTargetDisassembler();

  // Force link MCJIT and Interpreter
  LLVMLinkInMCJIT();
  LLVMLinkInInterpreter();
#endif

        // Create the two contexts which we'll use
        _normal_context = new YuhuContext("normal");
        _native_context = new YuhuContext("native");

        // ORC JIT: MemoryManager is handled internally or via MemoryMapper
        // We'll create it later if needed for CodeCache integration (stage 2)
        // For now (stage 1), we use ORC JIT's default memory management

        // Finetune LLVM for the current host CPU.
        // LLVM 15+ changed getHostCPUFeatures() signature: it now returns StringMap instead of taking a reference
#if LLVM_VERSION_MAJOR >= 15
        StringMap<bool> Features = llvm::sys::getHostCPUFeatures();
        bool gotCpuFeatures = !Features.empty();
        std::string cpu("-mcpu=" + llvm::sys::getHostCPUName().str());
#else
        StringMap<bool> Features;
  bool gotCpuFeatures = llvm::sys::getHostCPUFeatures(Features);
  std::string cpu("-mcpu=" + llvm::sys::getHostCPUName());
#endif

        std::vector<const char*> args;
        args.push_back(""); // program name
        args.push_back(cpu.c_str());

        std::string mattr("-mattr=");
        if(gotCpuFeatures){
            for(StringMap<bool>::iterator I = Features.begin(),
                        E = Features.end(); I != E; ++I){
                if(I->second){
                    std::string attr(I->first());
                    mattr+="+"+attr+",";
                }
            }
            args.push_back(mattr.c_str());
        }

        args.push_back(0);  // terminator
        cl::ParseCommandLineOptions(args.size() - 1, (char **) &args[0]);

        // Create the JIT
        std::string ErrorMsg;

        // LLVM 20+: Set DataLayout for modules BEFORE creating ExecutionEngine
        // This is critical to avoid SIGSEGV in getABITypeAlign
        // We need to create a TargetMachine to get the DataLayout
        // DataLayout handed to the modules and to LLJIT; declared here because
        // the LLJIT builder below consumes it too.
        std::string DLStr;
#if LLVM_VERSION_MAJOR >= 20
        {
            // Get target triple from module
            std::string TripleStr = _normal_context->module()->getTargetTriple();
            if (TripleStr.empty()) {
                TripleStr = llvm::sys::getDefaultTargetTriple();
            }

            // Look up target
            std::string Error;
            const llvm::Target* Target = llvm::TargetRegistry::lookupTarget(TripleStr, Error);
            if (!Target) {
                fatal(err_msg("Failed to lookup target: %s", Error.c_str()));
            }

            // Create TargetMachine to get DataLayout
            llvm::TargetOptions Options;
            llvm::Reloc::Model RM = llvm::Reloc::Model::PIC_;
            // Extract mattr string (remove "-mattr=" prefix if present)
            std::string mattrStr;
            if (gotCpuFeatures && !mattr.empty() && mattr != "-mattr=") {
                mattrStr = mattr.substr(7);  // Remove "-mattr=" prefix
            }
            std::unique_ptr<llvm::TargetMachine> TM(
                    Target->createTargetMachine(TripleStr, MCPU, mattrStr, Options, RM));

            if (TM) {
                // Get DataLayout string from TargetMachine
                const llvm::DataLayout& DL = TM->createDataLayout();
                // The module DataLayout must be EXACTLY the codegen TargetMachine's:
                // llvm::MachineFunction::init asserts Target.isCompatibleDataLayout(
                // module DL), which is a field-wise DataLayout comparison, and the
                // codegen TM is rebuilt from the triple inside LLJIT (its DataLayout
                // member is const, so it cannot be aligned to the module instead).
                //
                // Do NOT append "-ni:1" to mark addrspace(1) non-integral:
                //  * it does not satisfy the check -- parsing -ni:1 inserts a
                //    PointerSpec for AS 1 and PointerSpec::operator== compares
                //    IsNonIntegral, so module DL != TM DL and an assertions-enabled
                //    LLVM aborts on every compiled function;
                //  * it never was the guard against encode(decode(x)) folding to an
                //    identity -- that round trip folds even with -ni:1 present.  The
                //    protection is YuhuBuilder::CreateOpaqueOopShift /
                //    CreateOpaqueBaseSub, which hide the shift in side-effecting
                //    inline asm and take the ptr addrspace(1) directly, so no
                //    integer form of a GC pointer exists to be spilled unrelocated;
                //  * and as a constant inttoptr into AS 1 is poison under -ni:1, it
                //    actively endangered the __oop_slot_* globals and any branch
                //    condition they flowed into.
                // Keeping non-integrality enforced outside the DataLayout is the
                // deliberate choice here; see YuhuCheckNarrowOopInvariant for the net
                // that fails a compile instead of shipping a folded nmethod.
                std::string ModuleDL = DL.getStringRepresentation();

                // Set DataLayout for both modules BEFORE creating ExecutionEngine
                _normal_context->module()->setDataLayout(ModuleDL);
                _native_context->module()->setDataLayout(ModuleDL);
                DLStr = ModuleDL;
                _normal_data_layout = ModuleDL;

                // DEBUG: Verify DataLayout was set
                std::string verify1 = _normal_context->module()->getDataLayout().getStringRepresentation();
                std::string verify2 = _native_context->module()->getDataLayout().getStringRepresentation();
                if (verify1 != ModuleDL || verify2 != ModuleDL) {
                    fatal(err_msg("DataLayout mismatch! Expected: %s, Got normal: %s, Got native: %s",
                                  ModuleDL.c_str(), verify1.c_str(), verify2.c_str()));
                }
            }
        }
#endif

        // ========== ORC JIT 初始化 (LLVM 11+) ==========
        // Note: ORC JIT requires LLVM 11+. LLVM 20 is recommended.
        // Get target triple from module
        std::string TripleStr = _normal_context->module()->getTargetTriple();
        if (TripleStr.empty()) {
            TripleStr = llvm::sys::getDefaultTargetTriple();
        }

        // Create LLJIT with target machine builder
        auto JTMB = llvm::orc::JITTargetMachineBuilder(llvm::Triple(TripleStr))
                .setCPU(MCPU)
                .addFeatures(MAttrs);

        JTMB.addFeatures({"+reserve-x20", "+reserve-x21", "+reserve-x22", "+reserve-x23",
                          "+reserve-x24", "+reserve-x25", "+reserve-x26", "+reserve-x27", "+reserve-x28"});

        // CRITICAL: Reserve x28 (Thread*) and x12 (Method*) registers
        // This prevents LLVM from using these registers in generated code
        // Method 1: Try to set reserved registers through TargetMachine options
        llvm::TargetOptions Options;
        // TODO: Set Options to reserve specific registers if API is available

        // Create custom ObjectLinkingLayer with plugins
        auto CreateObjectLinkingLayer = [&](orc::ExecutionSession &ES, const llvm::Triple &TT) {
            auto MemMgr = std::make_unique<jitlink::InProcessMemoryManager>(sysconf(_SC_PAGESIZE));
            auto Layer = std::make_unique<orc::ObjectLinkingLayer>(ES, std::move(MemMgr));

            // Add GOTAndPLTHandlerPlugin to fix edge before we patch
//    Layer->addPlugin(std::make_unique<GOTAndPLTHandlerPlugin>());

            // Add CallSiteExtractorPlugin to harvest the linked graph (const/data symbol
            // ranges, interior fixups, GOT entries, ADRP edges) for the nmethod builder
            Layer->addPlugin(std::make_unique<CallSiteExtractorPlugin>());

            // Add MachineCodePrinterPlugin to trace generated machine code
//    Layer->addPlugin(std::make_unique<MachineCodePrinterPlugin>());

            return Layer;
        };

        // Configure ORC JIT with custom ObjectLinkingLayer and TracingIRCompiler
        auto JITBuilder = llvm::orc::LLJITBuilder();
        // Keep LLJIT's DataLayout (used for symbol mangling) identical to the
        // module DataLayout; both are the codegen TargetMachine's own layout, so
        // MachineFunction::init's compatibility assert holds for every function.
        if (!DLStr.empty()) {
            JITBuilder.setDataLayout(llvm::DataLayout(DLStr));
        }
        auto JIT = JITBuilder
                .setJITTargetMachineBuilder(JTMB)
                .setObjectLinkingLayerCreator(CreateObjectLinkingLayer)
                .setCompileFunctionCreator(
                        [](llvm::orc::JITTargetMachineBuilder JTMB)
                                -> llvm::Expected<std::unique_ptr<llvm::orc::IRCompileLayer::IRCompiler>> {
                            // 获取 mangling options
                            auto MO = llvm::orc::irManglingOptionsFromTargetOptions(JTMB.getOptions());

                            // 1. 创建默认的 ConcurrentIRCompiler
                            auto DefaultCompiler = std::make_unique<llvm::orc::ConcurrentIRCompiler>(std::move(JTMB));

                            // 2. 用 TracingIRCompiler 包装它
                            return std::make_unique<TracingIRCompiler>(std::move(DefaultCompiler), std::move(MO));
                        })
                .create();

        if (!JIT) {
            std::string ErrMsg;
            llvm::handleAllErrors(JIT.takeError(), [&](const llvm::ErrorInfoBase &EIB) {
                ErrMsg = EIB.message();
            });
            fatal(err_msg("Failed to create LLJIT: %s", ErrMsg.c_str()));
        }
        (*JIT)->getIRTransformLayer().setTransform(YuhuIRTransformer::runGCPasses);

        _jit = std::move(*JIT);

        // Add DynamicLibrarySearchGenerator so ORC JIT can resolve the remaining
        // undefined symbols against the current process image (libc functions reached
        // through compiler-generated libcalls, helpers exported by libjvm.dylib).
        // Symbols we want bound to a specific address are defined explicitly below
        // instead, and take precedence over this generator.
        auto &MainJD = _jit->getMainJITDylib();
        auto DLSGOrErr = llvm::orc::DynamicLibrarySearchGenerator::GetForCurrentProcess(
                _jit->getDataLayout().getGlobalPrefix());
        if (!DLSGOrErr) {
            std::string ErrMsg;
            llvm::handleAllErrors(DLSGOrErr.takeError(), [&](const llvm::ErrorInfoBase &EIB) {
                ErrMsg = EIB.message();
            });
            fatal(err_msg("Failed to create DynamicLibrarySearchGenerator: %s", ErrMsg.c_str()));
        }
        MainJD.addGenerator(std::move(*DLSGOrErr));

        // Initialize VM call RuntimeStubs
        YuhuRuntime::initialize_vm_stubs();

        llvm::orc::SymbolMap SymMap;
        auto& ES = _jit->getExecutionSession();
        SymMap[ES.intern("_yuhu.go_unwind")] =
                llvm::orc::ExecutorSymbolDef(
                        llvm::orc::ExecutorAddr::fromPtr(&YuhuRuntime::go_unwind),
                        llvm::JITSymbolFlags::Callable);
        SymMap[ES.intern("___llvm_deoptimize")] =
                llvm::orc::ExecutorSymbolDef(
                        llvm::orc::ExecutorAddr::fromPtr(YuhuRuntime::handle_deoptimization_stub()),
                        llvm::JITSymbolFlags::Callable);
        auto symErr = MainJD.define(llvm::orc::absoluteSymbols(std::move(SymMap)));
        if (symErr) {
            // handle symErr
            llvm::handleAllErrors(std::move(symErr), [](const llvm::ErrorInfoBase& EIB) {
                fatal(err_msg("Error defining symbol: %s", EIB.message().c_str()));
            });
        }

        // Add normal module to JITDylib
        // Note: ORC JIT uses ThreadSafeModule, which requires ThreadSafeContext
        // For now, we'll create a new ThreadSafeContext for each module
        // TODO: Consider reusing ThreadSafeContext if possible
        {
            auto TSCtx = std::make_unique<llvm::orc::ThreadSafeContext>(
                    std::make_unique<llvm::LLVMContext>());

            // Create ThreadSafeModule from normal module
            // Note: We need to clone the module because ThreadSafeModule takes ownership
            std::unique_ptr<llvm::Module> normal_module_clone(
                    llvm::CloneModule(*_normal_context->module()).release());
            auto TSM = llvm::orc::ThreadSafeModule(
                    std::move(normal_module_clone), *TSCtx);

            auto &JD = _jit->getMainJITDylib();
            if (auto Err = _jit->addIRModule(JD, std::move(TSM))) {
                std::string ErrMsg;
                llvm::handleAllErrors(std::move(Err), [&](const llvm::ErrorInfoBase &EIB) {
                    ErrMsg = EIB.message();
                });
                fatal(err_msg("Failed to add normal IR module: %s", ErrMsg.c_str()));
            }
        }

        // Add native module to JITDylib
        {
            auto TSCtx = std::make_unique<llvm::orc::ThreadSafeContext>(
                    std::make_unique<llvm::LLVMContext>());

            std::unique_ptr<llvm::Module> native_module_clone(
                    llvm::CloneModule(*_native_context->module()).release());
            auto TSM = llvm::orc::ThreadSafeModule(
                    std::move(native_module_clone), *TSCtx);

            auto &JD = _jit->getMainJITDylib();
            if (auto Err = _jit->addIRModule(JD, std::move(TSM))) {
                std::string ErrMsg;
                llvm::handleAllErrors(std::move(Err), [&](const llvm::ErrorInfoBase &EIB) {
                    ErrMsg = EIB.message();
                });
                fatal(err_msg("Failed to add native IR module: %s", ErrMsg.c_str()));
            }
        }
    }

    ~Impl() {
        delete _execution_engine_lock;
        delete _normal_context;
        delete _native_context;
        // _llvm_inline_disabled is an embedded std::set and frees itself.
        delete _llvm_inline_disabled_lock;
    }

    YuhuContext* context() const {
        if (JavaThread::current()->is_Compiler_thread()) {
            // Every Yuhu compiler thread builds IR into a module of its own:
            // llvm::LLVMContext and llvm::Module are not thread safe, and
            // generate_native_code clones exactly the calling thread's
            // module.  Created lazily on first use; compiler threads are
            // never destroyed, so the context lives for the process' life.
            if (_self_context == NULL) {
                _self_context = new YuhuContext("normal");
                if (!_normal_data_layout.empty()) {
                    _self_context->module()->setDataLayout(_normal_data_layout);
                }
            }
            return _self_context;
        }
        else {
            assert(AdapterHandlerLibrary_lock->owned_by_self(), "should be");
            return _native_context;
        }
    }

    Monitor* execution_engine_lock() const {
        return _execution_engine_lock;
    }

    llvm::orc::LLJIT* jit() const {
        assert(execution_engine_lock()->owned_by_self(), "should be");
        return _jit.get();
    }

    // ---- Path B (LLVM-IR inlining) per-method back-off ----
    // Mark a caller method as "do not attempt LLVM-IR inlining on retry".
    //
    // Locking style: pass Mutex::_no_safepoint_check_flag so we can take the
    // lock directly from a compiler thread running in _thread_in_native, without
    // a ThreadInVMfromNative transition.  The critical section is just a
    // std::set<Method*> insert/find on raw Method* keys -- no allocation, no
    // handles, no GC-visible state, no HotSpot lock nesting -- so bypassing the
    // safepoint handshake is exactly what this flag is designed for.
    // (Contrast with _execution_engine_lock, whose LLVM codegen section is
    // wrapped in an explicit ThreadInVMfromNative in compile_method; that path
    // is deliberately different and out of scope here.)
    void disable_llvm_inline(Method* m) {
        MonitorLockerEx locker(_llvm_inline_disabled_lock, Mutex::_no_safepoint_check_flag);
        _llvm_inline_disabled.insert(m);
    }

    // True if LLVM-IR inlining has been disabled for this method.
    bool llvm_inline_disabled(Method* m) {
        MonitorLockerEx locker(_llvm_inline_disabled_lock, Mutex::_no_safepoint_check_flag);
        return _llvm_inline_disabled.find(m) != _llvm_inline_disabled.end();
    }

    void free_queued_methods() {
        // The free queue is protected by the execution engine lock
        assert(execution_engine_lock()->owned_by_self(), "should be");

        while (true) {
            Function *function = context()->pop_from_free_queue();
            if (function == NULL)
                break;

            // LLVM 20+ removed freeMachineCodeForFunction
            // The function will be freed when the module is removed
#if LLVM_VERSION_MAJOR < 20
            // Note: ORC JIT manages code lifecycle automatically
    // No need to explicitly free machine code
#endif
            function->eraseFromParent();
        }
    }

    void generate_native_code(llvm::orc::ResourceTrackerSP RT, YuhuEntry* entry,
                              Function*   function,
                              const char* base_name) {
        // No need to set field table - runtime helper uses CP index directly.
        std::string func_name = function->getName().str();

        // Print the LLVM bitcode, if requested
        if (YuhuPrintBitcodeOf != NULL) {
            if (!fnmatch(YuhuPrintBitcodeOf, base_name, 0)) {
                tty->print_cr("=== YUHU DEBUG: LLVM IR for function %s ===", func_name.c_str());
                // LLVM 20: dump() may not be available in all builds
                // Use print() with llvm::errs() instead
                llvm::raw_ostream &OS = llvm::errs();
                function->print(OS);
                OS.flush();
                tty->print_cr("=== END LLVM IR ===");
                tty->flush();
            }
        }

        if (YuhuVerifyFunction != NULL) {
            if (!fnmatch(YuhuVerifyFunction, base_name, 0)) {
                verifyFunction(*function);
            }
        }

        // Compile to native code
        address code = NULL;

        // Check Module function count before add_function
        llvm::Module* mod_before = function->getParent();
        int func_count_before = 0;
        if (mod_before != NULL) {
            for (llvm::Module::iterator I = mod_before->begin(), E = mod_before->end(); I != E; ++I) {
                func_count_before++;
            }
        }

        // Try explicit add_function call (even though Function is already in Module)
        // This may trigger ExecutionEngine's "notification" mechanism
        // See: 013_executionengine_api_analysis.md - 方案 A
        context()->add_function(function);

        // Check Module function count after add_function
        llvm::Module* mod_after = function->getParent();
        int func_count_after = 0;
        if (mod_after != NULL) {
            for (llvm::Module::iterator I = mod_after->begin(), E = mod_after->end(); I != E; ++I) {
                func_count_after++;
            }
        }

        // Debug 1: Verify Function is in Module
        llvm::Module* func_mod = function->getParent();
        if (func_mod == NULL) {
            fatal(err_msg("Function %s has no parent Module!", func_name.c_str()));
        }

        // Debug: Collect all instructions and verify they are in basic blocks
        std::set<llvm::Instruction*> all_instructions_in_blocks;
        int total_instructions = 0;
        int total_basic_blocks = 0;

        // Collect all instructions from all basic blocks
        for (llvm::Function::iterator BB = function->begin(), E = function->end(); BB != E; ++BB) {
            total_basic_blocks++;
            for (llvm::BasicBlock::iterator I = BB->begin(), IE = BB->end(); I != IE; ++I) {
                all_instructions_in_blocks.insert(&*I);
                total_instructions++;
            }
        }

        // Check for orphaned instructions (instructions not in any basic block)
        // This is done by checking all values in the function and seeing if they are instructions
        // without a parent basic block
        int orphaned_count = 0;
        for (llvm::Function::iterator BB = function->begin(), E = function->end(); BB != E; ++BB) {
            for (llvm::BasicBlock::iterator I = BB->begin(), IE = BB->end(); I != IE; ++I) {
                llvm::Instruction* inst = &*I;

                // Check if instruction has a valid parent
                llvm::BasicBlock* parent = inst->getParent();
                if (parent == NULL) {
                    orphaned_count++;
                    continue;
                }

                // Check if instruction's getFunction() returns valid value
                // Only check if parent is valid (getFunction() requires valid parent)
                if (parent != NULL) {
                    // getFunction() is implemented as: getParent()->getParent()
                    // So if parent is valid, we can safely call getFunction()
                    llvm::Function* func = parent->getParent();
                    if (func == NULL) {
                        orphaned_count++;
                    } else if (func != function) {
                        orphaned_count++;
                    } else {
                        // Also try calling inst->getFunction() directly to see if it matches
                        // This is the actual method that verifier calls, and it might crash if parent is invalid
                        llvm::Function* direct_func = NULL;
                        bool getFunction_succeeded = false;
                        // We can't use try-catch for LLVM internal methods, so we'll just call it
                        // If it crashes, we'll see it in the crash log
                        direct_func = inst->getFunction();
                        if (direct_func != function && YuhuTraceFunction) {
                            tty->print_cr("  WARNING: Instruction %p getFunction() returns different value!", inst);
                            tty->print_cr("    Via parent: %p (%s)", func, func->getName().str().c_str());
                            tty->print_cr("    Direct: %p (%s)", direct_func, direct_func ? direct_func->getName().str().c_str() : "NULL");
                            tty->print_cr("    Expected: %p (%s)", function, function->getName().str().c_str());
                        }
                    }
                }
            }
        }

        if (orphaned_count > 0 && YuhuTraceInstalls) {
            tty->print_cr("  ERROR: Found %d orphaned or invalid instructions!", orphaned_count);
            tty->flush();
            // Don't fatal here, let verifyFunction catch it
        } else if (YuhuTraceInstalls) {
            tty->print_cr("  All instructions are properly in basic blocks");
        }
        tty->flush();

        // Output IR to file for analysis (before verification)
        // This allows using LLVM tools like 'opt -verify' to analyze the IR
        std::string ir_filename = std::string("/tmp/yuhu_ir_") + func_name + ".ll";
        if (YuhuDumpIRToFile) {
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
                llvm::Module* mod = function->getParent();
                if (mod != NULL) {
                    mod->print(ir_file, nullptr);
                } else {
                    // Fallback: print just the function if module is not available
                    function->print(ir_file);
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

        // Debug 4: Verify IR correctness (不需要锁)
        if (llvm::verifyFunction(*function, &llvm::errs())) {
            tty->print_cr("Yuhu: IR verification failed! See %s for the IR", ir_filename.c_str());
            tty->print_cr("Yuhu: Run 'opt -verify %s' to get detailed error messages", ir_filename.c_str());
            fatal(err_msg("Function %s failed IR verification!", func_name.c_str()));
        }

        // ========== End of 锁外调试代码 ==========

        {
            MutexLocker locker(execution_engine_lock());

            // ========== Debug 3: 锁内的检查（需要访问 jit()）==========
            // ORC JIT: Check JIT state
            if (!jit()) {
                fatal(err_msg("ORC JIT is NULL!"));
            }

            // Diagnostic: ORC JIT uses default memory management (stage 1)
            // MemoryManager state will be available in stage 2 after CodeCache integration
            // ========== End of 锁内调试代码 ==========

            free_queued_methods();

#ifndef NDEBUG
            if (YuhuPrintAsmOf != NULL) {
                if (!fnmatch(YuhuPrintAsmOf, base_name, 0)) {
                    // LLVM 20+ uses lowercase setCurrentDebugType
                    llvm::setCurrentDebugType(X86_ONLY("x86-emitter") NOT_X86("jit"));
                    llvm::DebugFlag = true;
                }
                else {
                    llvm::setCurrentDebugType("");
                    llvm::DebugFlag = false;
                }
            }
#endif // !NDEBUG

            // ========== ORC JIT: 查找函数符号 ==========
            // ORC JIT: Add the module containing this function to JITDylib if not already added
            // Note: For ORC JIT, we need to add the module each time a new function is compiled
            // This is different from MCJIT where modules are added once at initialization
            // Note: Compiler threads are already in WXWrite mode, so no need to manage WX state

            // Get the module containing this function (func_mod already defined above in lock)
            if (func_mod == NULL) {
                fatal(err_msg("Function %s has no parent Module!", func_name.c_str()));
            }

            // For ORC JIT, we need to add the module to JITDylib
            // Since modules are already added at initialization, we just need to lookup the function
            // However, if this is a new function added to an existing module, we may need to re-add the module
            // For now, we'll try lookup first, and if it fails, we'll add the module

            // Debug: Try to get mangled name
            auto MangledName = jit()->mangle(func_name);

            YuhuDebugInformationRecorder::get()->set_mangled_func_name(MangledName);

            // Try to lookup the function
            auto Sym = jit()->lookup(func_name);
            if (!Sym) {
                // Function not found - may need to add module.
                // Drain the "symbol not found" error now: an Expected left in an
                // error state stays "unchecked", and the reassignment below
                // (Sym = jit()->lookup(...)) would trip Expected::moveAssign's
                // assertIsChecked() (LLVM_ENABLE_ABI_BREAKING_CHECKS) and abort.
                llvm::consumeError(Sym.takeError());

                // Clone the module using the SAME context (not a new one)
                // This preserves metadata nodes and register name information
                std::unique_ptr<llvm::Module> module_clone(
                        llvm::CloneModule(*func_mod).release());

                // Debug: Check if cloned module contains the function
                llvm::Function* cloned_func = module_clone->getFunction(func_name);
                if (cloned_func == NULL) {
                    fatal(err_msg("Cloned module missing function %s", func_name.c_str()));
                }

                // CRITICAL: Create ThreadSafeContext using the SAME LLVMContext as the original module
                // This ensures metadata is preserved and register names are validated correctly
                // However, we cannot move from module_ctx (it's a reference to the module's context)
                // Instead, we need to share the context or use a different approach
                // For now, create a new context but ensure the cloned module uses the original context
                // The cloned module should already have the correct context from CloneModule
                auto TSCtx = std::make_unique<llvm::orc::ThreadSafeContext>(
                        std::make_unique<llvm::LLVMContext>());

                // No need to patch anything - runtime helper will resolve fields dynamically.

                auto TSM = llvm::orc::ThreadSafeModule(
                        std::move(module_clone), *TSCtx);

                // Add to JITDylib
                auto &JD = jit()->getMainJITDylib();

                if (auto Err = jit()->addIRModule(RT, std::move(TSM))) {
                    std::string ErrMsg;
                    llvm::handleAllErrors(std::move(Err), [&](const llvm::ErrorInfoBase &EIB) {
                        ErrMsg = EIB.message();
                    });
                    fatal(err_msg("Failed to add IR module for function %s: %s", func_name.c_str(), ErrMsg.c_str()));
                }

                // oop resolution already done above (before addIRModule).

                // Try lookup again
                Sym = jit()->lookup(func_name);
                if (!Sym) {
                    std::string ErrMsg;
                    llvm::handleAllErrors(Sym.takeError(), [&](const llvm::ErrorInfoBase &EIB) {
                        ErrMsg = EIB.message();
                    });
                    fatal(err_msg("Failed to lookup function %s after adding module: %s", func_name.c_str(), ErrMsg.c_str()));
                }
            }

            // In LLVM 20, lookup returns Expected<ExecutorAddr>
            // ExecutorAddr can be directly converted to address (it's essentially uint64_t)
            code = (address) Sym->getValue();
        }

        if (code == NULL) {
            fatal(err_msg("ORC JIT lookup returned NULL for %s. Check debug output above for details.", func_name.c_str()));
        }

        // For ORC JIT stage 1, we don't have CodeCache integration yet
        // Use code address directly (will be fixed in stage 2)
        size_t code_size = YuhuDebugInformationRecorder::get()->get_func_size();
        if (code_size == 0) {
            assert(code_size != 0, "func size shouldn't be 0");
        }
        if (YuhuTraceInstalls) {
            tty->print_cr("ORC JIT: Using code address directly (stage 1 - no CodeCache integration yet)");
            tty->print_cr("ORC JIT: code=%p (size will be determined later)", code);
            tty->print_cr("ORC JIT: code_size=%d", code_size);
        }
        entry->set_entry_point(code);
        // use func size to calculate code limit
        entry->set_code_limit((address)(code + code_size));

        entry->set_function(function);
        entry->set_context(context());
        address code_start = entry->code_start();
        address code_limit = entry->code_limit();

        // Register generated code for profiling, etc
        if (JvmtiExport::should_post_dynamic_code_generated())
            JvmtiExport::post_dynamic_code_generated(base_name, code_start, code_limit);

        // Print debug information, if requested
        if (YuhuTraceInstalls) {
            tty->print_cr(
                    " [%p-%p): %s (%d bytes code)",
                    code_start, code_limit, base_name, code_limit - code_start);
        }
    }

    void eraseFunctions() {
        // Remove all functions from the calling thread's own module to avoid
        // conflicts from previously compiled methods (e.g. Matrix::multiply
        // appearing in encodeArrayLoop IR) and duplicated symbols.
        // With per-thread contexts this only ever touches the caller's own
        // module: a compiler thread its own normal context, the adapter
        // handler path the native context (protected by its own lock).
        llvm::Module* mod = context()->module();

        if (mod != NULL) {
            std::vector<llvm::Function*> to_erase;
            for (auto& func : mod->getFunctionList()) {
                to_erase.push_back(&func);
            }
            for (llvm::Function* func : to_erase) {
                func->eraseFromParent();
            }
        }
    }
};

YuhuCompiler::YuhuCompiler()
  : AbstractCompiler(), _p_impl(std::make_unique<Impl>()) {

  // All done
  set_state(initialized);
}

// Per-compiler-thread context pointer (zero-initialized in every thread by
// the runtime; minted lazily in Impl::context()).
thread_local YuhuContext* YuhuCompiler::Impl::_self_context = NULL;

YuhuCompiler::~YuhuCompiler() {
  // std::unique_ptr<llvm::orc::LLJIT> will automatically clean up
  // No explicit cleanup needed
}

YuhuContext* YuhuCompiler::context() const {
    return _p_impl->context();
}

void YuhuCompiler::initialize() {
  ShouldNotCallThis();
}

bool YuhuCompiler::need_stack_bang(int frame_size_in_bytes) {
    // For Yuhu:
    // 1. stub_function() is always NULL (Yuhu doesn't generate stubs)
    // 2. has_java_calls() = any java_call in call site entries
    // 3. frame_size > page_size/8 = frame larger than 512 bytes (assuming 4KB page)
    bool has_java_calls = YuhuDebugInformationRecorder::get()->has_java_call_sites();

    return (UseStackBanging &&
            (has_java_calls || frame_size_in_bytes > os::vm_page_size() >> 3));
}

// Measure adapter size for normal (non-OSR) method compilation.
// Returns the exact byte size needed for the parameter adapter stub.
// For instance methods, includes the unverified entry type check size.
int YuhuCompiler::measure_normal_adapter_size(int frame_size_in_bytes, ciMethod* target) {
    CodeBuffer temp_cb("yuhu_measure_normal_adapter", 128 * K, 32 * K);

    YuhuMacroAssembler masm(&temp_cb);
    address start = masm.current_pc();

    YuhuLabel verified_entry;

    // Unverified entry: type check for instance methods
    if (target != NULL && !target->is_static() && target->holder() != NULL) {
        InstanceKlass* holder_ik = target->holder()->get_instanceKlass();

        // Load receiver's klass from x1 into x8
        masm.write_insts_load_klass(YuhuMacroAssembler::x8, YuhuMacroAssembler::x1);

        // Load expected klass (method holder) into x9
        masm.write_insts_lea(YuhuMacroAssembler::x9, YuhuAddress((address)holder_ik));

        // Compare receiver klass with expected klass
        masm.write_inst_regs("cmp %s, %s", YuhuMacroAssembler::x8, YuhuMacroAssembler::x9);
        // If match, branch to verified entry
        masm.write_inst_b(YuhuMacroAssembler::eq, verified_entry);
        // If mismatch, far jump to ic miss stub, for caller is c2 only
        masm.write_insts_far_jump(YuhuRuntimeAddress(SharedRuntime::get_ic_miss_stub()));
    } else {
        // No type check needed (static method or no target info): just branch to verified entry
        masm.write_inst_b(verified_entry);
    }

    masm.pin_label(verified_entry);

    // this is verified entry point for instance method, it must be jump/nop instruction when called by NativeJump::patch_verified_entry
    masm.write_inst("nop");

    if (need_stack_bang(frame_size_in_bytes)) {
        masm.write_insts_generate_stack_overflow_check(frame_size_in_bytes);
    }

    // padding instruction in case it doesn't generate stack overflow check instructions
    masm.write_inst("nop");

    address end = masm.current_pc();
    return (int)(end - start);
}

int YuhuCompiler::measure_osr_adapter_size(int frame_size_in_bytes, ciTypeFlow* flow, ciMethod* target) {
    CodeBuffer temp_cb("yuhu_measure_osr_adapter", 128 * K, 32 * K);

    YuhuMacroAssembler masm(&temp_cb);
    address start = masm.current_pc();
    YuhuDebugInformationRecorder* recorder = YuhuDebugInformationRecorder::get();

    YuhuLabel verified_entry;

    // No type check needed, just branch to verified entry
    // 1. static method
    // 2. instance method - receiver is in osr buffer, no need to verify receiver
    masm.write_inst_b(verified_entry);

    masm.pin_label(verified_entry);

    // this is verified entry point for instance method, it must be jump/nop instruction when called by NativeJump::patch_verified_entry
    masm.write_inst("nop");

    if (need_stack_bang(frame_size_in_bytes)) {
        masm.write_insts_generate_stack_overflow_check(frame_size_in_bytes);
    }

    // padding instruction in case it doesn't generate stack overflow check instructions
    masm.write_inst("nop");

    masm.write_inst("sub sp, sp, #%d", frame_size_in_bytes);
    masm.write_inst_mov_reg(YuhuMacroAssembler::x9, YuhuMacroAssembler::x0);

    ciTypeFlow::Block* start_block = flow->pre_order_at(flow->start_block_num());
    for (int i = 0; i < target->max_locals(); ++i) {
        int local_index = target->max_locals() - i - 1;
        ciType* type = start_block->local_type_at(local_index);
        switch (type->basic_type()) {
            case T_INT:
                masm.write_inst_ldr(YuhuMacroAssembler::w8, YuhuAddress(YuhuMacroAssembler::x9, i * wordSize));
                masm.write_inst_str(YuhuMacroAssembler::w8, YuhuAddress(YuhuMacroAssembler::sp, recorder->local_offset_in_bytes(local_index)));
                break;
            case T_LONG:
                break;
            case T_FLOAT:
                masm.write_inst_ldr(YuhuMacroAssembler::s16, YuhuAddress(YuhuMacroAssembler::x9, i * wordSize));
                masm.write_inst_str(YuhuMacroAssembler::s16, YuhuAddress(YuhuMacroAssembler::sp, recorder->local_offset_in_bytes(local_index)));
                break;
            case T_DOUBLE:
                break;
            case T_OBJECT:
            case T_ARRAY:
                masm.write_inst_ldr(YuhuMacroAssembler::x8, YuhuAddress(YuhuMacroAssembler::x9, i * wordSize));
                masm.write_inst_str(YuhuMacroAssembler::x8, YuhuAddress(YuhuMacroAssembler::sp, recorder->local_offset_in_bytes(local_index)));
                break;
            case ciTypeFlow::StateVector::T_NULL:
                break;
            case ciTypeFlow::StateVector::T_BOTTOM:
                break;
            case ciTypeFlow::StateVector::T_LONG2:
                // larger local_index has T_LONG2, and smaller local_index has T_LONG, but actual value is saved in larger local_index
                assert(start_block->local_type_at(local_index - 1)->basic_type() == T_LONG, "slot with smaller local_index should have T_LONG");
                masm.write_inst_ldr(YuhuMacroAssembler::x8, YuhuAddress(YuhuMacroAssembler::x9, i * wordSize));
                masm.write_inst_str(YuhuMacroAssembler::x8, YuhuAddress(YuhuMacroAssembler::sp, recorder->local_offset_in_bytes(local_index)));
                break;
            case ciTypeFlow::StateVector::T_DOUBLE2:
                // larger local_index has T_DOUBLE2, and smaller local_index has T_DOUBLE, but actual value is saved in larger local_index
                assert(start_block->local_type_at(local_index - 1)->basic_type() == T_DOUBLE, "slot with smaller local_index should have T_DOUBLE");
                masm.write_inst_ldr(YuhuMacroAssembler::d16, YuhuAddress(YuhuMacroAssembler::x9, i * wordSize));
                masm.write_inst_str(YuhuMacroAssembler::d16, YuhuAddress(YuhuMacroAssembler::sp, recorder->local_offset_in_bytes(local_index)));
                break;
            default:
                ShouldNotReachHere();
        }
    }

    for (int i = 0; i < recorder->max_monitors(); ++i) {
        int monitor_index = recorder->max_monitors() - i - 1;
        // process monitor header
        masm.write_inst_ldr(YuhuMacroAssembler::x8, YuhuAddress(YuhuMacroAssembler::x9, (target->max_locals() + i*2) * wordSize));
        masm.write_inst_str(YuhuMacroAssembler::x8, YuhuAddress(YuhuMacroAssembler::sp, recorder->monitor_header_offset_in_bytes(monitor_index)));
        // process monitor object
        masm.write_inst_ldr(YuhuMacroAssembler::x8, YuhuAddress(YuhuMacroAssembler::x9, (target->max_locals() + i*2 + 1) * wordSize));
        masm.write_inst_str(YuhuMacroAssembler::x8, YuhuAddress(YuhuMacroAssembler::sp, recorder->monitor_object_offset_in_bytes(monitor_index)));
    }

    masm.write_inst("add sp, sp, #%d", frame_size_in_bytes);

    address end = masm.current_pc();
    return (int)(end - start);
}

int YuhuCompiler::generate_normal_adapter_into(CodeBuffer& cb, address* verified_entry_point, int frame_size_in_bytes, ciMethod* target) {
  YuhuMacroAssembler masm(&cb);
  address start = masm.current_pc();

  YuhuLabel verified_entry;

  // Unverified entry: type check for instance methods.
  // When C2 generates a direct call based on type profiling (without a type check
  // in the caller), this unverified entry catches receiver type mismatches and
  // deoptimizes, preventing execution of the wrong method body.
  if (target != NULL && !target->is_static() && target->holder() != NULL) {
      InstanceKlass* holder_ik = target->holder()->get_instanceKlass();

      // Load receiver's klass from x1 into x8
      masm.write_insts_load_klass(YuhuMacroAssembler::x8, YuhuMacroAssembler::x1);

      // Load expected klass (method holder) into x9 with metadata relocation
      int metadata_index = cb.oop_recorder()->allocate_metadata_index(holder_ik);
      RelocationHolder rspec = metadata_Relocation::spec(metadata_index);
      address pc = masm.current_pc();
      cb.relocate(pc, rspec);
      masm.write_insts_lea(YuhuMacroAssembler::x9, YuhuAddress((address)holder_ik, relocInfo::metadata_type));

      // Compare receiver klass with expected klass
      masm.write_inst_regs("cmp %s, %s", YuhuMacroAssembler::x8, YuhuMacroAssembler::x9);

      // If match, branch to verified entry
      masm.write_inst_b(YuhuMacroAssembler::eq, verified_entry);

      // If mismatch, far jump to ic miss stub, for caller is c2 only
      masm.write_insts_far_jump(YuhuRuntimeAddress(SharedRuntime::get_ic_miss_stub()));
  } else {
      // No type check needed (static method or no target info): just branch to verified entry
      masm.write_inst_b(verified_entry);
  }

  masm.pin_label(verified_entry);

  *verified_entry_point = masm.current_pc();

  // this is verified entry point for instance method, it must be jump/nop instruction when called by NativeJump::patch_verified_entry
  masm.write_inst("nop");

  if (need_stack_bang(frame_size_in_bytes)) {
      masm.write_insts_generate_stack_overflow_check(frame_size_in_bytes);
  }

  // padding instruction in case it doesn't generate stack overflow check instructions
  masm.write_inst("nop");

  address end = masm.current_pc();
  return (int)(end - start);
}


/**
 *
 * Register	Value	Status
    x0	OSR buffer pointer (intptr_t*)	The only explicit parameter
    x28	Thread*	Preserved — leave() and call_VM maintain it
    x12	Method*	NOT guaranteed — leave() doesn't restore it
    x1-x27	Undefined/garbage	Interpreter frame is torn down

    interpreter layout has local and monitor area like:

    0x16b580bb0: 0x0000000000000000 0x0000000000000000 - monitor [1] header / monitor [1] object (newest at lower address with large index)
    0x16b580bc0: 0x0000000000000000 0x0000000000000000 - monitor [0] header / monitor [0] object
    0x16b580bd0: 0x0000000000000000 0x0000000000442018 -  / local [4] (T_INT)
    0x16b580be0: 0x0000000000442018 0x000009108840f114 - local [3] (T_INT) / local [2] (T_LONG) (physically 2 has T_LONG and 1 has T_LONG2, virtually it is opposite)
    0x16b580bf0: 0x0000000000000000 0x0000000002faf080 - local [1] (T_LONG2) / local [0] (T_INT)

   and osr buffer is pointing to last local variable and monitors are after local:

    0x60000153ee08: 0x0000000000442018 0x0000000000442018 - local [4] (T_INT) / local [3] (T_INT)
    0x60000153ee18: 0x000009108840f114 0x0000000000000000 - local [2] (T_LONG) / local [1] (T_LONG2)
    0x60000153ee28: 0x0000000002faf080 0x0000000000000000 - local [0] (T_INT) /
    0x60000153ee38: 0x0000000000000000 0x0000000000000000 - monitor [1] header / monitor [1] object (newest at lower address with large index)
    0x60000153ee48: 0x0000000000000000 0x0000000000000000 - monitor [0] header / monitor [0] object
 *
 * @param cb
 * @param verified_entry_point
 * @param frame_size_in_bytes
 * @param flow
 * @param target
 * @return
 */
int YuhuCompiler::generate_osr_adapter_into(CodeBuffer& cb, address* verified_entry_point, int frame_size_in_bytes, ciTypeFlow* flow, ciMethod* target) {
    YuhuMacroAssembler masm(&cb);
    address start = masm.current_pc();
    YuhuDebugInformationRecorder* recorder = YuhuDebugInformationRecorder::get();

    YuhuLabel verified_entry;

    // No type check needed, just branch to verified entry
    // 1. static method
    // 2. instance method - receiver is in osr buffer, no need to verify receiver
    masm.write_inst_b(verified_entry);

    masm.pin_label(verified_entry);

    *verified_entry_point = masm.current_pc();

    // this is verified entry point for instance method, it must be jump/nop instruction when called by NativeJump::patch_verified_entry
    masm.write_inst("nop");

    if (need_stack_bang(frame_size_in_bytes)) {
        masm.write_insts_generate_stack_overflow_check(frame_size_in_bytes);
    }

    // padding instruction in case it doesn't generate stack overflow check instructions
    masm.write_inst("nop");

    masm.write_inst("sub sp, sp, #%d", frame_size_in_bytes);
    masm.write_inst_mov_reg(YuhuMacroAssembler::x9, YuhuMacroAssembler::x0);

    ciTypeFlow::Block* start_block = flow->pre_order_at(flow->start_block_num());
    for (int i = 0; i < target->max_locals(); ++i) {
        int local_index = target->max_locals() - i - 1;
        ciType* type = start_block->local_type_at(local_index);
        switch (type->basic_type()) {
            case T_INT:
                masm.write_inst_ldr(YuhuMacroAssembler::w8, YuhuAddress(YuhuMacroAssembler::x9, i * wordSize));
                masm.write_inst_str(YuhuMacroAssembler::w8, YuhuAddress(YuhuMacroAssembler::sp, recorder->local_offset_in_bytes(local_index)));
                break;
            case T_LONG:
                break;
            case T_FLOAT:
                masm.write_inst_ldr(YuhuMacroAssembler::s16, YuhuAddress(YuhuMacroAssembler::x9, i * wordSize));
                masm.write_inst_str(YuhuMacroAssembler::s16, YuhuAddress(YuhuMacroAssembler::sp, recorder->local_offset_in_bytes(local_index)));
                break;
            case T_DOUBLE:
                break;
            case T_OBJECT:
            case T_ARRAY:
                masm.write_inst_ldr(YuhuMacroAssembler::x8, YuhuAddress(YuhuMacroAssembler::x9, i * wordSize));
                masm.write_inst_str(YuhuMacroAssembler::x8, YuhuAddress(YuhuMacroAssembler::sp, recorder->local_offset_in_bytes(local_index)));
                break;
            case ciTypeFlow::StateVector::T_NULL:
                break;
            case ciTypeFlow::StateVector::T_BOTTOM:
                break;
            case ciTypeFlow::StateVector::T_LONG2:
                // larger local_index has T_LONG2, and smaller local_index has T_LONG, but actual value is saved in larger local_index
                assert(start_block->local_type_at(local_index - 1)->basic_type() == T_LONG, "slot with smaller local_index should have T_LONG");
                masm.write_inst_ldr(YuhuMacroAssembler::x8, YuhuAddress(YuhuMacroAssembler::x9, i * wordSize));
                masm.write_inst_str(YuhuMacroAssembler::x8, YuhuAddress(YuhuMacroAssembler::sp, recorder->local_offset_in_bytes(local_index)));
                break;
            case ciTypeFlow::StateVector::T_DOUBLE2:
                // larger local_index has T_DOUBLE2, and smaller local_index has T_DOUBLE, but actual value is saved in larger local_index
                assert(start_block->local_type_at(local_index - 1)->basic_type() == T_DOUBLE, "slot with smaller local_index should have T_DOUBLE");
                masm.write_inst_ldr(YuhuMacroAssembler::d16, YuhuAddress(YuhuMacroAssembler::x9, i * wordSize));
                masm.write_inst_str(YuhuMacroAssembler::d16, YuhuAddress(YuhuMacroAssembler::sp, recorder->local_offset_in_bytes(local_index)));
                break;
            default:
                ShouldNotReachHere();
        }
    }

    for (int i = 0; i < recorder->max_monitors(); ++i) {
        int monitor_index = recorder->max_monitors() - i - 1;
        // process monitor header
        masm.write_inst_ldr(YuhuMacroAssembler::x8, YuhuAddress(YuhuMacroAssembler::x9, (target->max_locals() + i*2) * wordSize));
        masm.write_inst_str(YuhuMacroAssembler::x8, YuhuAddress(YuhuMacroAssembler::sp, recorder->monitor_header_offset_in_bytes(monitor_index)));
        // process monitor object
        masm.write_inst_ldr(YuhuMacroAssembler::x8, YuhuAddress(YuhuMacroAssembler::x9, (target->max_locals() + i*2 + 1) * wordSize));
        masm.write_inst_str(YuhuMacroAssembler::x8, YuhuAddress(YuhuMacroAssembler::sp, recorder->monitor_object_offset_in_bytes(monitor_index)));
    }

    masm.write_inst("add sp, sp, #%d", frame_size_in_bytes);

    address end = masm.current_pc();
    return (int)(end - start);
}

bool YuhuCompiler::contains_incomplete_state_analysis(ciTypeFlow* flow) {
    // Walk through CI blocks
    int limit_bci = flow->code_size();
    ciMethodBlocks  *mblks = flow->_methodBlocks;
    ciBlock* current = NULL;
    for (int bci = 0; bci < limit_bci; bci++) {
        ciBlock* blk = mblks->block_containing(bci);
        if (blk != NULL && blk != current) {
            current = blk;

            GrowableArray<ciTypeFlow::Block*>* blocks = flow->_idx_to_blocklist[blk->index()];
            int num_blocks = (blocks == NULL) ? 0 : blocks->length();

            for (int i = 0; i < num_blocks; i++) {
                ciTypeFlow::Block* block = blocks->at(i);
                if (block->stack_size() < 0 || block->monitor_count() < 0) {
                    return true;
                }
            }
        }
    }
    return false;
}

void YuhuCompiler::compile_method(ciEnv*    env,
                                   ciMethod* target,
                                   int       entry_bci) {
  assert(is_initialized(), "should be");
  ResourceMark rm;

    if (YuhuCompileNormalOnly) {
        if (entry_bci != InvocationEntryBci) {
            tty->print_cr("Yuhu: SKIPPING osr compilation for %s (entry_bci=%d) - YuhuCompileNormalOnly turned on",
                          methodname(target->holder()->name()->as_utf8(), target->name()->as_utf8()),
                          entry_bci);
            env->record_failure("YuhuCompileNormalOnly turned on: skipping osr compilation");
            return;
        }
    }

  if (YuhuCompileOsrOnly) {
      if (entry_bci == InvocationEntryBci) {
          tty->print_cr("Yuhu: SKIPPING normal compilation for %s (entry_bci=%d) - YuhuCompileOsrOnly turned on",
                        methodname(target->holder()->name()->as_utf8(), target->name()->as_utf8()),
                        entry_bci);
          env->record_failure("YuhuCompileOsrOnly turned on: skipping normal compilation");
          return;
      }
  }
//  if (strcmp(target->holder()->name()->as_utf8(), "sun/nio/cs/UTF_8$Encoder") == 0
//    && strcmp(target->name()->as_utf8(), "encodeArrayLoop") == 0
//    && strcmp(target->signature()->as_symbol()->as_utf8(), "(Ljava/nio/CharBuffer;Ljava/nio/ByteBuffer;)Ljava/nio/charset/CoderResult;") == 0) {
//      tty->print_cr("Yuhu: SKIPPING %s", methodname(target->holder()->name()->as_utf8(), target->name()->as_utf8()));
//      env->record_failure("normal-only test mode: skipping encodeArrayLoop compilation");
//      return;
//  }
//    if (strcmp(target->holder()->name()->as_utf8(), "java/nio/charset/CharsetEncoder") == 0
//        && strcmp(target->name()->as_utf8(), "encode") == 0
//        && strcmp(target->signature()->as_symbol()->as_utf8(), "(Ljava/nio/CharBuffer;Ljava/nio/ByteBuffer;Z)Ljava/nio/charset/CoderResult;") == 0) {
//        tty->print_cr("Yuhu: SKIPPING %s", methodname(target->holder()->name()->as_utf8(), target->name()->as_utf8()));
//        env->record_failure("normal-only test mode: skipping encode compilation");
//        return;
//    }
//    if (strcmp(target->holder()->name()->as_utf8(), "sun/nio/cs/StreamEncoder") == 0
//        && strcmp(target->name()->as_utf8(), "implWrite") == 0
//        && strcmp(target->signature()->as_symbol()->as_utf8(), "([CII)V") == 0) {
//        tty->print_cr("Yuhu: SKIPPING %s", methodname(target->holder()->name()->as_utf8(), target->name()->as_utf8()));
//        env->record_failure("normal-only test mode: skipping implWrite compilation");
//        return;
//    }
  
  const char *base_name = methodname(
    target->holder()->name()->as_utf8(), target->name()->as_utf8());

  // generate unique func name with _v and _t suffix
  const char *func_name = funcname(base_name);

    if (YuhuTraceInstalls) {
        tty->print_cr("Yuhu: Start compiling method %s", base_name);
    }

  // Do the typeflow analysis
  ciTypeFlow *flow;
  if (entry_bci == InvocationEntryBci)
    flow = target->get_flow_analysis();
  else
    flow = target->get_osr_flow_analysis(entry_bci);
  if (flow->failing()) {
      env->record_failure("flow analysis has encountered an error");
      return;
  }
  // Bail out if any block has incomplete state analysis, eg. java.io.PrintStream::newLine, bci 56 - 66
  /*
    --------------------------------------------------------
    ciBlock [56 - 66) control : 63:goto
      ====================================================
      [56 - 66) Stored locals: { }

      State : locals 3, stack -1, monitors -1
      No successor information
      No exception information
      ====================================================
    --------------------------------------------------------
   */
  if (contains_incomplete_state_analysis(flow)) {
      env->record_failure("block has incomplete state analysis");
      return;
  }

  if (YuhuCompileOnlyOf != NULL) {
      // Support comma-separated patterns, e.g. *putVal*,*addCount*
      char* patterns_copy = os::strdup(YuhuCompileOnlyOf);
      bool matched = false;
      char* save_ptr = NULL;
      char* token = strtok_r(patterns_copy, ",", &save_ptr);
      while (token != NULL) {
          if (!fnmatch(token, base_name, 0)) {
              matched = true;
              break;
          }
          token = strtok_r(NULL, ",", &save_ptr);
      }
      os::free(patterns_copy);
      if (!matched) {
          env->record_failure("YuhuCompileOnlyOf flag is turned on, skipping mismatched functions");
          return;
      }
  }

  if (YuhuCompileExcludeOf != NULL) {
      // Support comma-separated patterns, e.g. *addCount*,*resize*
      char* patterns_copy = os::strdup(YuhuCompileExcludeOf);
      char* save_ptr = NULL;
      char* token = strtok_r(patterns_copy, ",", &save_ptr);
      bool excluded = false;
      while (token != NULL) {
          if (!fnmatch(token, base_name, 0)) {
              excluded = true;
              break;
          }
          token = strtok_r(NULL, ",", &save_ptr);
      }
      os::free(patterns_copy);
      if (excluded) {
          env->record_failure("YuhuCompileExcludeOf: skipping matched function");
          return;
      }
  }

    if (YuhuTraceInstalls) {
        tty->print_cr("Yuhu: Continue compiling method %s", base_name);
    }

  if (YuhuPrintTypeflowOf != NULL) {
      // Support comma-separated patterns, e.g. *putVal*,*addCount*
      char* patterns_copy = os::strdup(YuhuPrintTypeflowOf);
      bool matched = false;
      char* save_ptr = NULL;
      char* token = strtok_r(patterns_copy, ",", &save_ptr);
      while (token != NULL) {
          if (!fnmatch(token, base_name, 0)) {
              matched = true;
              break;
          }
          token = strtok_r(NULL, ",", &save_ptr);
      }
      os::free(patterns_copy);
      if (matched) {
          flow->print_on(tty);
      }
  }

  // Create the recorders
  Arena arena;
  env->set_oop_recorder(new OopRecorder(&arena));
  OopMapSet oopmaps;
  env->set_debug_info(new DebugInformationRecorder(env->oop_recorder()));
  env->debug_info()->set_oopmaps(&oopmaps);
  env->set_dependencies(new Dependencies(env));

  // Create the code buffer and builder, hscb is used to create IR only
  CodeBuffer hscb("Yuhu", 256 * K, 64 * K);
  hscb.initialize_oop_recorder(env->oop_recorder());
  YuhuMacroAssembler masm(&hscb);
  YuhuCodeBuffer cb(masm);
  YuhuBuilder builder(&cb, NULL);  // function will be set later by YuhuFunction

  // build inline tree
  YuhuInlineTree* inlineTree = YuhuInlinePlanner::plan_inlining(target);

  // remove all functions from current context
    _p_impl->eraseFunctions();

  // Emit the entry point
  YuhuEntry *entry = (YuhuEntry *) cb.malloc(sizeof(YuhuEntry));
  size_t llvm_code_size = 0;
  size_t effective_code_size = 0;

    // Thread-local debug information recorder (this thread's instance is
    // created on first get() below)
    YuhuDebugInformationRecorder* recorder = YuhuDebugInformationRecorder::get();
    // Reset recorder to clear any stale data from previous compilations
    recorder->reset();
    // Set the LLVM module reference for embedding metadata later
    recorder->set_module(YuhuContext::current().module());

  Function *function = YuhuFunction::build(env, &builder, flow, func_name, inlineTree);
  if (env->failing()) {
    tty->print_cr("Yuhu: compile failing during IR build for %s (base_name=%s) entry_bci=%d comp_level=%d",
                  base_name, base_name, entry_bci, env->comp_level());
    YuhuDebugInformationRecorder::release();
    return;
  }

  // M0 of LLVM-IR inlining: flatten any callee that YuhuTopLevelBlock::
  // do_llvm_inline_call() built as a separate alwaysinline llvm::Function
  // (see YuhuFunction::build_inlinee) into the outermost function, before
  // anything else (call-site metadata embedding, RS4GC in
  // YuhuIRTransformer::runGCPasses(), codegen) gets a chance to look at the
  // IR.  AlwaysInlinerPass only removes the *uses* of an alwaysinline
  // function, so GlobalDCEPass is needed afterwards to remove the now-unused
  // definitions themselves.
  //
  // This runs here rather than from inside runGCPasses() on purpose: ciEnv is
  // still live at this point, so an unexpected leftover (which should never
  // happen, since every inlinee call site is a direct call) can be reported
  // as a clean compile failure instead of from inside an ORC JIT callback,
  // where there is no ciEnv left to record the failure against.
  if (YuhuLLVMInlining) {
    Module* module = function->getParent();

    bool built_any_inlinee = false;
    for (Function& F : *module) {
      if (F.hasFnAttribute(Attribute::AlwaysInline)) {
        built_any_inlinee = true;
        break;
      }
    }

    if (built_any_inlinee) {
      PassBuilder PB;
      LoopAnalysisManager LAM;
      FunctionAnalysisManager FAM;
      CGSCCAnalysisManager CGAM;
      ModuleAnalysisManager MAM;
      PB.registerLoopAnalyses(LAM);
      PB.registerFunctionAnalyses(FAM);
      PB.registerCGSCCAnalyses(CGAM);
      PB.registerModuleAnalyses(MAM);
      PB.crossRegisterProxies(LAM, FAM, CGAM, MAM);

      ModulePassManager flatten;
      flatten.addPass(AlwaysInlinerPass());
      flatten.run(*module, MAM);

      // Defensive check: no alwaysinline definition should still be live.
      for (Function& F : *module) {
        if (!F.isDeclaration() && F.hasFnAttribute(Attribute::AlwaysInline) && !F.use_empty()) {
          // Should be unreachable under Path B's invariants (every inlinee call
          // site is a direct, non-vararg, same-calling-convention, never
          // address-taken call, which AlwaysInlinerPass is required to flatten).
          // If we ever get here, do NOT let this become a repeating failure:
          // back off Path B for this caller so the retry plans the normal
          // bytecode/do_call path and compiles, rather than re-deciding the same
          // failing inlining every time the method gets hot and never JIT-ing it.
          // We keep record_failure so THIS compilation is cleanly discarded and
          // the method stays retryable (ciEnv::_compilable stays MethodCompilable);
          // we deliberately do NOT call record_method_not_compilable, which would
          // permanently exclude the method.
          tty->print_cr("Yuhu: LLVM-IR inlining failed to flatten %s; disabling Path B for %s and retrying without it",
                        F.getName().str().c_str(), base_name);
          disable_llvm_inline(target->get_Method());
          env->record_failure("Yuhu LLVM-IR inlining: alwaysinline callee was not flattened");
          YuhuDebugInformationRecorder::release();
          return;
        }
      }

      ModulePassManager cleanup;
      cleanup.addPass(GlobalDCEPass());
      cleanup.run(*module, MAM);
    }
  }

    if (YuhuTraceInstalls) {
        tty->print_cr("Yuhu: Generate native code for method %s", base_name);
    }
  
  // The narrowOop encode invariant (activity 082): a reference-field store must
  // still be fed by its encode once the middle-end has been over the IR.  If it
  // is not, what gets written is the narrowOop as it was read before the last
  // collection -- an i32, so not a GC pointer, so in no OopMap, so never
  // relocated by a moving collector.  Installing that code does not crash here;
  // it corrupts a live object and crashes later, somewhere else, which is exactly
  // how this bug presented.  Check a throwaway clone that has been through the
  // same passes in the same order, because this is the last point where a ciEnv
  // is still live to record the failure against -- the real pipeline runs later,
  // inside the ORC IR-transform callback.  Falling back to C1/C2 costs one
  // compiled method; missing the violation costs the heap.
  if (YuhuCheckNarrowOopInvariant) {
    unsigned violations = YuhuNarrowOopInvariant::check_after_middle_end(function);
    if (violations > 0) {
      tty->print_cr("Yuhu: narrowOop encode invariant violated in %s (%u store(s)); not installing", base_name, violations);
      env->record_failure("Yuhu narrowOop encode invariant violated");
      YuhuDebugInformationRecorder::release();
      return;
    }
  }

  // NEW: Embed call site mappings as metadata before compilation
  // This allows the JITLink plugin to extract virtual address mappings
  recorder->embed_call_site_metadata();

  // Encode the compilation level as a module flag so runGCPasses() -- which
  // runs later from inside the ORC materialization callback, when ciEnv is
  // gone -- can decide whether to apply tier-6-only loop optimizations.
  // CompLevel_yuhu_optimized = 6 (globalDefinitions.hpp).
  //
  // setModuleFlag (not addModuleFlag): this thread's llvm::Module is created
  // once in YuhuContext and reused for every subsequent compile_method, and
  // LLVM's addModuleFlag is a pure append -- the Override behavior tag only
  // guides the LINKER across two different modules, it does not replace an
  // existing entry inside one module (llvm/lib/IR/Module.cpp:377-384).
  // Repeated addModuleFlag calls therefore pile up hundreds of duplicate
  // "yuhu-comp-level" entries and trip the module-flags uniqueness check in
  // llvm::verifyModule (llvm/lib/IR/Verifier.cpp:1856-1861, which exempts
  // only Require, not Override).  setModuleFlag does the replace-if-present
  // we always meant here (llvm/lib/IR/Module.cpp:403-414).
  function->getParent()->setModuleFlag(
      llvm::Module::Override,
      "yuhu-comp-level",
      (uint32_t)env->comp_level());

  // Generate native code.  It's unpleasant that we have to drop into
  // the VM to do this -- it blocks safepoints -- but I can't see any
  // other way to handle the locking.
  llvm::orc::ResourceTrackerSP RT;
  {
    ThreadInVMfromNative tiv(JavaThread::current());
    // Creating a resource tracker mutates the shared JITDylib, so it must
    // hold the engine lock like every other ORC mutation.  The lock is
    // released before generate_native_code(), which re-acquires it
    // internally (the Monitor is not reentrant).
    {
      MutexLocker locker(_p_impl->execution_engine_lock());
      RT = _p_impl->jit()->getMainJITDylib().createResourceTracker();
    }
    _p_impl->generate_native_code(RT, entry, function, base_name);

    address code_start = entry->code_start();
    llvm_code_size = entry->code_limit() - code_start;
    // the code size is exactly calculated in ORC plugins
    effective_code_size = llvm_code_size;
  }

  bool is_osr = (entry_bci != InvocationEntryBci);
  int adapter_size = 0;
  
  // Step 1: Analyze LLVM prologue to get actual stack space used
  address llvm_code_start = entry->code_start();
  GrowableArray<PrologueStpRegistersInfo*> prologue_registers;
  int actual_prologue_bytes = YuhuPrologueAnalyzer::analyze_prologue_stack_bytes(llvm_code_start, &prologue_registers);
  assert(actual_prologue_bytes > 0, "prologue bytes should be greater than 0");
  int actual_prologue_words = actual_prologue_bytes / wordSize;
  recorder->register_prologue_fields(actual_prologue_bytes, prologue_registers.length() * 2);

  // Step 3: Calculate final frame_size using actual prologue size
  int frame_size = actual_prologue_words;

  // Install the method into the VM
  CodeOffsets offsets;
  offsets.set_value(CodeOffsets::Deopt,       0);  // will be updated per path below
  offsets.set_value(CodeOffsets::Exceptions,  0);  // will be updated per path below

  ExceptionHandlerTable handler_table;
  ImplicitExceptionTable inc_table;

  if (!is_osr) {
    // Normal method: build adapter + LLVM code into a combined CodeCache blob.
    // The adapter rearranges parameters from i2c adapter format to Yuhu's expected format.
    adapter_size = measure_normal_adapter_size(actual_prologue_bytes, target);
    assert(adapter_size > 0 && adapter_size < 512, "adapter size sanity");

      // Measure exception handler and deopt handler sizes first
    int unwind_handler_size = measure_unwind_handler_size(frame_size * wordSize, &prologue_registers);
    int exc_handler_size  = measure_exception_handler_size();
    int deopt_handler_size = measure_deopt_handler_size();
    int symbols_size = recorder->total_symbol_size();

    size_t combined_size = adapter_size + effective_code_size + unwind_handler_size;

    // Create CodeBuffer that manages its own BufferBlob internally
    CodeBuffer combined_cb("yuhu-normal-combined", (int)combined_size + exc_handler_size + deopt_handler_size + symbols_size, (int)(combined_size * 0.15));
    if (combined_cb.blob() == NULL) {
      fatal(err_msg("YuhuCompiler::compile_method: failed to allocate combined CodeBuffer (size=%zu)", combined_size));
    }
    if (symbols_size > 0) {
        combined_cb.initialize_consts_size(symbols_size);
    }
    combined_cb.initialize_stubs_size( exc_handler_size + deopt_handler_size);

    address combined_base = combined_cb.insts_begin();

    // Initialize oop recorder BEFORE adapter generation, so the adapter can
    // record metadata relocations for the unverified entry type check.
    combined_cb.initialize_oop_recorder(env->oop_recorder());

    // Emit adapter into combined buffer with correct addresses.
    // Use direct jump (pass NULL for llvm_label) to avoid patching complexity.
    address verified_entry_point;
    int emitted_adapter = generate_normal_adapter_into(combined_cb, &verified_entry_point, actual_prologue_bytes, target);
    assert(emitted_adapter == adapter_size, "adapter size mismatch");
    assert(verified_entry_point != NULL, "verified entry point must have valid address");

    // Copy LLVM code after adapter.
    // Only copy effective code (excluding trailing udf #0 padding)
    memcpy(combined_base + adapter_size, entry->code_start(), effective_code_size);

      combined_cb.insts()->set_end(combined_base + adapter_size + effective_code_size);
      
      // oop recorder already initialized above before adapter generation

      builder.scan_and_generate_all_relocations(entry->code_start(), effective_code_size, &combined_cb, combined_base, adapter_size);
      // Generate unwind handler (always needed - JVM requires it for exception propagation)
      // This is different from exception handler - unwind handler propagates exceptions upward.
      // frame_size_in_bytes is the complete yuhu frame size in bytes, used to restore SP
      // before jumping to unwind_exception_id.
      // Must do after scan_and_generate_all_relocations, otherwise reloc will be created failed for decreased error
      generate_unwind_handler(combined_cb, frame_size * wordSize, &prologue_registers);

    // Extend instruction section to cover adapter + LLVM code.
    combined_cb.insts()->set_end(combined_base + combined_size);

    // Generate exception handler stub
    generate_exception_handler(combined_cb, exc_handler_size);

    // Generate deopt handler (always needed)
    generate_deopt_handler(combined_cb, deopt_handler_size);

      if (target->is_static()) {
          // Static methods: both entry points point to adapter (no class check needed)
          offsets.set_value(CodeOffsets::Entry, 0);
          offsets.set_value(CodeOffsets::Verified_Entry, 0);
      } else {
          // Non-static methods: Entry points to adapter (for class check),
          // Verified_Entry points to LLVM code (skip class check)
          offsets.set_value(CodeOffsets::Entry, 0);
          offsets.set_value(CodeOffsets::Verified_Entry, (int)(verified_entry_point - combined_base));
      }

    offsets.set_value(CodeOffsets::UnwindHandler, adapter_size + effective_code_size);
    offsets.set_value(CodeOffsets::Exceptions, 0);
    offsets.set_value(CodeOffsets::Deopt,       exc_handler_size);

    // Register oop map
    recorder->generate_safepoint_and_describe_scope(env->debug_info(), adapter_size, frame_size);
    
    env->register_method(target,
                         entry_bci,
                         &offsets,
                         0,
                         &combined_cb,
                         frame_size,  // Pass calculated frame_size in words
                         &oopmaps,
                         &handler_table,
                         &inc_table,
                         this,
                         env->comp_level(),
                         false,
                         false);

    if (target->get_Method()->code() == NULL) {
        if (YuhuTraceInstalls) {
            tty->print_cr("Yuhu: Register method %s failed", base_name);
        }
        env->record_failure("nmethod creation failed: code() is NULL after register_method");
        return;
    }

    if (YuhuTraceInstalls) {
        tty->print_cr("Yuhu: Register method %s successfully, nmethod: code_begin=%p, code_end=%p", base_name,
                      target->get_Method()->code()->code_begin(), target->get_Method()->code()->code_end());
    }
  } else {
    // OSR method: build adapter + LLVM code into a combined CodeCache blob.
      adapter_size = measure_osr_adapter_size(actual_prologue_bytes, flow, target);
      assert(adapter_size > 0 && adapter_size < 512, "adapter size sanity");

      // Measure exception handler and deopt handler sizes first
      int unwind_handler_size = measure_unwind_handler_size(frame_size * wordSize, &prologue_registers);
      int exc_handler_size  = measure_exception_handler_size();
      int deopt_handler_size = measure_deopt_handler_size();
      int symbols_size = recorder->total_symbol_size();

      size_t combined_size = adapter_size + effective_code_size + unwind_handler_size;

      // Create CodeBuffer that manages its own BufferBlob internally
      CodeBuffer combined_cb("yuhu-osr-combined", (int)combined_size + exc_handler_size + deopt_handler_size + symbols_size, (int)(combined_size * 0.15));
      if (combined_cb.blob() == NULL) {
          fatal(err_msg("YuhuCompiler::compile_method: failed to allocate combined CodeBuffer (size=%zu)", combined_size));
      }
      if (symbols_size > 0) {
          // the space is subtracted from initialized code size (insts size),
          // insts is allocated firstly, then consts is allocated from last insts area which is ending at end of insts limit
          // and eventually stubs is allocated from middle insts aread which is ending at begin of consts start
          // so the final section layout is:
          // insts begin  -> 0x11195b840
          // stubs begin  -> 0x11195bf00
          // consts begin -> 0x11195c000
          combined_cb.initialize_consts_size(symbols_size);
      }
      combined_cb.initialize_stubs_size( exc_handler_size + deopt_handler_size);

      address combined_base = combined_cb.insts_begin();

      // Initialize oop recorder BEFORE adapter generation, so the adapter can
      // record metadata relocations for the unverified entry type check.
      combined_cb.initialize_oop_recorder(env->oop_recorder());

      // Emit adapter into combined buffer with correct addresses.
      // Use direct jump (pass NULL for llvm_label) to avoid patching complexity.
      address verified_entry_point;
      int emitted_adapter = generate_osr_adapter_into(combined_cb, &verified_entry_point, actual_prologue_bytes, flow, target);
      assert(emitted_adapter == adapter_size, "adapter size mismatch");
      assert(verified_entry_point != NULL, "verified entry point must have valid address");

      // Copy LLVM code after adapter.
      // Only copy effective code (excluding trailing udf #0 padding)
      memcpy(combined_base + adapter_size, entry->code_start(), effective_code_size);

      combined_cb.insts()->set_end(combined_base + adapter_size + effective_code_size);

      // oop recorder already initialized above before adapter generation

      builder.scan_and_generate_all_relocations(entry->code_start(), effective_code_size, &combined_cb, combined_base, adapter_size);
      // Generate unwind handler (always needed - JVM requires it for exception propagation)
      // This is different from exception handler - unwind handler propagates exceptions upward.
      // frame_size_in_bytes is the complete yuhu frame size in bytes, used to restore SP
      // before jumping to unwind_exception_id.
      // Must do after scan_and_generate_all_relocations, otherwise reloc will be created failed for decreased error
      generate_unwind_handler(combined_cb, frame_size * wordSize, &prologue_registers);

      // Extend instruction section to cover adapter + LLVM code.
      combined_cb.insts()->set_end(combined_base + combined_size);

      // Generate exception handler stub
      generate_exception_handler(combined_cb, exc_handler_size);

      // Generate deopt handler (always needed)
      generate_deopt_handler(combined_cb, deopt_handler_size);

      if (target->is_static()) {
          // Static methods: both entry points point to adapter (no class check needed)
          offsets.set_value(CodeOffsets::Entry, 0);
          offsets.set_value(CodeOffsets::Verified_Entry, 0);
          offsets.set_value(CodeOffsets::OSR_Entry, 0);
      } else {
          // Non-static methods: Entry points to adapter (for class check),
          // Verified_Entry points to LLVM code (skip class check)
          offsets.set_value(CodeOffsets::Entry, 0);
          offsets.set_value(CodeOffsets::Verified_Entry, (int)(verified_entry_point - combined_base));
          offsets.set_value(CodeOffsets::OSR_Entry, 0);
      }

      offsets.set_value(CodeOffsets::UnwindHandler, adapter_size + effective_code_size);
      offsets.set_value(CodeOffsets::Exceptions, 0);
      offsets.set_value(CodeOffsets::Deopt,       exc_handler_size);

      // Register oop map
      recorder->generate_safepoint_and_describe_scope(env->debug_info(), adapter_size, frame_size);

      env->register_method(target,
                           entry_bci,
                           &offsets,
                           0,
                           &combined_cb,
                           frame_size,  // Pass calculated frame_size in words
                           &oopmaps,
                           &handler_table,
                           &inc_table,
                           this,
                           env->comp_level(),
                           false,
                           false);

      nmethod* nm = target->get_Method()->method_holder()->lookup_osr_nmethod(target->get_Method(), entry_bci, env->comp_level(), true);
      if (nm == NULL) {
          if (YuhuTraceInstalls) {
              tty->print_cr("Yuhu: Register osr method %s failed", base_name);
          }
          env->record_failure("osr nmethod creation failed: code() is NULL after register_method");
          return;
      }

      if (YuhuTraceInstalls) {
          tty->print_cr("Yuhu: Register osr method %s successfully, nmethod: code_begin=%p, code_end=%p", base_name,
                        nm->code_begin(), nm->code_end());
      }
  }

#if LLVM_VERSION_MAJOR >= 4
  // Free the temporary BufferBlob allocated in YuhuMemoryManager once nmethod is installed.
  // Safe to call without lock since nmethod has already copied the code.
  // Note: register_method already handles thread state transitions via VM_ENTRY_MARK,
  // so we don't need additional ThreadInVMfromNative here.
  // Removing the diagnostic block to avoid WX state issues on AArch64.
  
  release_last_code_blob_unlocked();
#endif
    // Release thread-local debug information recorder after compilation is complete
    // This frees the C heap memory and clears the TLS slot
    YuhuDebugInformationRecorder::release();

    // RT->remove() tears down definitions in the shared execution graph;
    // with more than one compiler thread it must hold the engine lock.
    {
      ThreadInVMfromNative tiv(JavaThread::current());
      MutexLocker locker(_p_impl->execution_engine_lock());
      if (auto Err = RT->remove()) {
          llvm::consumeError(std::move(Err));
      }
    }
}

void YuhuCompiler::free_compiled_method(address code) {
  // This method may only be called when the VM is at a safepoint.
  // All _thread_in_vm threads will be waiting for the safepoint to
  // finish with the exception of the VM thread, so we can consider
  // ourself the owner of the execution engine lock even though we
  // can't actually acquire it at this time.
  assert(Thread::current()->is_Compiler_thread(), "must be called by compiler thread");
  assert_locked_or_safepoint(CodeCache_lock);

  YuhuEntry *entry = (YuhuEntry *) code;
  entry->context()->push_to_free_queue(entry->function());
}

nmethod* YuhuCompiler::generate_native_wrapper(MacroAssembler* masm,
                                               methodHandle    target,
                                               int             compile_id,
                                               BasicType*      arg_types,
                                               BasicType       return_type) {
    assert(is_initialized(), "should be");
    ResourceMark rm;
    const char *name = methodname(
            target->klass_name()->as_utf8(), target->name()->as_utf8());

    // Create the code buffer and builder
    // Note: masm is MacroAssembler*, but YuhuCodeBuffer requires YuhuMacroAssembler&
    // Since YuhuMacroAssembler inherits from MacroAssembler, we can safely cast
    YuhuMacroAssembler* yuhu_masm = static_cast<YuhuMacroAssembler*>(masm);
    assert(yuhu_masm != NULL, "masm must be a YuhuMacroAssembler");
    YuhuCodeBuffer cb(*yuhu_masm);
    YuhuBuilder builder(&cb, NULL);  // no function context for native wrapper

    // Clear leftovers from previous wrapper builds out of the native
    // module (on the adapter-handler context, which is this thread's) so
    // that the module cloned below contains only this wrapper.  compile_method
    // used to wipe the native module as a side effect of its own erase;
    // with per-thread contexts the wipe must happen here, under the
    // adapter handler library lock that already protects this context.
    _p_impl->eraseFunctions();

    // Emit the entry point
    YuhuEntry *entry = (YuhuEntry *) cb.malloc(sizeof(YuhuEntry));

    // Build the LLVM IR for the method
    YuhuNativeWrapper *wrapper = YuhuNativeWrapper::build(
            &builder, target, name, arg_types, return_type);

    // Tracker creation mutates the shared JITDylib; serialize it with the
    // compiler threads through the engine lock.  The thread is in _thread_in_vm
    // here (generate_native_code below already relies on that for its own
    // MutexLocker), so no state transition is needed.
    llvm::orc::ResourceTrackerSP RT;
    {
      MutexLocker locker(_p_impl->execution_engine_lock());
      RT = _p_impl->jit()->getMainJITDylib().createResourceTracker();
    }

    // Generate native code (also handles symbol removal and RT->remove())
    _p_impl->generate_native_code(RT, entry, wrapper->function(), name);

    // Return the nmethod for installation in the VM
    return nmethod::new_native_nmethod(target,
                                       compile_id,
                                       masm->code(),
                                       0,
                                       0,
                                       wrapper->frame_size(),
                                       wrapper->receiver_offset(),
                                       wrapper->lock_offset(),
                                       wrapper->oop_maps());
}

void YuhuCompiler::release_last_code_blob_unlocked() {
    // Note: ORC JIT uses default memory management in stage 1
    // MemoryManager integration will be added in stage 2
    // For now, this is a no-op
}

const char* YuhuCompiler::methodname(const char* klass, const char* method) {
  char *buf = NEW_RESOURCE_ARRAY(char, strlen(klass) + 2 + strlen(method) + 1);

  char *dst = buf;
  for (const char *c = klass; *c; c++) {
    if (*c == '/')
      *(dst++) = '.';
    else
      *(dst++) = *c;
  }
  *(dst++) = ':';
  *(dst++) = ':';
  for (const char *c = method; *c; c++) {
    *(dst++) = *c;
  }
  *(dst++) = '\0';
  return buf;
}

const char* YuhuCompiler::funcname(const char *base_name) {
    // A millisecond timestamp alone is no longer unique once two compiler
    // threads can be naming functions at the same moment (and the same
    // method may be requeued after a failed install).  Mix in a process-
    // global atomic sequence so ORC symbol names can never collide.
    static volatile jint name_seq = 0;
    auto now = std::chrono::system_clock::now();
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
    std::ostringstream oss;
    oss << base_name << "_t" << ms << "_" << Atomic::add(1, &name_seq);
    std::string str = oss.str();  // Store string to avoid dangling pointer
    char *buf = NEW_RESOURCE_ARRAY(char, str.length() + 1);

    char *dst = buf;
    for (const char *c = str.c_str(); *c; c++) {
        if (*c == '/')
            *(dst++) = '.';
        else
            *(dst++) = *c;
    }
    *dst = '\0';  // Null-terminate
    return buf;
}

// ---- Path B (LLVM-IR inlining) per-method back-off: static delegation ----
// Called from compile_method's flatten-miss guard (record the caller) and from
// YuhuInlinePlanner (consult before assigning the llvm_inline strategy).
void YuhuCompiler::disable_llvm_inline(Method* m) {
  compiler()->_p_impl->disable_llvm_inline(m);
}

bool YuhuCompiler::llvm_inline_disabled(Method* m) {
  return compiler()->_p_impl->llvm_inline_disabled(m);
}

// Measure exception handler size (without actually generating code).
// Returns the exact byte size needed for the exception handler.
int YuhuCompiler::measure_exception_handler_size() {
  // Use a temporary buffer on the stack to measure
  CodeBuffer temp_cb("yuhu_measure_unwind_handler", 64 * K, 16 * K);
  YuhuMacroAssembler masm(&temp_cb);
  address start = masm.current_pc();

  // nop to ensure the return address points into the code area (same reason as C1)
  masm.write_inst("nop");

    // mark as not implemented, TODO
    masm.write_insts_stop("exception handler is not implemented");

  // Load the runtime entry address into a scratch register and call it.
  // Runtime1::handle_exception_from_callee_id expects:
  //   r0 = exception oop, r3 = throwing pc
  address runtime_entry = Runtime1::entry_for(Runtime1::handle_exception_from_callee_id);
  masm.write_insts_far_call(YuhuRuntimeAddress(runtime_entry));

  address end = masm.current_pc();
  return (int)(end - start);
}

int YuhuCompiler::generate_exception_handler(CodeBuffer& cb, int handler_size) {
    if (YuhuTraceInstalls) {
        tty->print_cr("Yuhu: Generating exception handler stub");
    }

  YuhuMacroAssembler masm(&cb);

  address handler_base = masm.start_a_stub(handler_size);
  assert(handler_base != NULL, "Not enough space for exception handler");

  // Record offset BEFORE the nop -- this is where the handler starts
  address start = masm.current_pc();

  // nop to ensure the return address points into the code area (same reason as C1)
  masm.write_inst("nop");

    // mark as not implemented, TODO
    masm.write_insts_stop("exception handler is not implemented");

  // Load the runtime entry address into a scratch register and call it.
  // Runtime1::handle_exception_from_callee_id expects:
  //   r0 = exception oop, r3 = throwing pc
  address runtime_entry = Runtime1::entry_for(Runtime1::handle_exception_from_callee_id);
  masm.write_insts_far_call(YuhuRuntimeAddress(runtime_entry));

  masm.end_a_stub();

  address end = masm.current_pc();
  return (int)(end - start);
}

// Generate unwind handler for propagating exceptions to callers
// This is required by JVM for all compiled methods, even those without try-catch
int YuhuCompiler::measure_unwind_handler_size(int frame_size_in_bytes, GrowableArray<PrologueStpRegistersInfo*>* prologue_registers) {
    CodeBuffer temp_cb("yuhu_measure_unwind_handler", 64 * K, 16 * K);
    YuhuMacroAssembler masm(&temp_cb);
    address start = masm.current_pc();

    YuhuLabel caller_is_not_yuhu;
    masm.write_inst_ldr(YuhuMacroAssembler::x0, YuhuAddress(YuhuMacroAssembler::sp, frame_size_in_bytes - wordSize));
    masm.write_insts_final_call_VM_leaf(CAST_FROM_FN_PTR(address, YuhuRuntime::is_yuhu_call_stub), YuhuMacroAssembler::x0);
    masm.write_inst_mov_reg(YuhuMacroAssembler::x8, YuhuMacroAssembler::x0);

    // 1. do epilogue regardless of caller's type
    prologue_registers->sort([](PrologueStpRegistersInfo** a, PrologueStpRegistersInfo** b) -> int {
        if ((*a)->sp_offset < (*b)->sp_offset) return -1;
        if ((*a)->sp_offset > (*b)->sp_offset) return 1;
        return 0;
    });

    YuhuMacroAssembler::YuhuRegisterOrFloatRegister* saved_registers = NEW_RESOURCE_ARRAY(YuhuMacroAssembler::YuhuRegisterOrFloatRegister,
                                                                                           prologue_registers->length() * 2);
    for (int i = 0; i < prologue_registers->length(); ++i) {
        PrologueStpRegistersInfo* ri = prologue_registers->at(i);
        saved_registers[i*2] = YuhuMacroAssembler::as_register(ri->Rt, ri->V, ri->opc);
        saved_registers[i*2+1] = YuhuMacroAssembler::as_register(ri->Rt2, ri->V, ri->opc);
    }
    masm.write_insts_remove_frame(frame_size_in_bytes, saved_registers, prologue_registers->length() * 2);

    masm.write_inst_cbz(YuhuMacroAssembler::x8, caller_is_not_yuhu);
    // 2. caller is yuhu, then just return - callee returns and caller checks pending exception and handle it
    masm.write_inst("ret");

    // 3. caller is not yuhu but c1/c2/interpreter, then go to normal unwind handler
    masm.pin_label(caller_is_not_yuhu);
    masm.write_inst_ldr(YuhuMacroAssembler::x0, YuhuAddress(YuhuMacroAssembler::x28, JavaThread::pending_exception_offset()));
    masm.write_inst_str(YuhuMacroAssembler::xzr, YuhuAddress(YuhuMacroAssembler::x28, JavaThread::pending_exception_offset()));
    masm.write_inst_str(YuhuMacroAssembler::xzr, YuhuAddress(YuhuMacroAssembler::x28, JavaThread::exception_oop_offset()));
    masm.write_inst_str(YuhuMacroAssembler::xzr, YuhuAddress(YuhuMacroAssembler::x28, JavaThread::exception_pc_offset()));

    // 4. Jump to Runtime1::unwind_exception_id.
    //    That stub uses lr to call SharedRuntime::exception_handler_for_return_address,
    //    which walks the caller's frame to locate its exception handler.
    //    On return it does: br <handler_addr>  with  x0=exception_oop, x3=throwing_pc.
    address runtime_entry = Runtime1::entry_for(Runtime1::unwind_exception_id);
    masm.write_insts_far_jump(YuhuRuntimeAddress(runtime_entry));
    masm.write_insts_stop("should not reach here");

    address end = masm.current_pc();

    return (int)(end - start);
}

int YuhuCompiler::generate_unwind_handler(CodeBuffer& cb, int frame_size_in_bytes, GrowableArray<PrologueStpRegistersInfo*>* prologue_registers) {
    if (YuhuTraceInstalls) {
        tty->print_cr("Yuhu: Generating unwind handler (frame_size_in_bytes=%d)", frame_size_in_bytes);
    }

    YuhuMacroAssembler masm(&cb);

    address start = masm.current_pc();

    YuhuLabel caller_is_not_yuhu;
    masm.write_inst_ldr(YuhuMacroAssembler::x0, YuhuAddress(YuhuMacroAssembler::sp, frame_size_in_bytes - wordSize));
    masm.write_insts_final_call_VM_leaf(CAST_FROM_FN_PTR(address, YuhuRuntime::is_yuhu_call_stub), YuhuMacroAssembler::x0);
    masm.write_inst_mov_reg(YuhuMacroAssembler::x8, YuhuMacroAssembler::x0);

    // 1. do epilogue regardless of caller's type
    prologue_registers->sort([](PrologueStpRegistersInfo** a, PrologueStpRegistersInfo** b) -> int {
        if ((*a)->sp_offset < (*b)->sp_offset) return -1;
        if ((*a)->sp_offset > (*b)->sp_offset) return 1;
        return 0;
    });

    YuhuMacroAssembler::YuhuRegisterOrFloatRegister* saved_registers = NEW_RESOURCE_ARRAY(YuhuMacroAssembler::YuhuRegisterOrFloatRegister,
                                                                                          prologue_registers->length() * 2);
    for (int i = 0; i < prologue_registers->length(); ++i) {
        PrologueStpRegistersInfo* ri = prologue_registers->at(i);
        saved_registers[i*2] = YuhuMacroAssembler::as_register(ri->Rt, ri->V, ri->opc);
        saved_registers[i*2+1] = YuhuMacroAssembler::as_register(ri->Rt2, ri->V, ri->opc);
    }
    masm.write_insts_remove_frame(frame_size_in_bytes, saved_registers, prologue_registers->length() * 2);

    masm.write_inst_cbz(YuhuMacroAssembler::x8, caller_is_not_yuhu);
    // 2. caller is yuhu, then just return - callee returns and caller checks pending exception and handle it
    masm.write_inst("ret");

    // 3. caller is not yuhu but c1/c2/interpreter, then go to normal unwind handler
    masm.pin_label(caller_is_not_yuhu);
    masm.write_inst_ldr(YuhuMacroAssembler::x0, YuhuAddress(YuhuMacroAssembler::x28, JavaThread::pending_exception_offset()));
    masm.write_inst_str(YuhuMacroAssembler::xzr, YuhuAddress(YuhuMacroAssembler::x28, JavaThread::pending_exception_offset()));
    masm.write_inst_str(YuhuMacroAssembler::xzr, YuhuAddress(YuhuMacroAssembler::x28, JavaThread::exception_oop_offset()));
    masm.write_inst_str(YuhuMacroAssembler::xzr, YuhuAddress(YuhuMacroAssembler::x28, JavaThread::exception_pc_offset()));

    // 4. Jump to Runtime1::unwind_exception_id.
    //    That stub uses lr to call SharedRuntime::exception_handler_for_return_address,
    //    which walks the caller's frame to locate its exception handler.
    //    On return it does: br <handler_addr>  with  x0=exception_oop, x3=throwing_pc.
    address runtime_entry = Runtime1::entry_for(Runtime1::unwind_exception_id);
    masm.write_insts_far_jump(YuhuRuntimeAddress(runtime_entry));
    masm.write_insts_stop("should not reach here");

    address end = masm.current_pc();

    return (int)(end - start);
}

// Measure deopt handler size (without actually generating code).
// Returns the exact byte size needed for the deopt handler.
int YuhuCompiler::measure_deopt_handler_size() {
  // Use a temporary buffer on the stack to measure
  CodeBuffer temp_cb("yuhu_measure_deopt_handler", 64 * K, 16 * K);
  YuhuMacroAssembler masm(&temp_cb);
  address start = masm.current_pc();

  // adr lr, . -- set lr to the current PC (this is the "return address" for deopt)
  masm.write_inst_adr(YuhuMacroAssembler::lr, masm.current_pc());

  // Load deopt unpack address and jump
  address deopt_unpack = SharedRuntime::deopt_blob()->unpack();
  masm.write_insts_far_jump(YuhuRuntimeAddress(deopt_unpack));

  address end = masm.current_pc();
  return (int)(end - start);
}

int YuhuCompiler::generate_deopt_handler(CodeBuffer& cb, int handler_size) {
    if (YuhuTraceInstalls) {
        tty->print_cr("Yuhu: Generating deopt handler stub");
    }

  YuhuMacroAssembler masm(&cb);

  address handler_base = masm.start_a_stub(handler_size);
  assert(handler_base != NULL, "Not enough space for deopt handler");

  // Record offset BEFORE the nop -- this is where the handler starts
  address start = masm.current_pc();

  // adr lr, . -- set lr to the current PC (this is the "return address" for deopt)
  masm.write_inst_adr(YuhuMacroAssembler::lr, masm.current_pc());

  // Load deopt unpack address and jump
  address deopt_unpack = SharedRuntime::deopt_blob()->unpack();
  masm.write_insts_far_jump(YuhuRuntimeAddress(deopt_unpack));

  masm.end_a_stub();

  address end = masm.current_pc();
  return (int)(end - start);
}
