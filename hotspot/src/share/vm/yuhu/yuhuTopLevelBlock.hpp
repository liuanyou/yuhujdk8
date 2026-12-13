/*
 * Copyright (c) 1999, 2010, Oracle and/or its affiliates. All rights reserved.
 * Copyright 2008, 2009, 2010 Red Hat, Inc.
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

#ifndef SHARE_VM_YUHU_YUHUTOPLEVELBLOCK_HPP
#define SHARE_VM_YUHU_YUHUTOPLEVELBLOCK_HPP

#include "ci/ciStreams.hpp"
#include "ci/ciType.hpp"
#include "ci/ciTypeFlow.hpp"
#include "interpreter/bytecodes.hpp"
#include "memory/allocation.hpp"
#include "yuhu/llvmHeaders.hpp"
#include "yuhu/yuhuBlock.hpp"
#include "yuhu/yuhuBuilder.hpp"
#include "yuhu/yuhuFunction.hpp"
#include "yuhu/yuhuState.hpp"
#include "yuhu/yuhuValue.hpp"

class YuhuTopLevelBlock : public YuhuBlock {
 friend class YuhuFunction;
 public:
  YuhuTopLevelBlock(YuhuFunction* function, ciTypeFlow::Block* ciblock)
    : YuhuBlock(function),
      _function(function),
      _ciblock(ciblock),
      _entered(false),
      _has_trap(false),
      _needs_phis(false),
      _entry_state(NULL),
      _entry_block(NULL) {}

 private:
  YuhuFunction*     _function;
  ciTypeFlow::Block* _ciblock;

 public:
  YuhuFunction* function() const {
    return _function;
  }
  ciTypeFlow::Block* ciblock() const {
    return _ciblock;
  }

  // Function properties
 public:
  YuhuStack* stack() const {
    return function()->stack();
  }

  // Typeflow properties
 public:
  int index() const {
    return ciblock()->pre_order();
  }
  bool is_backedge_copy() const {
    return ciblock()->is_backedge_copy();
  }
  int stack_depth_at_entry() const {
    return ciblock()->stack_size();
  }
  ciType* local_type_at_entry(int index) const {
    return ciblock()->local_type_at(index);
  }
  ciType* stack_type_at_entry(int slot) const {
    return ciblock()->stack_type_at(slot);
  }
  int start() const {
    return ciblock()->start();
  }
  int limit() const {
    return ciblock()->limit();
  }
  bool falls_through() const {
    return ciblock()->control() == ciBlock::fall_through_bci;
  }
  int num_successors() const {
    return ciblock()->successors()->length();
  }
  YuhuTopLevelBlock* successor(int index) const {
    return function()->block(ciblock()->successors()->at(index)->pre_order());
  }
  YuhuTopLevelBlock* bci_successor(int bci) const;

  // Exceptions
 private:
  GrowableArray<ciExceptionHandler*>* _exc_handlers;
  GrowableArray<YuhuTopLevelBlock*>* _exceptions;

 private:
  void compute_exceptions();

 private:
  int num_exceptions() const {
    return _exc_handlers->length();
  }
  ciExceptionHandler* exc_handler(int index) const {
    return _exc_handlers->at(index);
  }
  YuhuTopLevelBlock* exception(int index) const {
    return _exceptions->at(index);
  }

  // Traps
 private:
  bool _has_trap;
  int  _trap_request;
  int  _trap_bci;

  void set_trap(int trap_request, int trap_bci) {
    assert(!has_trap(), "shouldn't have");
    _has_trap     = true;
    _trap_request = trap_request;
    _trap_bci     = trap_bci;
  }

 private:
  bool has_trap() {
    return _has_trap;
  }
  int trap_request() {
    assert(has_trap(), "should have");
    return _trap_request;
  }
  int trap_bci() {
    assert(has_trap(), "should have");
    return _trap_bci;
  }

 private:
  void scan_for_traps();

 private:
  bool static_field_ok_in_clinit(ciField* field);

  // Entry state
 private:
  bool _entered;
  bool _needs_phis;

 public:
  bool entered() const {
    return _entered;
  }
  bool needs_phis() const {
    return _needs_phis;
  }

 private:
  void enter(YuhuTopLevelBlock* predecessor, bool is_exception);

 public:
  void enter() {
    enter(NULL, false);
  }

 private:
  YuhuState* _entry_state;

 private:
  YuhuState* entry_state();

 private:
  llvm::BasicBlock* _entry_block;

 public:
  llvm::BasicBlock* entry_block() const {
    return _entry_block;
  }

 public:
  void initialize();

 public:
  void add_incoming(YuhuState* incoming_state);

  // Method
 public:
  llvm::Value* method() {
    return current_state()->method();
  }

  // Temporary oop storage
 public:
  void set_oop_tmp(llvm::Value* value) {
    assert(value, "value must be non-NULL (will be reset by get_oop_tmp)");
    assert(!current_state()->oop_tmp(), "oop_tmp gets and sets must match");
    current_state()->set_oop_tmp(value);
  }
  llvm::Value* get_oop_tmp() {
    llvm::Value* value = current_state()->oop_tmp();
    assert(value, "oop_tmp gets and sets must match");
    current_state()->set_oop_tmp(NULL);
    return value;
  }

  // Cache and decache
 private:
  void decache_for_Java_call(ciMethod* callee, uint64_t statepoint_id);
  void cache_after_Java_call(ciMethod* callee, llvm::Value* call_result);
  void decache_for_VM_call(uint64_t statepoint_id);
  void cache_after_VM_call();
  // A safepoint poll is a void-returning stub call that can suspend for GC and
  // can be redirected to the deopt handler, so its frame-state requirements are
  // identical to a VM call: every cached oop must be materialized into its
  // nominal frame slot before the poll, and reloaded afterwards.
  void decache_for_safepoint_call(uint64_t statepoint_id);
  void cache_after_safepoint_call();
  // A Path B inlinee invoke records a deopt bundle so the CALLER participates as
  // a level in the inline scope chain; the caller's full frame state must be
  // materialized at the invoke bci so that scope description / reconstruction is
  // valid.  The invoke arguments are already popped at the call site, so unlike
  // decache_for_Java_call this performs no xpop.
  void decache_for_inlinee_call(uint64_t statepoint_id);
  void cache_after_inlinee_call();
  void decache_for_trap(uint64_t statepoint_id);

  // Monitors
 private:
  int num_monitors() {
    return current_state()->num_monitors();
  }
  int set_num_monitors(int num_monitors) {
    current_state()->set_num_monitors(num_monitors);
    return num_monitors;  // Return value to satisfy return type
  }

  // Code generation
 public:
  void emit_IR();

  // Branch helpers
 private:
  void do_branch(int successor_index);

  // Zero checks
 private:
  void do_zero_check(YuhuValue* value);
  void zero_check_value(YuhuValue* value, llvm::BasicBlock* continue_block);

 public:
  void do_deferred_zero_check(YuhuValue*       value,
                              int               bci,
                              YuhuState*       saved_state,
                              llvm::BasicBlock* continue_block);
  // Exceptions
 private:
  llvm::Value* pending_exception_address() const {
    return builder()->CreateAddressOfStructEntry(
      thread(), Thread::pending_exception_offset(),
      llvm::PointerType::getUnqual(YuhuType::oop_addrspace1_type()),
      "pending_exception_addr");
  }
  llvm::LoadInst* get_pending_exception() const {
    return builder()->CreateLoad(
      YuhuType::oop_addrspace1_type(),
      pending_exception_address(), "pending_exception");
  }
  void clear_pending_exception() const {
    builder()->CreateStore(LLVMValue::null(), pending_exception_address());
  }
 public:
  enum ExceptionActionMask {
    // The actual bitmasks that things test against
    EAM_CHECK         = 1, // whether to check for pending exceptions
    EAM_HANDLE        = 2, // whether to attempt to handle pending exceptions
    EAM_MONITOR_FUDGE = 4, // whether the monitor count needs adjusting

    // More convenient values for passing
    EX_CHECK_NONE     = 0,
    EX_CHECK_NO_CATCH = EAM_CHECK,
    EX_CHECK_FULL     = EAM_CHECK | EAM_HANDLE
  };
  void check_pending_exception(int action, YuhuState* throw_state);
  void handle_exception(llvm::Value* exception, int action, YuhuState* throw_state);
  void marshal_exception_fast(int num_options);
  // Variant-2 dispatch for exception tables with unloaded catch klasses:
  // inline-check the loaded prefix, then deopt for interpreter re-dispatch.
  void marshal_exception_mixed(int first_unloaded, YuhuState* throw_state);
  void emit_handler_checks(int count);
  llvm::BasicBlock* handler_for_exception(int index);

  // VM calls
 private:
  // Overload for void return type (most common case)
  llvm::CallInst* call_vm(llvm::Value*  callee,
                          llvm::Value** args_start,
                          llvm::Value** args_end,
                          int           exception_action) {
    return call_vm(callee, args_start, args_end, exception_action, YuhuType::void_type());
  }
  
  // Overload with explicit return type (for calls that return values)
  llvm::CallInst* call_vm(llvm::Value*  callee,
                          llvm::Value** args_start,
                          llvm::Value** args_end,
                          int           exception_action,
                          llvm::Type*   return_type) {
    uint64_t statepoint_id = YuhuStatepointIDGenerator::next();
    
    // Step 3: Extract actual helper address from callee (inttoptr constant)
    uint64_t helper_address = 0;
    if (auto* CastInst = llvm::dyn_cast<llvm::ConstantExpr>(callee)) {
      if (CastInst->getOpcode() == llvm::Instruction::IntToPtr) {
        if (auto* IntConst = llvm::dyn_cast<llvm::ConstantInt>(CastInst->getOperand(0))) {
          helper_address = IntConst->getZExtValue();
        }
      }
    }

      assert(helper_address != 0, "helper_address should have a value");

      YuhuDebugInformationRecorder::get()->register_call_site(statepoint_id, inline_node_or_method(), helper_address,
                                                              CallSiteType::vm_call, bci());
    
    // Step 6: Decache oops for VM call (creates OopMap with virtual_offset)
    decache_for_VM_call(statepoint_id);

      register_deopt_bundle(statepoint_id);
    
    // Step 7: Create the call
#if LLVM_VERSION_MAJOR >= 20
    llvm::ArrayRef<llvm::Value*> args_array(args_start, args_end);
    std::vector<llvm::Type*> param_types;
    for (llvm::Value** arg = args_start; arg != args_end; ++arg) {
      param_types.push_back((*arg)->getType());
    }
    llvm::FunctionType* func_type = llvm::FunctionType::get(return_type, param_types, false);
    llvm::CallInst *res = builder()->CreateCall(func_type, callee, args_array);

      llvm::LLVMContext &Ctx = builder()->getContext();
      llvm::AttrBuilder AB(Ctx);
      AB.addAttribute("statepoint-id", std::to_string(statepoint_id));
      llvm::AttributeList Attrs = llvm::AttributeList::get(Ctx, llvm::AttributeList::FunctionIndex, AB);
      res->setAttributes(Attrs);
#else
    llvm::CallInst *res = builder()->CreateCall(virtual_callee, llvm::makeArrayRef(args_start, args_end));

      llvm::LLVMContext &Ctx = builder()->getContext();
      llvm::AttrBuilder AB(Ctx);
      AB.addAttribute("statepoint-id", std::to_string(statepoint_id));
      llvm::AttributeList Attrs = llvm::AttributeList::get(Ctx, llvm::AttributeList::FunctionIndex, AB);
      res->setAttributes(Attrs);
#endif

    // Snapshot the pre-call interpreter frame before the result is cached:
    // if this method's exception table has an unloaded catch klass, the
    // dispatch path may deopt with Action_reinterpret at this bci and needs
    // the caller's operands in the deopt bundle, not the post-call state.
    YuhuState* throw_state =
      (exception_action & EAM_HANDLE) ? current_state()->copy() : NULL;
    cache_after_VM_call();
    if (exception_action & EAM_CHECK) {
      check_pending_exception(exception_action, throw_state);
      current_state()->set_has_safepointed(true);
    }
    return res;
  }

 public:
  llvm::CallInst* call_vm(llvm::Value* callee,
                          int          exception_action) {
    llvm::Value *args[] = {thread()};
    return call_vm(callee, args, args + 1, exception_action);
  }
  llvm::CallInst* call_vm(llvm::Value* callee,
                          llvm::Value* arg1,
                          int          exception_action) {
    llvm::Value *args[] = {thread(), arg1};
    return call_vm(callee, args, args + 2, exception_action);
  }
  llvm::CallInst* call_vm(llvm::Value* callee,
                          llvm::Value* arg1,
                          llvm::Value* arg2,
                          int          exception_action) {
    llvm::Value *args[] = {thread(), arg1, arg2};
    return call_vm(callee, args, args + 3, exception_action);
  }
  llvm::CallInst* call_vm(llvm::Value* callee,
                          llvm::Value* arg1,
                          llvm::Value* arg2,
                          llvm::Value* arg3,
                          int          exception_action) {
    llvm::Value *args[] = {thread(), arg1, arg2, arg3};
    return call_vm(callee, args, args + 4, exception_action);
  }
  // Overload with explicit return type (for calls that return values)
  llvm::CallInst* call_vm(llvm::Value* callee,
                          llvm::Value* arg1,
                          llvm::Value* arg2,
                          int          exception_action,
                          llvm::Type*  return_type) {
    llvm::Value *args[] = {thread(), arg1, arg2};
    return call_vm(callee, args, args + 3, exception_action, return_type);
  }

  // Overload with 4 args + explicit return type.
  llvm::CallInst* call_vm(llvm::Value* callee,
                          llvm::Value* arg1,
                          llvm::Value* arg2,
                          llvm::Value* arg3,
                          llvm::Value* arg4,
                          int          exception_action,
                          llvm::Type*  return_type) {
    llvm::Value *args[] = {thread(), arg1, arg2, arg3, arg4};
    return call_vm(callee, args, args + 5, exception_action, return_type);
  }

  // VM call oop return handling
 private:
  llvm::LoadInst* get_vm_result() const {
    llvm::Value *addr = builder()->CreateAddressOfStructEntry(
      thread(), JavaThread::vm_result_offset(),
      llvm::PointerType::getUnqual(YuhuType::oop_addrspace1_type()),
      "vm_result_addr");
    llvm::LoadInst *result = builder()->CreateLoad(
      YuhuType::oop_addrspace1_type(), addr, "vm_result");
    builder()->CreateStore(LLVMValue::null(), addr);
    return result;
  }

  // Synchronization
 private:
  void acquire_lock(llvm::Value* lockee, int exception_action);
  void release_lock(int exception_action);

 public:
  void acquire_method_lock();

  // Bounds checks
 private:
  void check_bounds(YuhuValue* array, YuhuValue* index);

  // Safepoints
 private:
  void maybe_add_safepoint(bool is_method_entry_safepoint = false);
  void maybe_add_backedge_safepoint();

  // Loop safepoint removal
 private:
  bool _can_reach_visited;

  bool can_reach(YuhuTopLevelBlock* other);
  bool can_reach_helper(YuhuTopLevelBlock* other);

  // Traps
 private:
  llvm::BasicBlock* make_trap(int trap_bci, int trap_request);
  void do_trap(int trap_request);
  void register_deopt_bundle(uint64_t statepoint_id);

  // Returns
 private:
  void call_register_finalizer(llvm::Value* receiver);
  void handle_return(BasicType type, llvm::Value* exception);

  // arraylength
 private:
  void do_arraylength();

  // *aload and *astore
 private:
  void do_aload(BasicType basic_type);
  void do_astore(BasicType basic_type);

  // *return and athrow
 private:
  void do_return(BasicType type);
  void do_athrow();

  // goto*
 private:
  void do_goto();

  // jsr* and ret
 private:
  void do_jsr();
  void do_ret();

  // if*
 private:
  void do_if_helper(llvm::ICmpInst::Predicate p,
                    llvm::Value*              b,
                    llvm::Value*              a,
                    YuhuState*               if_taken_state,
                    YuhuState*               not_taken_state);
  void do_if(llvm::ICmpInst::Predicate p, YuhuValue* b, YuhuValue* a);

  // Reads the caller MDO's BranchData slice for a conditional bytecode
  // at `bci`.  Returns false when there is no usable profile (flag off,
  // compiling below the optimized tier, missing MDO, immature, tag
  // mismatch, or both counters zero).  Never calls
  // ciMethodData::load_data() directly: method_data_or_null() already
  // snapshots under VM_ENTRY_MARK, so reads on the returned object are
  // safe on the native compiler thread.
  bool branch_profile(int bci, uint& taken, uint& not_taken);

  // Reads the caller MDO's MultiBranchData slice for a tableswitch or
  // lookupswitch at `bci`.  Returns NULL when there is no usable profile
  // (flag off, compiling below the optimized tier, missing MDO, immature,
  // tag mismatch, or every counter zero).  Same access rules as
  // branch_profile: method_data_or_null() snapshots under VM_ENTRY_MARK,
  // so row reads are safe on the native compiler thread; never call
  // ciMethodData::load_data() here.
  MultiBranchData* multi_branch_data(int bci);

  // Returns true when the profile evidence at the current bytecode permits
  // speculating that the operand at this checkcast site is never null.  Gate
  // order mirrors branch_profile / multi_branch_data: product flag first,
  // env()->comp_level() != CompLevel_yuhu_optimized bail second, then
  // method_data_or_null() + is_mature() + is_BitData() + !null_seen().  The
  // null_seen flag is set by the interpreter (interp_masm_aarch64.cpp
  // profile_null_seen) and by Yuhu's tier-0 twin (yuhu_templateTable via
  // write_insts_profile_null_seen) at checkcast/instanceof/aastore; a mature
  // MDO for a checkcast site with the flag still unset is the signal that
  // the JVMS-required null NO-OP path may be replaced by an uncommon trap.
  // ciMethodData::bci_to_data returns a ProfileData* whose slice may be a
  // BitData or (under TypeProfileCasts, default true on aarch64) a larger
  // VirtualCallData; is_BitData() dispatches correctly for both because
  // VirtualCallData inherits BitData transitively.
  bool speculate_never_null_at_cast();

  // tableswitch and lookupswitch
 private:
  void do_switch();

  // invoke*
 private:
  ciMethod* improve_virtual_call(ciMethod*        caller,
                                 ciInstanceKlass* klass,
                                 ciMethod*        dest_method,
                                 ciType*          receiver_type);

  // Increment 2: profile-driven devirtualization guard.  Emits a receiver
  // klass equality check against the profiled klass.  On mismatch a
  // Reason_class_check / Action_reinterpret trap runs so the interpreter
  // re-executes the invokevirtual against the actual receiver via the normal
  // vtable dispatch.  Insertion point after this call is the guard_ok block
  // with the same pre-invoke virtual state that the caller passed in.
  void emit_devirtualize_guard(YuhuValue* receiver, ciKlass* expected_klass);

  void do_call();

  // LLVM-IR inlining (M0): build (or reuse) an alwaysinline llvm::Function
  // for a quiescent callee and emit a direct call to it, instead of going
  // through the compiled-entry stub + deopt/statepoint machinery that a real
  // Java-level call needs.  Returns true if the call was handled this way and
  // the caller should stop; false means fall through to the normal call path.
  bool do_llvm_inline_call(YuhuFunction*        func,
                           YuhuInlineTree*      inline_tree,
                           YuhuInlineNode*      inline_node,
                           bool                 is_static);

  // checkcast and instanceof
 private:
  bool static_subtype_check(ciKlass* check_klass, ciKlass* object_klass);
  void do_full_instance_check(ciKlass* klass);
  void do_trapping_instance_check(ciKlass* klass);

  void do_instance_check();
  bool maybe_do_instanceof_if();

  // new and *newarray
 private:
  void do_new();
  void do_newarray();
  void do_anewarray();
  void do_multianewarray();

  // monitorenter and monitorexit
 private:
  void do_monitorenter();
  void do_monitorexit();
};

#endif // SHARE_VM_YUHU_YUHUTOPLEVELBLOCK_HPP
