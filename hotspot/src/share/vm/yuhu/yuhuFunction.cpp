/*
 * Copyright (c) 1999, 2013, Oracle and/or its affiliates. All rights reserved.
 * Copyright 2008, 2009 Red Hat, Inc.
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
#include "asm/yuhu/yuhu_macroAssembler.hpp"
#include "ci/ciTypeFlow.hpp"
#include "code/debugInfo.hpp"
#include "code/location.hpp"
#include "memory/allocation.hpp"
#include "oops/method.hpp"
#include "runtime/sharedRuntime.hpp"
#include "utilities/debug.hpp"
#ifdef TARGET_ARCH_aarch64
#include "register_aarch64.hpp"
#endif
#include "yuhu/llvmHeaders.hpp"
#include "yuhu/llvmValue.hpp"
#include "yuhu/yuhuBuilder.hpp"
#include "yuhu/yuhuEntry.hpp"
#include "yuhu/yuhuFunction.hpp"
#include "yuhu/yuhuInlinePlanner.hpp"
#include "yuhu/yuhuState.hpp"
#include "yuhu/yuhuTopLevelBlock.hpp"
#include "yuhu/yuhu_globals.hpp"

using namespace llvm;

// Generate function signature for normal entry based on Java method parameters
// According to 021 design: LLVM function parameters directly correspond to Java method parameters
// For static methods: first parameter is NULL (x0), then Java parameters
// Method* and Thread* are read from registers (x12, x28), not passed as parameters
llvm::FunctionType* YuhuFunction::generate_normal_entry_point_type() const {
  std::vector<llvm::Type*> params;
  
  // For static methods, first parameter is NULL (x0 in AArch64 calling convention)
  // This is because i2c adapter passes NULL in x0 for static methods
  if (is_static()) {
    params.push_back(YuhuType::intptr_type());  // void* null (x0)
  } else {
    // Non-static: need dummy in x0 to align with Java calling convention
    // x0 = dummy/return value slot (unused)
    // x1 = this (first actual parameter)
    // x2+ = other parameters
    params.push_back(YuhuType::intptr_type());  // Dummy in x0
    params.push_back(YuhuType::oop_addrspace1_type());     // FIXED - should GC, this in x1
  }
  
  // Add Java method parameters
  ciSignature* sig = target()->signature();
  int param_count = sig->count();
  for (int i = 0; i < param_count; i++) {
    ciType* param_type = sig->type_at(i);
    llvm::Type* llvm_type = YuhuType::to_stackType(param_type);
    params.push_back(llvm_type);
  }
  
  // Return type must match the Java method's return type so the LLVM `ret`
  // value is placed in the correct register per AArch64 ABI:
  //   T_INT/T_BOOLEAN/T_BYTE/T_SHORT/T_CHAR -> i32 (low 32 bits, w0)
  //   T_LONG                                  -> i64 (full x0)
  //   T_FLOAT                                 -> float (s0)
  //   T_DOUBLE                                -> double (d0)
  //   T_OBJECT/T_ARRAY                        -> ptr addrspace(1) (x0, RS4GC tracked)
  //   T_VOID                                  -> void
  BasicType ret_basic = target()->return_type()->basic_type();
  llvm::Type* ret_llvm = (ret_basic == T_VOID)
                            ? YuhuType::void_type()
                            : YuhuType::to_stackType(ret_basic);
  return FunctionType::get(ret_llvm, params, false);
}

// Inlinee signature: no dummy x0 slot, since an inlinee is never called from
// generated code directly (AlwaysInlinerPass always flattens the call away
// before codegen), so it doesn't need to match the AArch64 HotSpot calling
// convention's register layout -- just the natural Java-level parameter list.
llvm::FunctionType* YuhuFunction::generate_inlinee_entry_point_type() const {
  std::vector<llvm::Type*> params;

  if (!is_static()) {
    params.push_back(YuhuType::oop_addrspace1_type());  // this
  }

  ciSignature* sig = target()->signature();
  int param_count = sig->count();
  for (int i = 0; i < param_count; i++) {
    ciType* param_type = sig->type_at(i);
    params.push_back(YuhuType::to_stackType(param_type));
  }

  BasicType ret_basic = target()->return_type()->basic_type();
  llvm::Type* ret_llvm = (ret_basic == T_VOID)
                            ? YuhuType::void_type()
                            : YuhuType::to_stackType(ret_basic);
  return FunctionType::get(ret_llvm, params, false);
}

// Find an already-built inlinee for `target` among this function's cached
// inlinees, or build (and cache) a fresh one.  Building an inlinee runs a
// full nested YuhuFunction::initialize() -- which repurposes the single,
// compilation-wide YuhuBuilder instance -- so the builder's insert position
// and "current function" pointer must be saved and restored around the call,
// otherwise the caller's own IR would be emitted into the wrong function /
// at the wrong place when control returns here.
//
// A Path B inlinee may itself hold inlineees: YuhuInlinePlanner::walk_bytecodes
// records a multi-level tree (up to YuhuMaxInlineLevel) and YuhuTopLevelBlock::
// do_call routes a depth-2+ invoke site found through the inlinee's own
// YuhuInlineNode to do_llvm_inline_call, which reaches here with `this` being
// that inlinee.  Each function caches inlinees against its OWN _inlinees list,
// keyed by the invoke-site node; the save/restore around build_inlinee keeps
// the shared builder correct across the nesting, and AlwaysInlinerPass flattens
// every alwaysinline function module-wide regardless of which YuhuFunction
// references it, so a nested inlinee needs no special handling downstream.
YuhuFunction* YuhuFunction::get_or_build_inlinee(YuhuInlineTree* inline_tree, YuhuInlineNode* inline_node, const char* name) {
  ciMethod* target = inline_node->method();

  // Key the cache by the invoke-site YuhuInlineNode, NOT by target method.  The
  // same method may be inlined at several distinct caller bcis (e.g. ResolvableType
  // .forClass at bci 29 and bci 260 in getTypeForFactoryBean); each site must own
  // its own inlinee function so it gets its own statepoint ids, deopt bundle and
  // frame layout.  Reusing across sites by target method makes a later site's
  // safepoint poll resolve to the FIRST-built site's frame description in
  // YuhuDebugInformationRecorder::generate_safepoint_and_describe_scope (the
  // shared inline node's bci() is frozen at build time, so "bci makes unique
  // match" picks the wrong caller bundle), over/under-claiming OopMap slots and
  // tripping GC "found non oop pointer".  do_llvm_inline_call already passes a
  // per-site node (find_child_by_bci), so this lookup was the only reason sites
  // collapsed.  The AlwaysInliner clones the body into the caller per call site
  // anyway, so this does not grow emitted code size.
  for (int i = 0; i < _inlinees.length(); i++) {
    YuhuInlineNodeOrMethod* site = _inlinees.at(i)->inline_node_or_method();
    if (site != NULL && site->is_inline_node() && site->as_inline_node() == inline_node) {
      return _inlinees.at(i);
    }
  }

  llvm::IRBuilder<>::InsertPoint saved_ip = builder()->saveIP();
  YuhuFunction* saved_function = builder()->function();

  YuhuFunction* inlinee = YuhuFunction::build_inlinee(env(), builder(), target->get_flow_analysis(), name, inline_tree, inline_node);

  builder()->restoreIP(saved_ip);
  builder()->set_function(saved_function);

  _inlinees.append(inlinee);
  return inlinee;
}

void YuhuFunction::initialize(const char *name) {
  // Set the function pointer in builder so it can access deoptimization stub
  builder()->set_function(this);
  
  _function = Function::Create(
    entry_point_type(),
    Function::ExternalLinkage,  // Changed from InternalLinkage to ExternalLinkage
                                // InternalLinkage functions are not exported to symbol table,
                                // making them invisible to ORC JIT lookup
                                // Use Function::ExternalLinkage instead of GlobalVariable::ExternalLinkage
    name,
    YuhuContext::current().module());  // Pass Module so Function is added automatically

  if (_is_inlinee) {
    // An inlinee is a private helper that always gets flattened into its
    // caller before codegen, so it must NOT be exported to the symbol table
    // (unlike the outermost function above) and must carry the alwaysinline
    // hint that YuhuCompiler::compile_method's AlwaysInlinerPass relies on.
    _function->setLinkage(Function::InternalLinkage);
    _function->addFnAttr(Attribute::AlwaysInline);
  }

  // CRITICAL: Force LLVM to generate frame pointer (x29) setup
  // Without this, LLVM only saves x29/x30 but doesn't set x29 = sp
  // This is needed for proper debugging, stack walking, and exception handling
  _function->addFnAttr(llvm::Attribute::get(
    YuhuContext::current(),
    "frame-pointer",
    "all"));  // "all" means force frame pointer in all functions
  
  // Set GC strategy for RS4GC statepoint infrastructure
  _function->setGC("statepoint-example");
  
  // Debug: Print linkage value to verify it's set correctly
  // In LLVM, ExternalLinkage should be 6, InternalLinkage should be 0
  int linkage_value = (int)_function->getLinkage();
  if (YuhuTraceFunction) {
    tty->print_cr("YuhuFunction: Created function %s with linkage %d (ExternalLinkage expected: 6)", 
                   name, linkage_value);
  }
  
  // Verify linkage was set correctly
  // Note: In some LLVM versions, ExternalLinkage might be 0, but we want ExternalLinkage
  // (Skipped for inlinees, whose InternalLinkage was just set deliberately above
  // and must not be reverted.)
  if (!_is_inlinee && _function->getLinkage() != Function::ExternalLinkage) {
    // If linkage is not ExternalLinkage, explicitly set it
    _function->setLinkage(Function::ExternalLinkage);
    if (YuhuTraceFunction) {
      tty->print_cr("YuhuFunction: Linkage was %d, explicitly set to ExternalLinkage (%d)", 
                     linkage_value, (int)_function->getLinkage());
    }
  }

  // Register reservation for x19-x28 is configured globally via the TargetMachine (-mattr).

  // Get our arguments
  // Both normal and OSR entry use the same function signature:
  //   Instance: (dummy_x0, this, params...) -> return_type
  //   Static:   (dummy_x0, params...) -> return_type
  // For OSR, the adapter extracts locals from the OSR buffer and places them
  // into the same registers as normal entry.
  Function::arg_iterator ai = function()->arg_begin();
  llvm::Value *method = NULL;
  
  // For static methods, skip the first parameter (NULL)
  // IMPORTANT: the dummy-x0 slot lives only in generate_normal_entry_point_
  // type (see that function); generate_inlinee_entry_point_type omits it
  // entirely.  For a static inlinee with zero Java params the LLVM arg list
  // is empty, so ai++ would dereference arg_end() (yielding a null Argument*)
  // and setName would fault at offset 8 -- see test_yuhu/hs_err_pid84223.log
  // where a static, 0-arg inlinee of java.net.URL::getURLStreamHandler
  // crashed YuhuFunction::initialize.  Guarding on !_is_inlinee mirrors the
  // same rule already enforced at the dummy-x0 SAVE site (~line 250).
  if (is_static() && !_is_inlinee) {
    llvm::Argument *null_arg = ai++;
    null_arg->setName("null_arg");
    // Don't use null_arg, it's just a placeholder for x0
  }
  
  // Java method parameters are now direct function parameters
  // They will be used directly as local variables in YuhuNormalEntryCacher
  // No need to store them here, they're already in the function signature
  
  // Thread* is read from register x28 (callee-saved, ABI-guaranteed per-thread).
  // Method* is NOT read from x12: x12 is a caller-saved scratch register and is
  // only the interpreter's rmethod, left undefined across compiled-to-compiled
  // calls, so reading it at entry is not a reliable source.  The nmethod
  // statically knows its own Method*, so we bake a compile-time constant instead
  // (see the CreateInlineMetadata calls below).  Neither is passed as a parameter.
  
  // CRITICAL: We need to create thread_ptr EARLY (before creating blocks)
  // because YuhuTopLevelBlock objects use copy constructor which copies _thread.
  // If _thread is NULL when blocks are created, they will have NULL _thread forever.
  // 
  // However, we also need thread_ptr to be in the entry basic block to dominate all uses.
  // Solution: Create a temporary entry basic block NOW, create thread_ptr in it,
  // set _thread, then create blocks. Later, we'll use this same entry block or create a new one.
  
  // Create entry basic block early
  llvm::BasicBlock* early_entry_block = NULL;
  if (function()->empty()) {
    early_entry_block = llvm::BasicBlock::Create(
      YuhuContext::current(),
      "entry",
      function());
    builder()->SetInsertPoint(early_entry_block);

    // Skip the dummy-x0 save for inlinees: their signature has no dummy x0
    // slot at all (see generate_inlinee_entry_point_type), and the fixed-ID
    // X0_SP_ALLOCA_STATEPOINT_ID stackmap below is a compilation-wide
    // singleton that must belong to the outermost function only.
    if (!_is_inlinee) {
      llvm::Value *p7_arg = builder()->CreateReadX0Register(); // 8th int argument

      // Have to save 8th int-like argument immediately at beginning to entry
      // Can't wait in CreateBuildAndPushFrame method, so create new alloca here to save x0
      _x0_slot = builder()->CreateAlloca(YuhuType::intptr_type(), ConstantInt::get(YuhuType::intptr_type(), 1), "x0_sp");

      std::vector<llvm::Value*> live_values;
      live_values.push_back(_x0_slot);
      builder()->CreateStackMap(X0_SP_ALLOCA_STATEPOINT_ID, 0, live_values); // create stack map to locate the offset from sp/fp

      builder()->CreateStore(p7_arg, _x0_slot);
    }

    // Create thread_ptr in this entry block
    llvm::Value *thread_int = builder()->CreateReadThreadRegister();
    llvm::Value *thread = builder()->CreateIntToPtr(
      thread_int,
      PointerType::getUnqual(YuhuType::thread_type()), // FIXED - JavaThread* is allocated in C heap
      "thread_ptr");
    set_thread(thread);

    // Create method_ptr as well -- a compile-time constant Method* for THIS scope
    // (the outer function and, because initialize() runs per Path-B inlinee too,
    // each inlinee itself via target()), instead of the caller-saved x12 register.
    method = builder()->CreateInlineMetadata(
      target()->get_Method(),
      YuhuType::Method_type(),
      "method_ptr");
  } else {
    // Function already has basic blocks (should not happen)
    // But if it does, try to set thread from existing blocks
    method = NULL;
  }
  
  // base_pc is no longer needed (can be read from PC register if needed in the future)
  // For now, set to NULL
  code_buffer()->set_base_pc(NULL);

  // CRITICAL: Create unified exit block BEFORE creating stack
  // This ensures that stack overflow check can jump to it
  // This applies to both normal and OSR compilation.
  _unified_exit_block = NULL;
  _return_slot = NULL;
  // Create unified exit block now
  // Return slot will be set after stack creation (reuses pc_slot in frame header)
  _unified_exit_block = llvm::BasicBlock::Create(
    YuhuContext::current(),
    "unified_exit",
    function());

  // NOTE: No ret instruction created here yet.
  // The ret will be added after stack creation when return_slot_addr is available.
  // See the code below which adds the ret after _return_slot is assigned.

  // Create the list of blocks
  set_block_insertion_point(NULL);
  _blocks = NEW_RESOURCE_ARRAY(YuhuTopLevelBlock*, block_count());
  for (int i = 0; i < block_count(); i++) {
    ciTypeFlow::Block *b = flow()->pre_order_at(i);

    // Work around a bug in pre_order_at() that does not return
    // the correct pre-ordering.  If pre_order_at() were correct
    // this line could simply be:
    // _blocks[i] = new YuhuTopLevelBlock(this, b);
    _blocks[b->pre_order()] = new YuhuTopLevelBlock(this, b);
  }

  // Walk the tree from the start block to determine which
  // blocks are entered and which blocks require phis
  YuhuTopLevelBlock *start_block = block(flow()->start_block_num());
  if (is_osr() && start_block->stack_depth_at_entry() != 0) {
    env()->record_method_not_compilable("can't compile OSR block with incoming stack-depth > 0");
    return;
  }
  assert(start_block->start() == flow()->start_bci(), "blocks out of order");

  start_block->enter();

  // Initialize all entered blocks
  for (int i = 0; i < block_count(); i++) {
    if (block(i)->entered()) {
      block(i)->initialize();
    }
  }

  // Create and push our stack frame
  // method_ptr and thread_ptr should already be created in early_entry_block
  
  // Use the early entry block if it exists, otherwise create a new one
  llvm::BasicBlock* stack_frame_block = NULL;
  if (!function()->empty() && function()->front().getName() == "entry") {
    // Reuse the early entry block we created
    stack_frame_block = &function()->front();
    builder()->SetInsertPoint(stack_frame_block);
    set_block_insertion_point(NULL);
  } else {
    // Create a new entry basic block
    if (function()->empty()) {
      stack_frame_block = llvm::BasicBlock::Create(
        YuhuContext::current(),
        "entry",
        function());
      set_block_insertion_point(NULL);
    } else {
      set_block_insertion_point(&function()->front());
      stack_frame_block = CreateBlock();
    }
    builder()->SetInsertPoint(stack_frame_block);

    // Should already be set in early_entry_block
    if (method == NULL || thread() == NULL) {
      // Fallback: create them now if they weren't created earlier
      if (method == NULL) {
        method = builder()->CreateInlineMetadata(
          target()->get_Method(),
          YuhuType::Method_type(),
          "method_ptr");
      }
      if (thread() == NULL) {
        llvm::Value *thread_int = builder()->CreateReadThreadRegister();
        llvm::Value *thread = builder()->CreateIntToPtr(
          thread_int,
          PointerType::getUnqual(YuhuType::thread_type()), // FIXED - JavaThread* is allocated in C heap
          "thread_ptr");
        set_thread(thread);
      }
    }
  }
  
  // Now create YuhuStack - at this point, _thread should be set for both OSR and normal entry
  // The stack will use the inline tree to calculate total frame size
  _stack = YuhuStack::CreateBuildAndPushFrame(this, method, _is_inlinee);

  // Set return slot to pc_slot in frame header (for non-void methods)
  // This applies to both normal and OSR compilation.
  if (_unified_exit_block != NULL) {
      // Now create the ret instruction in the unified exit block
      llvm::BasicBlock* orig_insert_block = builder()->GetInsertBlock();
      builder()->SetInsertPoint(_unified_exit_block);

      BasicType ret_type = target()->return_type()->basic_type();

      if (ret_type == T_VOID) {
          builder()->CreateRetVoid();
      } else {
          _return_slot = stack()->return_slot_addr();

          llvm::Type* ret_llvm_type = YuhuType::to_stackType(ret_type);
          
          // Handle different return types from intptr slot
          if (ret_type == T_OBJECT || ret_type == T_ARRAY) {
              // Load the oop directly as ptr addrspace(1).  Loading as i64 +
              // inttoptr would hide the reference in an integer, invisible to
              // RS4GC liveness (the module DataLayout carries no -ni marker).
              builder()->CreateRet(builder()->CreateLoad(ret_llvm_type, _return_slot));
          } else if (ret_type == T_FLOAT) {
              // Load directly as float (32-bit) from the return slot
              // On little-endian AArch64, the float occupies the low 32 bits of the 8-byte slot
              llvm::Value* loaded = builder()->CreateLoad(ret_llvm_type, _return_slot);
              builder()->CreateRet(loaded);
          } else if (ret_type == T_DOUBLE) {
              // Load as i64, then bitcast to FP type
              llvm::Value* loaded = builder()->CreateLoad(YuhuType::intptr_type(), _return_slot);
              builder()->CreateRet(builder()->CreateBitCast(loaded, ret_llvm_type));
          } else {
              // T_INT, T_LONG, etc. — direct load
              builder()->CreateRet(builder()->CreateLoad(ret_llvm_type, _return_slot));
          }
      }

      // Restore original insert point
      if (orig_insert_block) {
          builder()->SetInsertPoint(orig_insert_block);
      }
  }

  // NOTE: We no longer call CreateResetLastJavaFrame() here.
  // The last_Java_sp/fp/pc are set directly in yuhuStack.cpp::initialize()
  // using inline assembly at the very beginning of the function.
  // Resetting them here would overwrite the correct values.

  // Create the entry state
  // Path B inlinee: YuhuInlineEntryState binds parameters directly to the
  //   inlinee's llvm::Argument* list -- the inlinee's function signature
  //   (generate_inlinee_entry_point_type) has no dummy x0 and no AArch64
  //   caller-ABI layout, so YuhuNormalEntryCacher's register/x0-spill/stack-
  //   arg reads do not apply (see hs_err_pid64956.log -- reusing the normal
  //   cacher walked arg_iterator past the true end and crashed inside
  //   llvm::Type::getTypeID() with a garbage Type*).
  // Normal entry: YuhuNormalEntryState (parameter locals, bound via ABI).
  // OSR entry:    YuhuOSREntryState (all live locals, read from frame slots).
  YuhuState *entry_state;
  if (_is_inlinee) {
    entry_state = new YuhuInlineEntryState(start_block, method);
  } else if (is_osr()) {
    entry_state = new YuhuOSREntryState(start_block, method);
  } else {
    entry_state = new YuhuNormalEntryState(start_block, method);
  }

  // Lock if necessary (skip for OSR - lock already held from interpreter)
  if (is_synchronized() && !is_osr()) {
    YuhuTopLevelBlock *locker =
      new YuhuTopLevelBlock(this, start_block->ciblock());
    locker->add_incoming(entry_state);

    set_block_insertion_point(start_block->entry_block());
    locker->acquire_method_lock();

    entry_state = locker->current_state();
  }

  // Transition into the method proper
  start_block->add_incoming(entry_state);

    // Method entry safepoint poll: inserted after final SP allocation, last_Java_sp setup,
    // and argument copying — before transitioning into bytecode blocks.
    // This matches C2's sequence: build_frame() -> set_frame_complete() -> safepoint_poll.
    // Not applicable to an inlinee: it has no frame anchor of its own (see the
    // "is_inlinee" note in YuhuStack::CreateBuildAndPushFrame) so it must never
    // poll; YuhuInliner::is_llvm_inlineable also guarantees B has no loops, so
    // the only other place a poll could sneak in (maybe_add_backedge_safepoint)
    // can't trigger either.
    if (!is_osr() && !_is_inlinee) {
        start_block->maybe_add_safepoint(true);
    }

  builder()->CreateBr(start_block->entry_block());

  // Parse the blocks
  for (int i = 0; i < block_count(); i++) {
    if (!block(i)->entered())
      continue;

    if (i + 1 < block_count())
      set_block_insertion_point(block(i + 1)->entry_block());
    else
      set_block_insertion_point(NULL);

    block(i)->emit_IR();
  }
  do_deferred_zero_checks();
}

class DeferredZeroCheck : public YuhuTargetInvariants {
 public:
  DeferredZeroCheck(YuhuTopLevelBlock* block, YuhuValue* value)
    : YuhuTargetInvariants(block),
      _block(block),
      _value(value),
      _bci(block->bci()),
      _state(block->current_state()->copy()),
      _check_block(builder()->GetInsertBlock()),
      _continue_block(function()->CreateBlock("not_zero")) {
    builder()->SetInsertPoint(continue_block());
  }

 private:
  YuhuTopLevelBlock* _block;
  YuhuValue*         _value;
  int                 _bci;
  YuhuState*         _state;
  BasicBlock*         _check_block;
  BasicBlock*         _continue_block;

 public:
  YuhuTopLevelBlock* block() const {
    return _block;
  }
  YuhuValue* value() const {
    return _value;
  }
  int bci() const {
    return _bci;
  }
  YuhuState* state() const {
    return _state;
  }
  BasicBlock* check_block() const {
    return _check_block;
  }
  BasicBlock* continue_block() const {
    return _continue_block;
  }

 public:
  YuhuFunction* function() const {
    return block()->function();
  }

 public:
  void process() const {
    builder()->SetInsertPoint(check_block());
    block()->do_deferred_zero_check(value(), bci(), state(), continue_block());
  }
};

void YuhuFunction::add_deferred_zero_check(YuhuTopLevelBlock* block,
                                            YuhuValue*         value) {
  deferred_zero_checks()->append(new DeferredZeroCheck(block, value));
}

void YuhuFunction::do_deferred_zero_checks() {
  for (int i = 0; i < deferred_zero_checks()->length(); i++)
    deferred_zero_checks()->at(i)->process();
}

// Get or create the unified exit block for all return paths
llvm::BasicBlock* YuhuFunction::unified_exit_block() {
  if (_unified_exit_block == NULL) {
    // Create the unified exit block
    _unified_exit_block = llvm::BasicBlock::Create(
      YuhuContext::current(),
      "unified_exit",
      function());

    // Set insert point to the exit block
    llvm::BasicBlock* orig_insert_block = builder()->GetInsertBlock();
    builder()->SetInsertPoint(_unified_exit_block);

    // Insert the epilogue marker (will be replaced with "add sp, x29, #0" after compilation)
//    builder()->CreateEpiloguePlaceholder();

    // Create ret instruction matching the actual function return type.
    BasicType ret_type = target()->return_type()->basic_type();
    if (ret_type == T_VOID) {
      builder()->CreateRetVoid();
    } else {
      // Use return_slot for OSR case too
      if (_return_slot == NULL) {
        _return_slot = stack()->return_slot_addr();
      }
      llvm::Type* ret_llvm_type = YuhuType::to_stackType(ret_type);
      
      // Handle different return types from intptr slot
      if (ret_type == T_OBJECT || ret_type == T_ARRAY) {
          // Load the oop directly as ptr addrspace(1) (see non-OSR exit above)
          builder()->CreateRet(builder()->CreateLoad(ret_llvm_type, _return_slot));
      } else if (ret_type == T_FLOAT || ret_type == T_DOUBLE) {
          llvm::Value* loaded = builder()->CreateLoad(YuhuType::intptr_type(), _return_slot);
          builder()->CreateRet(builder()->CreateBitCast(loaded, ret_llvm_type));
      } else {
          builder()->CreateRet(builder()->CreateLoad(ret_llvm_type, _return_slot));
      }
    }

    // Restore original insert point
    if (orig_insert_block) {
      builder()->SetInsertPoint(orig_insert_block);
    }
  } else {
    // Already created in initialize(), just return it
  }

  return _unified_exit_block;
}
