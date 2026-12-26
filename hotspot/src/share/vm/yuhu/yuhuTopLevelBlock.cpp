/*
 * Copyright (c) 1999, 2013, Oracle and/or its affiliates. All rights reserved.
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

#include "precompiled.hpp"
#include "ci/ciField.hpp"
#include "ci/ciInstance.hpp"
#include "ci/ciObjArrayKlass.hpp"
#include "ci/ciStreams.hpp"
#include "ci/ciType.hpp"
#include "ci/ciTypeFlow.hpp"
#include "interpreter/bytecodes.hpp"
#include "memory/allocation.hpp"
#include "runtime/deoptimization.hpp"
#include "yuhu/llvmHeaders.hpp"
#include "yuhu/llvmValue.hpp"
#include "yuhu/yuhuBuilder.hpp"
#include "yuhu/yuhuCacheDecache.hpp"
#include "yuhu/yuhuCompiler.hpp"
#include "yuhu/yuhuConstant.hpp"
#include "yuhu/yuhuDebugInformationRecorder.hpp"
#include "yuhu/yuhuFunction.hpp"
#include "yuhu/yuhuInlinePlanner.hpp"
#include "yuhu/yuhuInlineTree.hpp"
#include "yuhu/yuhuInliner.hpp"
#include "yuhu/yuhuState.hpp"
#include "yuhu/yuhuTopLevelBlock.hpp"
#include "yuhu/yuhuValue.hpp"
#include "yuhu/yuhu_globals.hpp"
#include "yuhu/yuhuRuntime.hpp"
#include "utilities/debug.hpp"
// Raw LLVM headers stay after every HotSpot include (house rule documented
// in yuhuInvariants.cpp): they pull <cassert> and would clobber HotSpot's
// two-argument assert() used by the ci/*.hpp headers reached above.
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Metadata.h"

using namespace llvm;

void YuhuTopLevelBlock::scan_for_traps() {
    // Save ciTypeFlow trap info — we'll decide which trap to use after manual scan
    bool has_ciflow_trap = false;
    int ciflow_trap_request = 0;
    int ciflow_trap_bci = -1;

    if (ciblock()->has_trap()) {
        int trap_index = ciblock()->trap_index();

        if (trap_index < 0) {
            ciflow_trap_request = trap_index;
        } else {
            ciflow_trap_request = Deoptimization::make_trap_request(
                    Deoptimization::Reason_unloaded,
                    Deoptimization::Action_reinterpret,
                    trap_index);
        }
        ciflow_trap_bci = ciblock()->trap_bci();
        has_ciflow_trap = true;
    }

    // Always run the manual scan — ciTypeFlow may miss some traps
    // (e.g., unlinked klass on invokevirtual when ciTypeFlow only caught a later trap)
    // But only scan bytecodes BEFORE the ciTypeFlow trap BCI — bytecodes at/after
    // the ciTypeFlow trap were not verified by ciTypeFlow and may have will_link=false
    int limit_bci = limit();
    int scan_limit = has_ciflow_trap ? MIN(limit_bci, ciflow_trap_bci) : limit_bci;

    iter()->reset_to_bci(start());
    while (iter()->next_bci() < scan_limit) {
        iter()->next();

        // Check raw bytecode for invokehandle (java_code() converts it to invokevirtual)
        Bytecodes::Code raw_bc = iter()->cur_bc_raw();
        bool is_invokehandle = (raw_bc == Bytecodes::_invokehandle);

        switch (bc()) {
            case Bytecodes::_invokestatic:
            case Bytecodes::_invokespecial:
            case Bytecodes::_invokevirtual:
            case Bytecodes::_invokeinterface: {
                bool will_link;
                ciSignature *sig;
                ciMethod *dest_method = iter()->get_method(will_link, &sig);
                assert(will_link, "typeflow responsibility");
                // For invokehandle, don't trap — let do_call() handle it like C1
                // 1. MH intrinsics are called before rewriting (rare, but possible if class isn't linked)
                // 2. Lambda form adapters are called via invokestatic (common in MH chains)
                if (!is_invokehandle && (dest_method->is_method_handle_intrinsic() || dest_method->is_compiled_lambda_form())) {
                    if (YuhuPerformanceWarnings) {
                        warning("JSR292 optimization not yet implemented in Yuhu");
                    }
                    // Manual scan found trap at this bci — use it if earlier than ciTypeFlow's
                    set_trap(
                            Deoptimization::make_trap_request(
                                    Deoptimization::Reason_unhandled,
                                    Deoptimization::Action_make_not_compilable), bci());
                    return;
                }
                if (!dest_method->holder()->is_linked()) {
                    set_trap(
                            Deoptimization::make_trap_request(
                                    Deoptimization::Reason_uninitialized,
                                    Deoptimization::Action_reinterpret), bci());
                    return;
                }

                if (bc() == Bytecodes::_invokevirtual) {
                    ciInstanceKlass *klass = ciEnv::get_instance_klass_for_declared_method_holder(
                            iter()->get_declared_method_holder());
                    if (!klass->is_linked()) {
                        set_trap(
                                Deoptimization::make_trap_request(
                                        Deoptimization::Reason_uninitialized,
                                        Deoptimization::Action_reinterpret), bci());
                        return;
                    }
                }
            }
                break;
            case Bytecodes::_invokedynamic: {
                // invokedynamic: treat like invokestatic (no receiver).
                // The target method is resolved at runtime via the bootstrap method.
                bool will_link;
                ciSignature *sig;
                ciMethod *dest_method = iter()->get_method(will_link, &sig);
                // For invokedynamic, will_link may be false if the CallSite is not
                // yet resolved. In that case, we still allow compilation — the
                // dynamic call stub will resolve it at runtime.
                if (!dest_method->holder()->is_linked()) {
                    set_trap(
                            Deoptimization::make_trap_request(
                                    Deoptimization::Reason_uninitialized,
                                    Deoptimization::Action_reinterpret), bci());
                    return;
                }
            }
                break;
            // Note: _invokehandle case is not needed here because java_code() converts
            // invokehandle to invokevirtual, so it's handled by the invokevirtual case above.
            // The invokehandle is now supported in do_call() following C1's approach.
            case Bytecodes::_ldc:
            case Bytecodes::_ldc_w:
            case Bytecodes::_ldc2_w: {
                // ciTypeFlow never traps on ldc: StateVector::do_ldc() pushes the
                // mirror's klass unconditionally (and turns a T_ILLEGAL constant
                // into a whole-method record_failure), unlike do_new/do_anewarray/
                // do_multianewarray which do call trap().  So an unresolved ldc
                // operand reaches the parser with no trap recorded for its bci.
                // Install the Reason_unloaded/Action_reinterpret trap here, the
                // same request C2 emits at this bytecode (opto/parse2.cpp), so the
                // block ends at the ldc and the interpreter resolves the entry.
                // Use YuhuConstant so the predicate matches the parser's exactly,
                // and take the index from the constant pool because the unloaded
                // Class mirror built by ciObjectFactory::get_unloaded_klass_mirror()
                // does not remember which klass it stands for.
                YuhuConstant *constant = YuhuConstant::for_ldc(iter());
                if (!constant->is_loaded()) {
                    set_trap(
                            Deoptimization::make_trap_request(
                                    Deoptimization::Reason_unloaded,
                                    Deoptimization::Action_reinterpret,
                                    iter()->get_constant_pool_index()), bci());
                    return;
                }
            }
                break;
        }
    }

    // Manual scan found nothing — use ciTypeFlow's trap if it had one
    if (has_ciflow_trap) {
        set_trap(ciflow_trap_request, ciflow_trap_bci);
    }
}

bool YuhuTopLevelBlock::static_field_ok_in_clinit(ciField* field) {
  assert(field->is_static(), "should be");

  // This code is lifted pretty much verbatim from C2's
  // Parse::static_field_ok_in_clinit() in parse3.cpp.
  bool access_OK = false;
  if (target()->holder()->is_subclass_of(field->holder())) {
    if (target()->is_static()) {
      if (target()->name() == ciSymbol::class_initializer_name()) {
        // It's OK to access static fields from the class initializer
        access_OK = true;
      }
    }
    else {
      if (target()->name() == ciSymbol::object_initializer_name()) {
        // It's also OK to access static fields inside a constructor,
        // because any thread calling the constructor must first have
        // synchronized on the class by executing a "new" bytecode.
        access_OK = true;
      }
    }
  }
  return access_OK;
}

YuhuState* YuhuTopLevelBlock::entry_state() {
  if (_entry_state == NULL) {
    assert(needs_phis(), "should do");
    _entry_state = new YuhuPHIState(this);
  }
  return _entry_state;
}

void YuhuTopLevelBlock::add_incoming(YuhuState* incoming_state) {
  BasicBlock* predecessor = builder()->GetInsertBlock();
  
  if (needs_phis()) {
    ((YuhuPHIState *) entry_state())->add_incoming(incoming_state);
  }
  else if (_entry_state == NULL) {
    _entry_state = incoming_state;
  }
  else {
    assert(entry_state()->equal_to(incoming_state), "should be");
  }
}

void YuhuTopLevelBlock::enter(YuhuTopLevelBlock* predecessor,
                               bool is_exception) {
  // This block requires phis:
  //  - if it is entered more than once
  //  - if it is an exception handler, because in which
  //    case we assume it's entered more than once.
  //  - if the predecessor will be compiled after this
  //    block, in which case we can't simple propagate
  //    the state forward.
  if (!needs_phis() &&
      (entered() ||
       is_exception ||
       (predecessor && predecessor->index() >= index())))
    _needs_phis = true;

  // Recurse into the tree
  if (!entered()) {
    _entered = true;

    scan_for_traps();
    if (!has_trap()) {
      for (int i = 0; i < num_successors(); i++) {
        successor(i)->enter(this, false);
      }
    }
    compute_exceptions();
    for (int i = 0; i < num_exceptions(); i++) {
      YuhuTopLevelBlock *handler = exception(i);
      if (handler)
        handler->enter(this, true);
    }
  }
}

void YuhuTopLevelBlock::initialize() {
  char name[28];
  snprintf(name, sizeof(name),
           "bci_%d%s",
           start(), is_backedge_copy() ? "_backedge_copy" : "");
  _entry_block = function()->CreateBlock(name);
}

void YuhuTopLevelBlock::decache_for_Java_call(ciMethod *callee, uint64_t statepoint_id) {
  YuhuJavaCallDecacher(function(), bci(), statepoint_id, callee).scan(current_state());
  for (int i = 0; i < callee->arg_size(); i++)
    xpop();
}

void YuhuTopLevelBlock::cache_after_Java_call(ciMethod *callee, Value* call_result) {
  if (callee->return_type()->size()) {
    ciType *type;
    switch (callee->return_type()->basic_type()) {
    case T_BOOLEAN:
    case T_BYTE:
    case T_CHAR:
    case T_SHORT:
      type = ciType::make(T_INT);
      break;

    default:
      type = callee->return_type();
    }

    push(YuhuValue::create_generic(type, call_result, false));  // ← Pass actual call result!
  }
  YuhuJavaCallCacher(function(), callee).scan(current_state());
}

void YuhuTopLevelBlock::decache_for_VM_call(uint64_t statepoint_id) {
  YuhuVMCallDecacher decacher(function(), bci(), statepoint_id);
  decacher.scan(current_state());
}

void YuhuTopLevelBlock::cache_after_VM_call() {
  YuhuVMCallCacher(function()).scan(current_state());
}

// A safepoint poll behaves like a VM call from the frame's point of view: it is
// a void-returning stub call that can suspend the thread for GC and can be
// redirected to the deopt handler.  So, exactly as do_trap() decaches before
// emitting the trap, the poll must decache its live JVM state first -- writing
// every cached oop (locals + expression stack) into its nominal frame slot.
// Without this the slots retain stale words while the deopt-bundle-derived
// OopMap still claims them as GC roots, so GC trips
// "found non oop pointer" (hs_err_pid81367: String::toLowerCase local[6] 'lang'
// read as an int).  We reuse the VM-call decacher because the poll takes and
// returns nothing, so no argument slots are popped.  The decacher materializes
// the COMPLETE frame state (all live slots), which the poll needs both for GC oop
// scanning and for DeoptimizeALot / deopt-at-safepoint frame reconstruction.
void YuhuTopLevelBlock::decache_for_safepoint_call(uint64_t statepoint_id) {
  YuhuVMCallDecacher decacher(function(), bci(), statepoint_id);
  decacher.scan(current_state());
}

// Reload the oop frame slots back into the virtual state after the poll, since
// GC may have relocated the objects in place through the OopMap produced above
// (mirrors cache_after_VM_call()).
void YuhuTopLevelBlock::cache_after_safepoint_call() {
  YuhuVMCallCacher(function()).scan(current_state());
}

// A Path B inlinee invoke records a deopt bundle so the CALLER participates as a
// level in the inline scope chain (generate_safepoint_and_describe_scope pulls the
// inlinee_call site as an inner node of the enclosing poll and walks the
// YuhuInlineNodeOrMethod chain to describe each scope).  For that description --
// and any interpreter reconstruction it drives -- to be correct, the caller's live
// locals AND expression stack must be materialized into the frame at the invoke
// bci, which is exactly what a trap decache guarantees before do_trap() registers
// its bundle.  We reuse the trap decacher (needs_write is `value != NULL`, i.e.
// every slot, not just oops) because the scope chain carries the whole frame
// state.  The invoke arguments were already popped above, so -- unlike
// decache_for_Java_call -- this performs no xpop().
void YuhuTopLevelBlock::decache_for_inlinee_call(uint64_t statepoint_id) {
    YuhuVMCallDecacher(function(), bci(), statepoint_id).scan(current_state());
}

// Re-read the caller's oop frame slots after the (flattened) inlinee call, keeping
// cache/decache symmetry with the Java-call path.  Effectively a no-op here: the
// inlinee is inlined away and cannot suspend, and YuhuCacher skips reloading a slot
// whose cached value still holds a live llvm::Value*.  Emitted for consistency.
void YuhuTopLevelBlock::cache_after_inlinee_call() {
  YuhuVMCallCacher(function()).scan(current_state());
}

void YuhuTopLevelBlock::decache_for_trap(uint64_t statepoint_id) {
  YuhuTrapDecacher(function(), bci(), statepoint_id).scan(current_state());
}

void YuhuTopLevelBlock::emit_IR() {
  builder()->SetInsertPoint(entry_block());

  // Parse the bytecode
  parse_bytecode(start(), limit());

  // If this block falls through to the next then it won't have been
  // terminated by a bytecode and we have to add the branch ourselves
  if (falls_through() && !has_trap())
    do_branch(ciTypeFlow::FALL_THROUGH);
}

YuhuTopLevelBlock* YuhuTopLevelBlock::bci_successor(int bci) const {
  // XXX now with Linear Search Technology (tm)
  for (int i = 0; i < num_successors(); i++) {
    ciTypeFlow::Block *successor = ciblock()->successors()->at(i);
    if (successor->start() == bci)
      return function()->block(successor->pre_order());
  }
  ShouldNotReachHere();
  return NULL;  // Should never reach here, but needed for compiler
}

void YuhuTopLevelBlock::do_zero_check(YuhuValue *value) {
  if (value->is_phi() && value->as_phi()->all_incomers_zero_checked()) {
    function()->add_deferred_zero_check(this, value);
  }
  else {
    BasicBlock *continue_block = function()->CreateBlock("not_zero");
    YuhuState *saved_state = current_state();
    set_current_state(saved_state->copy());
    zero_check_value(value, continue_block);
    builder()->SetInsertPoint(continue_block);
    set_current_state(saved_state);
  }

  value->set_zero_checked(true);
}

void YuhuTopLevelBlock::do_deferred_zero_check(YuhuValue* value,
                                                int         bci,
                                                YuhuState* saved_state,
                                                BasicBlock* continue_block) {
  if (value->as_phi()->all_incomers_zero_checked()) {
    builder()->CreateBr(continue_block);
  }
  else {
    iter()->force_bci(start());
    set_current_state(saved_state);
    zero_check_value(value, continue_block);
  }
}

void YuhuTopLevelBlock::zero_check_value(YuhuValue* value,
                                          BasicBlock* continue_block) {
  BasicBlock *zero_block = builder()->CreateBlock(continue_block, "zero");

  Value *a, *b;
  switch (value->basic_type()) {
  case T_BYTE:
  case T_CHAR:
  case T_SHORT:
  case T_INT:
    a = value->jint_value();
    b = LLVMValue::jint_constant(0);
    break;
  case T_LONG:
    a = value->jlong_value();
    b = LLVMValue::jlong_constant(0);
    break;
  case T_OBJECT:
  case T_ARRAY:
    a = value->jobject_value();
    b = LLVMValue::LLVMValue::null();
    break;
  default:
    tty->print_cr("Unhandled type %s", type2name(value->basic_type()));
    ShouldNotReachHere();
  }

  builder()->CreateCondBr(
    builder()->CreateICmpNE(a, b), continue_block, zero_block);

  builder()->SetInsertPoint(zero_block);
  // Interpreter frame as the checked bytecode sees it. If handler dispatch
  // has to deopt (unloaded catch klass) its bundle is built from this state.
  YuhuState *throw_state = current_state()->copy();
  if (value->is_jobject()) {
    call_vm(
      builder()->throw_NullPointerException(),
      builder()->CreateIntToPtr(
        LLVMValue::intptr_constant((intptr_t) __FILE__),
        PointerType::getUnqual(YuhuType::jbyte_type())),
      LLVMValue::jint_constant(__LINE__),
      EX_CHECK_NONE);
  }
  else {
    call_vm(
      builder()->throw_ArithmeticException(),
      builder()->CreateIntToPtr(
        LLVMValue::intptr_constant((intptr_t) __FILE__),
        PointerType::getUnqual(YuhuType::jbyte_type())),
      LLVMValue::jint_constant(__LINE__),
      EX_CHECK_NONE);
  }

  Value *pending_exception = get_pending_exception();
  clear_pending_exception();
  handle_exception(pending_exception, EX_CHECK_FULL, throw_state);
}

void YuhuTopLevelBlock::check_bounds(YuhuValue* array, YuhuValue* index) {
  BasicBlock *out_of_bounds = function()->CreateBlock("out_of_bounds");
  BasicBlock *in_bounds     = function()->CreateBlock("in_bounds");

  Value *length = builder()->CreateArrayLength(array->jarray_value());
  // we use an unsigned comparison to catch negative values
  builder()->CreateCondBr(
    builder()->CreateICmpULT(index->jint_value(), length),
    in_bounds, out_of_bounds);

  builder()->SetInsertPoint(out_of_bounds);
  YuhuState *saved_state = current_state()->copy();

  call_vm(
    builder()->throw_ArrayIndexOutOfBoundsException(),
    builder()->CreateIntToPtr(
      LLVMValue::intptr_constant((intptr_t) __FILE__),
      PointerType::getUnqual(YuhuType::jbyte_type())),
    LLVMValue::jint_constant(__LINE__),
    index->jint_value(),
    EX_CHECK_NONE);

  Value *pending_exception = get_pending_exception();
  clear_pending_exception();
  handle_exception(pending_exception, EX_CHECK_FULL, saved_state);

  set_current_state(saved_state);

  builder()->SetInsertPoint(in_bounds);
}

void YuhuTopLevelBlock::check_pending_exception(int action, YuhuState* throw_state) {
  assert(action & EAM_CHECK, "should be");

  BasicBlock *exception    = function()->CreateBlock("exception");
  BasicBlock *no_exception = function()->CreateBlock("no_exception");

  Value *pending_exception = get_pending_exception();
  builder()->CreateCondBr(
    builder()->CreateICmpEQ(pending_exception, LLVMValue::null()),
    no_exception, exception);

  builder()->SetInsertPoint(exception);
  YuhuState *saved_state = current_state()->copy();

  // The operation that just ran did not complete normally, so anything its
  // cache_after_* helper pushed onto the virtual expression stack describes a
  // register that was never written: the callee's return value for a Java call
  // (do_call) or the inlinee's result for a Path B inline call
  // (do_llvm_inline_call).  Left on the stack, the decache reached below spills
  // that value into the nominal frame slot for it and register_deopt_bundle
  // records the slot as T_OBJECT, so the resulting OopMap claims a GC root
  // holding garbage.  Trim the exception edge back to the state captured before
  // the call so it describes the frame as it stood at the throwing bytecode,
  // which is also the shape of the bundle recorded at the call site itself.
  // saved_state was taken first, so the no_exception continuation still owns the
  // real cached value.  The only other caller, call_vm, reaches here through
  // cache_after_VM_call(), which caches no result, so the depth test trims
  // nothing at that site.
  while (throw_state != NULL && xstack_depth() > throw_state->stack_depth()) {
    pop();
  }

  if (action & EAM_MONITOR_FUDGE) {
    // The top monitor is marked live, but the exception was thrown
    // while setting it up so we need to mark it dead before we enter
    // any exception handlers as they will not expect it to be there.
    set_num_monitors(num_monitors() - 1);
    action ^= EAM_MONITOR_FUDGE;
  }
  clear_pending_exception();
  // throw_state is the caller's pre-call frame (captured before the result
  // was cached); it is what a re-executing deopt must describe.  The live
  // state was trimmed to that stack depth above, so the two now agree and
  // the bundle emitted from here carries no phantom result.
  handle_exception(pending_exception, action, throw_state);
  set_current_state(saved_state);

  builder()->SetInsertPoint(no_exception);
}

void YuhuTopLevelBlock::compute_exceptions() {
  ciExceptionHandlerStream str(target(), start());

  int exc_count = str.count();
  _exc_handlers = new GrowableArray<ciExceptionHandler*>(exc_count);
  _exceptions   = new GrowableArray<YuhuTopLevelBlock*>(exc_count);

  for (; !str.is_done(); str.next()) {
    ciExceptionHandler *handler = str.handler();
    if (handler->handler_bci() == -1)
      break;
    _exc_handlers->append(handler);

    // Try and get this exception's handler from typeflow.  We should
    // do it this way always, really, except that typeflow sometimes
    // doesn't record exceptions, even loaded ones, and sometimes it
    // returns them with a different handler bci.  Why???
    YuhuTopLevelBlock *block = NULL;
    ciInstanceKlass* klass;
    if (handler->is_catch_all()) {
      klass = java_lang_Throwable_klass();
    }
    else {
      klass = handler->catch_klass();
    }
    for (int i = 0; i < ciblock()->exceptions()->length(); i++) {
      if (klass == ciblock()->exc_klasses()->at(i)) {
        block = function()->block(ciblock()->exceptions()->at(i)->pre_order());
        if (block->start() == handler->handler_bci())
          break;
        else
          block = NULL;
      }
    }

    // If typeflow let us down then try and figure it out ourselves
    if (block == NULL) {
      for (int i = 0; i < function()->block_count(); i++) {
        YuhuTopLevelBlock *candidate = function()->block(i);
        if (candidate->start() == handler->handler_bci() && !candidate->is_backedge_copy()) {
          block = candidate;
          break;
        }
      }
    }
    _exceptions->append(block);
  }
}

void YuhuTopLevelBlock::handle_exception(Value* exception, int action, YuhuState* throw_state) {
  if (action & EAM_HANDLE && num_exceptions() != 0) {
    // Clear the stack and push the exception onto it
    while (xstack_depth())
      pop();
    push(YuhuValue::create_jobject(exception, true));

    // Work out how many options we have to check
    bool has_catch_all = exc_handler(num_exceptions() - 1)->is_catch_all();
    int num_options = num_exceptions();
    if (has_catch_all)
      num_options--;

    // Marshal any non-catch-all handlers
    if (num_options > 0) {
      // Find the first handler whose catch klass is not loaded at compile
      // time. Table order gives every earlier entry precedence over the later
      // ones, so once an entry is unresolvable no entry after it may be
      // checked against it either: only the interpreter, which resolves catch
      // klasses lazily, can decide the rest of the table.
      int first_unloaded = num_options;
      for (int i = 0; i < num_options; i++) {
        if (!exc_handler(i)->catch_klass()->is_loaded()) {
          first_unloaded = i;
          break;
        }
      }

      if (first_unloaded == num_options) {
        marshal_exception_fast(num_options);
      }
      else {
        // Test the resolvable prefix inline, then deopt if nothing matched.
        // The catch-all is deliberately not installed here: an unloaded entry
        // takes precedence over it, so the interpreter has to make that call.
        marshal_exception_mixed(first_unloaded, throw_state);
        return;
      }
    }

    // Install the catch-all handler, if present
    if (has_catch_all) {
      YuhuTopLevelBlock* handler = this->exception(num_options);
      assert(handler != NULL, "catch-all handler cannot be unloaded");

      builder()->CreateBr(handler->entry_block());
      handler->add_incoming(current_state());
      return;
    }
  }

  // No exception handler was found; unwind and return
  handle_return(T_VOID, exception);
}

void YuhuTopLevelBlock::marshal_exception_fast(int num_options) {
  emit_handler_checks(num_options);
}

// Emit the inline handler tests (exact klass match, then is_subtype_of) for
// handlers [0, count). Every catch klass in the range must be loaded at
// compile time, since it is inlined as a metadata constant.
void YuhuTopLevelBlock::emit_handler_checks(int count) {
  Value *exception_klass = builder()->load_klass_from_object(
    xstack(0)->jobject_value());

  for (int i = 0; i < count; i++) {
    Value *check_klass =
      builder()->CreateInlineMetadata(exc_handler(i)->catch_klass(), YuhuType::klass_type());

    BasicBlock *not_exact   = function()->CreateBlock("not_exact");
    BasicBlock *not_subtype = function()->CreateBlock("not_subtype");

    builder()->CreateCondBr(
      builder()->CreateICmpEQ(check_klass, exception_klass),
      handler_for_exception(i), not_exact);

    builder()->SetInsertPoint(not_exact);
    // LLVM 20+ requires FunctionType for CreateCall
    // LLVM 20+ uses opaque pointer types, reconstruct FunctionType from signature "KK" -> "c"
    llvm::FunctionType* func_type = YuhuBuilder::make_ftype("KK", "c");
    std::vector<Value*> args;
    args.push_back(check_klass);
    args.push_back(exception_klass);

    uint64_t statepoint_id = YuhuStatepointIDGenerator::next();

      // Extract actual helper address
      uint64_t helper_address = 0;

      Value* callee = builder()->is_subtype_of();  // Get the is_subtype_of function

      if (auto* CastInst = llvm::dyn_cast<llvm::ConstantExpr>(callee)) {
          if (CastInst->getOpcode() == llvm::Instruction::IntToPtr) {
              if (auto* IntConst = llvm::dyn_cast<llvm::ConstantInt>(CastInst->getOperand(0))) {
                  helper_address = IntConst->getZExtValue();
              }
          }
      }

      assert(helper_address != 0, "helper_address should have a value");

      YuhuDebugInformationRecorder::get()->register_call_site(
              statepoint_id, inline_node_or_method(), helper_address,
              CallSiteType::leaf_call, bci());

      llvm::CallInst* call = builder()->CreateCall(func_type, callee, args);

      llvm::LLVMContext &Ctx = builder()->getContext();
      llvm::AttrBuilder AB(Ctx);
      AB.addAttribute("statepoint-id", std::to_string(statepoint_id));
      llvm::AttributeList Attrs = llvm::AttributeList::get(Ctx, llvm::AttributeList::FunctionIndex, AB);
      call->setAttributes(Attrs);

    builder()->CreateCondBr(
      builder()->CreateICmpNE(
        call,
        LLVMValue::jbyte_constant(0)),
      handler_for_exception(i), not_subtype);

    builder()->SetInsertPoint(not_subtype);
  }
}

// Variant-2 marshalling for tables that contain catch klasses which are not
// loaded at compile time. The loaded prefix [0, first_unloaded) is tested
// inline; if none of it matches we must not test the remaining entries either
// (the unresolvable entry at first_unloaded takes precedence over everything
// after it), so the rest of the dispatch deoptimizes with
// Action_reinterpret at the throw bci and lets the interpreter re-run the
// whole search -- AbstractInterpreter::find_handler() resolves catch klasses
// lazily and also decides catch-all precedence for us.
//
// do_trap() builds the deopt bundle from current_state(), which
// handle_exception() has already clobbered to [exception] for the in-method
// handler branches, so restore the throw-site frame before emitting the trap.
void YuhuTopLevelBlock::marshal_exception_mixed(int first_unloaded, YuhuState* throw_state) {
  assert(throw_state != NULL, "caller must supply the throw-site state");

  emit_handler_checks(first_unloaded);

  BasicBlock *deopt_block = function()->CreateBlock("exc_dispatch_deopt");
  builder()->CreateBr(deopt_block);
  builder()->SetInsertPoint(deopt_block);

  set_current_state(throw_state);
  do_trap(
    Deoptimization::make_trap_request(
      Deoptimization::Reason_unloaded,
      Deoptimization::Action_reinterpret,
      exc_handler(first_unloaded)->catch_klass_index()));
}

BasicBlock* YuhuTopLevelBlock::handler_for_exception(int index) {
  YuhuTopLevelBlock *successor = this->exception(index);
  if (successor) {
    successor->add_incoming(current_state());
    return successor->entry_block();
  }
  else {
    return make_trap(
      exc_handler(index)->handler_bci(),
      Deoptimization::make_trap_request(
        Deoptimization::Reason_unhandled,
        Deoptimization::Action_reinterpret));
  }
}

void YuhuTopLevelBlock::maybe_add_safepoint(bool is_method_entry_safepoint) {
  if (current_state()->has_safepointed())
    return;

    // Generate globally unique statepoint ID
    uint64_t statepoint_id = YuhuStatepointIDGenerator::next();
    
    uint64_t helper_address = (uint64_t)YuhuRuntime::safepoint_poll_stub();
    YuhuDebugInformationRecorder::get()->register_call_site(statepoint_id,
                                                            inline_node_or_method(),
                                                            helper_address,
                                                            CallSiteType::safepoint_poll,
                                                            is_method_entry_safepoint ? -1 : bci());

    llvm::Value* call_target = LLVMValue::jlong_constant(helper_address);

    llvm::Module* mod = builder()->GetInsertBlock()->getModule();
    llvm::FunctionType* poll_ftype = llvm::FunctionType::get(llvm::Type::getVoidTy(mod->getContext()), { YuhuType::thread_type() }, false);
    llvm::Value* callee = builder()->CreateIntToPtr(call_target, PointerType::getUnqual(poll_ftype));

    // Materialize cached oops into their frame slots before the poll (mirrors the
    // decache-before-call ordering used at Java/VM/trap sites), so the GC and
    // deopt-derived OopMap point at real values, not stale slot contents.
    //
    // Skip the spill for the method-entry poll: its frame slots are already
    // initialized by the entry cacher from the parameters (which dominate the
    // entry block), so re-storing them here is redundant.  On methods whose first
    // bytecode block is a loop header the cached locals/method resolve to that
    // block's PHI nodes, and storing them in the entry block breaks SSA dominance
    // ("Instruction does not dominate all uses").  The successor's state values
    // already dominate entry, so no spill is needed here.
    if (!is_method_entry_safepoint) {
      decache_for_safepoint_call(statepoint_id);
    }

    register_deopt_bundle(statepoint_id);

    llvm::CallInst* call = builder()->CreateCall(poll_ftype, callee, { thread() });

    llvm::LLVMContext &Ctx = builder()->getContext();
    llvm::AttrBuilder AB(Ctx);
    AB.addAttribute("statepoint-id", std::to_string(statepoint_id));
    llvm::AttributeList Attrs = llvm::AttributeList::get(Ctx, llvm::AttributeList::FunctionIndex, AB);
    call->setAttributes(Attrs);

  // Reload the frame slots after the poll so Yuhu's cached SSA state reflects the
  // spilled contents.  This only pairs with the decache above; GC-forwarding of
  // live oops across the poll is done by RS4GC, not here.  Skip it for the
  // method-entry poll, where there was no spill to read back.
  if (!is_method_entry_safepoint) {
    cache_after_safepoint_call();
  }
  current_state()->set_has_safepointed(true);
}

void YuhuTopLevelBlock::maybe_add_backedge_safepoint() {
  if (current_state()->has_safepointed())
    return;

  for (int i = 0; i < num_successors(); i++) {
    if (successor(i)->can_reach(this)) {
      maybe_add_safepoint();
      break;
    }
  }
}

bool YuhuTopLevelBlock::can_reach(YuhuTopLevelBlock* other) {
  for (int i = 0; i < function()->block_count(); i++)
    function()->block(i)->_can_reach_visited = false;

  return can_reach_helper(other);
}

bool YuhuTopLevelBlock::can_reach_helper(YuhuTopLevelBlock* other) {
  if (this == other)
    return true;

  if (_can_reach_visited)
    return false;
  _can_reach_visited = true;

  if (!has_trap()) {
    for (int i = 0; i < num_successors(); i++) {
      if (successor(i)->can_reach_helper(other))
        return true;
    }
  }

  for (int i = 0; i < num_exceptions(); i++) {
    YuhuTopLevelBlock *handler = exception(i);
    if (handler && handler->can_reach_helper(other))
      return true;
  }

  return false;
}

BasicBlock* YuhuTopLevelBlock::make_trap(int trap_bci, int trap_request) {
  BasicBlock *trap_block = function()->CreateBlock("trap");
  BasicBlock *orig_block = builder()->GetInsertBlock();
  builder()->SetInsertPoint(trap_block);

  int orig_bci = bci();
  iter()->force_bci(trap_bci);

  do_trap(trap_request);

  builder()->SetInsertPoint(orig_block);
  iter()->force_bci(orig_bci);

  return trap_block;
}

// deopt bundle are constants, don't go to operand bundle, just register at debug recorder
void YuhuTopLevelBlock::register_deopt_bundle(uint64_t statepoint_id) {
  // Build deopt operand bundle with all live JVM state
  YuhuState* state = current_state();
  YuhuDebugInformationRecorder* recorder = YuhuDebugInformationRecorder::get();
  GrowableArray<uint8_t> locals_basic_type_list;
  GrowableArray<uint8_t> expressions_basic_type_list;

  // 1. Local variables (in order 0..max_locals-1)
  for (int i = 0; i < max_locals(); i++) {
      // Basic type collected at YuhuNormalEntryState is not reliable.
      // Especially for T_CONFLICT, which means unknown type.
      // Have to use realtime local value to get basic type.
      // For NULL value, still use basic type at entry state.
      YuhuValue* local_val = state->local(i);
      if (local_val != NULL) {
          BasicType basic_type = local_val->basic_type();

          locals_basic_type_list.append(basic_type);
          if (basic_type == T_LONG || basic_type == T_DOUBLE) {
              assert(i + 1 < max_locals(), "padding slot should be next to T_LONG/T_DOUBLE");
              YuhuValue* next = state->local(i + 1);
              assert(next == NULL, "next must be padding value");
              BasicType padding_type = (basic_type == T_LONG) ? (BasicType)ciTypeFlow::StateVector::T_LONG2 : (BasicType)ciTypeFlow::StateVector::T_DOUBLE2;
              locals_basic_type_list.append(padding_type);
              i++;
          }
          continue;
      }
    ciType* type = state->local_type_at(i);
    BasicType slot_type = type->basic_type();
    // A slot with no materialized YuhuValue is normally ciTypeFlow bottom
    // (= T_CONFLICT).  But javac slot reuse can leave an *orphaned* wide
    // high-word marker (T_LONG2 / T_DOUBLE2) or an as-yet-unassigned slot
    // (T_TOP / T_NULL) whose ciTypeFlow type is a non-bottom placeholder even
    // though Yuhu holds no value for it -- e.g.
    // LocalCache$Segment::lockedGetOrLoad, where `long now` occupied slots 8-9
    // and `astore 8` later reused slot 8 for the synchronized() objectref,
    // orphaning slot 9 as T_LONG2 (which ciTypeFlow encodes as T_SHORT).
    // Reaching a T_LONG2/T_DOUBLE2 here guarantees it is NOT backed by a live
    // wide low-half: that case is consumed by the T_LONG/T_DOUBLE branch above
    // (which does i++), and the deopt LocationValue generator only pairs when it
    // sees a T_LONG/T_DOUBLE entry, never a lone padding marker.  So accept every
    // ciTypeFlow placeholder and append it as-is (this preserves one-entry-per-slot
    // indexing for the recorder's offset arithmetic and the wide-pair invariant,
    // and none of these markers is T_OBJECT/T_ARRAY so the OopMap claims no bogus
    // root).  Keep failing on a genuine concrete type (T_INT/T_LONG/T_FLOAT/
    // T_DOUBLE/T_OBJECT/T_ARRAY) that unexpectedly has no value -- that is either a
    // real bug or would claim a valueless slot as an oop root.
    bool valueless_placeholder =
        slot_type == (BasicType)ciTypeFlow::StateVector::T_BOTTOM ||  // == T_CONFLICT
        slot_type == (BasicType)ciTypeFlow::StateVector::T_LONG2   ||
        slot_type == (BasicType)ciTypeFlow::StateVector::T_DOUBLE2 ||
        slot_type == (BasicType)ciTypeFlow::StateVector::T_TOP     ||
        slot_type == (BasicType)ciTypeFlow::StateVector::T_NULL;
    assert(valueless_placeholder, "valueless local slot must carry a ciTypeFlow placeholder type");
    locals_basic_type_list.append(slot_type);
  }
  
  // 2. Expression stack (in order top..bottom)
  for (int i = 0; i < state->stack_depth(); i++) {
    YuhuValue* stack_val = state->stack(i);
    
    // Include padding slots (second half of long/double)
    if (stack_val == NULL) {
      // Padding slot - determine type from next slot
      assert(i + 1 < state->stack_depth(), "padding slot should be on top of T_LONG/T_DOUBLE");
      YuhuValue* next = state->stack(i + 1);
      assert(next && next->is_two_word(), "next must be wide value");
      BasicType padding_type = (next->basic_type() == T_LONG) ? (BasicType)ciTypeFlow::StateVector::T_LONG2 : (BasicType)ciTypeFlow::StateVector::T_DOUBLE2;
      expressions_basic_type_list.append(padding_type);
      continue;
    }
    
    // Push type metadata first
    BasicType basic_type = stack_val->basic_type();
    expressions_basic_type_list.append(basic_type);
  }
  recorder->register_deopt_bundle(statepoint_id, &locals_basic_type_list, &expressions_basic_type_list, state->num_monitors());
}

void YuhuTopLevelBlock::do_trap(int trap_request) {
    uint64_t statepoint_id = YuhuStatepointIDGenerator::next();

  decache_for_trap(statepoint_id);

    // Build deopt operand bundle with all live JVM state
    register_deopt_bundle(statepoint_id);

  YuhuDebugInformationRecorder::get()->register_call_site(statepoint_id,
                                                          inline_node_or_method(),
                                                          (uint64_t)YuhuRuntime::handle_deoptimization_stub(),
                                                          CallSiteType::deopt_call,
                                                          bci());

  // Call @llvm.experimental.deoptimize intrinsic
  // This marks the call as a deoptimization point for LLVM's statepoint infrastructure
  // The deopt bundle preserves all live JVM state for frame reconstruction.
  // trap_request is passed as a call argument so each site carries its own
  // reason/action to the runtime stub (rather than a single hardcoded value).
  llvm::Value* deopt_result = builder()->CreateExperimentalDeoptimize(statepoint_id, trap_request);

  if (target()->return_type()->is_void()) {
      builder()->CreateRetVoid();
  } else {
      builder()->CreateRet(deopt_result);
  }
}

void YuhuTopLevelBlock::call_register_finalizer(Value *receiver) {
  BasicBlock *orig_block = builder()->GetInsertBlock();
  YuhuState *orig_state = current_state()->copy();

  BasicBlock *do_call = function()->CreateBlock("has_finalizer");
  BasicBlock *done    = function()->CreateBlock("done");

  Value *klass = builder()->load_klass_from_object(receiver);

  Value *access_flags = builder()->CreateValueOfStructEntry(
    klass,
    Klass::access_flags_offset(),
    YuhuType::jint_type(),
    "access_flags");

  builder()->CreateCondBr(
    builder()->CreateICmpNE(
      builder()->CreateAnd(
        access_flags,
        LLVMValue::jint_constant(JVM_ACC_HAS_FINALIZER)),
      LLVMValue::jint_constant(0)),
    do_call, done);

  builder()->SetInsertPoint(do_call);
  call_vm(builder()->register_finalizer(), receiver, EX_CHECK_FULL);
  BasicBlock *branch_block = builder()->GetInsertBlock();
  builder()->CreateBr(done);

  builder()->SetInsertPoint(done);
  current_state()->merge(orig_state, orig_block, branch_block);
}

void YuhuTopLevelBlock::handle_return(BasicType type, Value* exception) {
  assert (exception == NULL || type == T_VOID, "exception OR result, please");

  if (num_monitors()) {
    // Protect our exception across possible monitor release decaches
    if (exception)
      set_oop_tmp(exception);

    // We don't need to check for exceptions thrown here.  If
    // we're returning a value then we just carry on as normal:
    // the caller will see the pending exception and handle it.
    // If we're returning with an exception then that exception
    // takes priority and the release_lock one will be ignored.
    while (num_monitors())
      release_lock(EX_CHECK_NONE);

    // Reload the exception we're throwing
    if (exception)
      exception = get_oop_tmp();
  }

  if (exception) {
    builder()->CreateStore(exception, pending_exception_address());

    // Path B inlinee: propagate to the caller by returning normally with
    // Thread::pending_exception set.  do_llvm_inline_call emits a
    // check_pending_exception immediately after the inline call site in
    // the caller's IR; post AlwaysInlinerPass flattening the inlinee's
    // ret becomes an unconditional branch to that caller continuation,
    // and the caller's own emit_handler_checks dispatches against the
    // CALLER's exception table using the CALLER's own statepoint-id +
    // deopt bundle.
    //
    // This is a cost choice, not a correctness requirement.  Yuhu used to
    // need it because a bundle captured inside an inlinee described only
    // the inlinee's frame; that limitation is gone, since the debug
    // recorder now walks the inline-node chain and rebuilds one
    // CallSiteDeoptBundleFrameHolder (call site + deopt bundle + frame
    // layout) per level, with decache_for_inlinee_call() having already
    // materialized each enclosing level's state at its invoke site.  So
    // deopting at the inlinee's throw site would reconstruct the whole
    // virtual frame correctly today -- it would just pay an uncommon_trap
    // plus a full frame unpack for every throw that crosses the boundary,
    // which the caller-side check avoids.  See the frame-state note on
    // YuhuInliner::is_llvm_inlineable.
    //
    // The unified_exit_block's `ret` for a non-void inlinee reads from
    // return_slot; for the exception path we've not stashed anything
    // there (handle_return's `if (type != T_VOID)` branch is guarded
    // out by the exception OR result assertion above).  Initialize
    // return_slot to a null value so the ret operand is defined; the
    // caller discards it once it sees pending_exception.
    if (function()->is_inlinee()) {
      llvm::Value* rs = function()->return_slot();
      if (rs != NULL && target()->return_type()->size() != 0) {
        llvm::Type* ret_llvm_type =
          YuhuType::to_stackType(target()->return_type()->basic_type());
        builder()->CreateStore(llvm::Constant::getNullValue(ret_llvm_type), rs);
      }
      builder()->CreateBr(function()->unified_exit_block());
      return;
    }
  }

  // Store the return value into the function-scope return slot.
  // The unified exit block loads from this slot and returns it via ret.
  // This replaces the old CreatePopFrame approach which wrote to the caller's
  // interpreter expression stack — a location the i2c adapter never reads
  // after a compiled method return (the i2c adapter only consumes x0).
  if (type != T_VOID) {
    llvm::Value* ret_slot = function()->return_slot();
    assert(ret_slot != NULL, "return slot must exist for non-void returns");
    llvm::StoreInst* ret_store = builder()->CreateStore(
      pop_result(type)->generic_value(),
      ret_slot);
    // Stamp the handoff.  For a non-void method the result always travels through
    // memory rather than through SSA: the unified exit block loads this slot back,
    // and after AlwaysInliner flattens a Path B inlinee the reader is the caller.
    // That load hangs off the frame alloca, so it is not a user of any allocation
    // anchor and a use-graph walk cannot reach it from the producer side.  The tag
    // names the channel for YuhuEscapeAnalysisPass, which indexes the slot's loads
    // and stores, follows the reload into the caller's uses to settle the escape
    // verdict, forwards it to the stack object when the allocation is
    // scalar-replaced, and refuses the candidate if the slot can hold anything
    // else.  Without that the pass would read this store as a recoverable spill,
    // nullify it in scalarReplace step 6 and hand the caller a null.  Only the
    // value-carrying store is tagged: the exception-path store above writes
    // a constant null and no anchor can flow to it.
    ret_store->setMetadata("yuhu.return.slot",
                           MDNode::get(builder()->getContext(), SmallVector<llvm::Metadata *, 0>()));
  }

  if (exception) {
      // jump to unwind handler
      uint64_t statepoint_id = YuhuStatepointIDGenerator::next();

      YuhuDebugInformationRecorder::get()->register_call_site(statepoint_id,
                                                              inline_node_or_method(),
                                                              (uint64_t)&YuhuRuntime::go_unwind,
                                                              CallSiteType::unwind_call,
                                                              bci());
//
      llvm::Module* mod = builder()->GetInsertBlock()->getModule();
      llvm::FunctionType* unwind_ftype = llvm::FunctionType::get(llvm::Type::getVoidTy(mod->getContext()), false);
      llvm::FunctionCallee poll_fn = mod->getOrInsertFunction("yuhu.go_unwind", unwind_ftype);
      llvm::CallInst* call = builder()->CreateCall(unwind_ftype, poll_fn.getCallee(), {});

      llvm::LLVMContext &Ctx = builder()->getContext();
      llvm::AttrBuilder AB(Ctx);
      AB.addAttribute("statepoint-id", std::to_string(statepoint_id));
      llvm::AttributeList Attrs = llvm::AttributeList::get(Ctx, llvm::AttributeList::FunctionIndex, AB);
      call->setAttributes(Attrs);

      // because Unreachable, unified_exit_block may be eliminated by llvm
      builder()->CreateUnreachable();
      return;
  }

  // CRITICAL: Jump to the unified exit block instead of creating multiple rets
  // The unified exit block contains the epilogue marker and ret instruction
  // This ensures we only have ONE marker in the entire function
  builder()->CreateBr(function()->unified_exit_block());
}

void YuhuTopLevelBlock::do_arraylength() {
  YuhuValue *array = pop();
  check_null(array);
  Value *length = builder()->CreateArrayLength(array->jarray_value());
  push(YuhuValue::create_jint(length, false));
}

void YuhuTopLevelBlock::do_aload(BasicType basic_type) {
  YuhuValue *index = pop();
  YuhuValue *array = pop();

  check_null(array);
  check_bounds(array, index);

  // For T_OBJECT with compressed oops, array elements are stored as i32 (narrowOop),
  // not as ptr. We need to load as i32 first, then decompress.
  Value *value;
  if (basic_type == T_OBJECT && UseCompressedOops) {
    // Load as i32 (compressed pointer)
    llvm::Type* narrow_oop_type = YuhuType::jint_type();  // i32 for compressed oop
    Value* addr = builder()->CreateArrayAddress(
      array->jarray_value(), basic_type, index->jint_value());
    // Opaque pointers: load the narrowOop directly from the element address
    // (a bitcast would be invalid across address spaces now that element
    // addresses are addrspace(1) GEPs)
    Value *compressed = builder()->CreateLoad(narrow_oop_type, addr, "compressed_oop");
    value = builder()->CreateDecodeHeapOop(compressed, array->jarray_value(), 0);
  } else {
    // Normal load for non-compressed oops or other types
    llvm::Type* element_type = YuhuType::to_arrayType(basic_type);
    value = builder()->CreateLoad(
      element_type,  // Explicitly pass type for LLVM 20+
      builder()->CreateArrayAddress(
        array->jarray_value(), basic_type, index->jint_value()));
    
    // Do normal type conversion
    llvm::Type *stack_type = YuhuType::to_stackType(basic_type);  // Use llvm::Type to avoid conflict
    if (value->getType() != stack_type)
      value = builder()->CreateIntCast(value, stack_type, basic_type != T_CHAR);
  }

  switch (basic_type) {
  case T_BYTE:
  case T_CHAR:
  case T_SHORT:
  case T_INT:
    push(YuhuValue::create_jint(value, false));
    break;

  case T_LONG:
    push(YuhuValue::create_jlong(value, false));
    break;

  case T_FLOAT:
    push(YuhuValue::create_jfloat(value));
    break;

  case T_DOUBLE:
    push(YuhuValue::create_jdouble(value));
    break;

  case T_OBJECT:
    
    // You might expect that array->type()->is_array_klass() would
    // always be true, but it isn't.  If ciTypeFlow detects that a
    // value is always null then that value becomes an untyped null
    // object.  Yuhu doesn't presently support this, so a generic
    // T_OBJECT is created.  In this case we guess the type using
    // the BasicType we were supplied.  In reality the generated
    // code will never be used, as the null value will be caught
    // by the above null pointer check.
    // http://icedtea.classpath.org/bugzilla/show_bug.cgi?id=324
    push(
      YuhuValue::create_generic(
        array->type()->is_array_klass() ?
          ((ciArrayKlass *) array->type())->element_type() :
          ciType::make(basic_type),
        value, false));
    break;

  default:
    tty->print_cr("Unhandled type %s", type2name(basic_type));
    ShouldNotReachHere();
  }
}

void YuhuTopLevelBlock::do_astore(BasicType basic_type) {
  YuhuValue *svalue = pop();
  YuhuValue *index  = pop();
  YuhuValue *array  = pop();

  check_null(array);
  check_bounds(array, index);

  Value *value;
  // The decoded element, kept aside because G1's remembered-set barrier tests
  // the real address of the reference being stored; card-table heaps ignore it.
  Value *ref_value = NULL;
  switch (basic_type) {
  case T_BYTE:
  case T_CHAR:
  case T_SHORT:
  case T_INT:
    value = svalue->jint_value();
    break;

  case T_LONG:
    value = svalue->jlong_value();
    break;

  case T_FLOAT:
    value = svalue->jfloat_value();
    break;

  case T_DOUBLE:
    value = svalue->jdouble_value();
    break;

  case T_OBJECT:
    value = svalue->jobject_value();
    ref_value = value;               // before the encode turns it into 32 bits
    if (UseCompressedOops) {
        value = builder()->CreateEncodeHeapOop(value); // ptr addrspace(1) → i32
    }
    break;

  default:
    tty->print_cr("Unhandled type %s", type2name(basic_type));
    ShouldNotReachHere();
  }

  llvm::Type *array_type = YuhuType::to_arrayType(basic_type);  // Use llvm::Type to avoid conflict
  if (value->getType() != array_type)
    value = builder()->CreateIntCast(value, array_type, basic_type != T_CHAR);

  Value *addr = builder()->CreateArrayAddress(
    array->jarray_value(), basic_type, index->jint_value(), "addr");

  // Same order as TemplateTable::do_oop_store: SATB pre barrier while the
  // element still holds its old value, store, then the post barrier.
  if (basic_type == T_OBJECT)
    builder()->CreatePreBarrierSet(oopDesc::bs(), thread(), addr);

  builder()->CreateStore(value, addr);

  if (basic_type == T_OBJECT) // XXX or T_ARRAY?
    builder()->CreateUpdateBarrierSet(oopDesc::bs(), thread(), addr, ref_value);
}

void YuhuTopLevelBlock::do_return(BasicType type) {
  if (target()->intrinsic_id() == vmIntrinsics::_Object_init)
    call_register_finalizer(local(0)->jobject_value());
  maybe_add_safepoint();
  handle_return(type, NULL);
}

void YuhuTopLevelBlock::do_athrow() {
  // Snapshot before popping: a re-executing deopt from handler dispatch has
  // to show the interpreter frame with the exception still on the stack.
  YuhuState *throw_state = current_state()->copy();
  YuhuValue *exception = pop();
  check_null(exception);
  handle_exception(exception->jobject_value(), EX_CHECK_FULL, throw_state);
}

void YuhuTopLevelBlock::do_goto() {
  do_branch(ciTypeFlow::GOTO_TARGET);
}

void YuhuTopLevelBlock::do_jsr() {
  push(YuhuValue::address_constant(iter()->next_bci()));
  do_branch(ciTypeFlow::GOTO_TARGET);
}

void YuhuTopLevelBlock::do_ret() {
  assert(local(iter()->get_index())->address_value() ==
         successor(ciTypeFlow::GOTO_TARGET)->start(), "should be");
  do_branch(ciTypeFlow::GOTO_TARGET);
}

// All propagation of state from one block to the next (via
// dest->add_incoming) is handled by these methods:
//   do_branch
//   do_if_helper
//   do_switch
//   handle_exception

void YuhuTopLevelBlock::do_branch(int successor_index) {
  YuhuTopLevelBlock *dest = successor(successor_index);
  builder()->CreateBr(dest->entry_block());
  dest->add_incoming(current_state());
}

void YuhuTopLevelBlock::do_if(ICmpInst::Predicate p,
                               YuhuValue*         b,
                               YuhuValue*         a) {
  Value *llvm_a, *llvm_b;
  if (a->is_jobject()) {
    // Compare oops as addrspace(1) pointers.  A ptrtoint here would escape
    // the reference from RS4GC's liveness.  (With the module DataLayout's -ni
    // marker removed, this branch is also no longer at risk of being folded
    // away by a poisoned constant-derived addrspace(1) operand.)
    llvm_a = a->jobject_value();
    llvm_b = b->jobject_value();
  }
  else {
    llvm_a = a->jint_value();
    llvm_b = b->jint_value();
  }
  do_if_helper(p, llvm_b, llvm_a, current_state(), current_state());
}

void YuhuTopLevelBlock::do_if_helper(ICmpInst::Predicate p,
                                      Value*              b,
                                      Value*              a,
                                      YuhuState*         if_taken_state,
                                      YuhuState*         not_taken_state) {
  YuhuTopLevelBlock *if_taken  = successor(ciTypeFlow::IF_TAKEN);
  YuhuTopLevelBlock *not_taken = successor(ciTypeFlow::IF_NOT_TAKEN);

  // Option B: profile-driven hot-edge orientation.  If the caller MDO's
  // BranchData says the not-taken edge is strictly hotter, invert the
  // comparison predicate and swap the two successors so the br's first
  // successor is the hot one.  This is a semantics-preserving rewrite:
  // add_incoming() stays bound to the *semantic* if_taken/not_taken
  // YuhuTopLevelBlock pointers (which own the ciTypeFlow edge and the
  // phi insertion), not to the emission order of the br.  Branch
  // probabilities are a hint, not a speculation, so no guard and no
  // deopt trap is required here.
  uint taken_cnt = 0, not_taken_cnt = 0;
  const bool have_profile = branch_profile(bci(), taken_cnt, not_taken_cnt);
  const bool swap = have_profile && not_taken_cnt > taken_cnt;

  ICmpInst::Predicate emit_p = swap ? ICmpInst::getInversePredicate(p) : p;
  Value* cond = builder()->CreateICmp(emit_p, a, b);

  BasicBlock* hot_bb  = swap ? not_taken->entry_block() : if_taken->entry_block();
  BasicBlock* cold_bb = swap ? if_taken->entry_block()  : not_taken->entry_block();
  const uint  hot_cnt  = swap ? not_taken_cnt : taken_cnt;
  const uint  cold_cnt = swap ? taken_cnt     : not_taken_cnt;

  BranchInst* br = builder()->CreateCondBr(cond, hot_bb, cold_bb);

  // Attach !prof { !"branch_weights", i32 hot, i32 cold } for LLVM's
  // SimplifyCFG / MachineBlockPlacement / AArch64 branch-lowering
  // passes.  LLVM's verifier rejects zero weights, so clamp both sides
  // to 1 while preserving the ratio's direction.
  if (have_profile) {
    llvm::LLVMContext& ctx = builder()->GetInsertBlock()->getContext();
    llvm::Type* int32 = llvm::Type::getInt32Ty(ctx);
    const uint w_hot  = hot_cnt  == 0 ? 1u : hot_cnt;
    const uint w_cold = cold_cnt == 0 ? 1u : cold_cnt;
    llvm::Metadata* ops[] = {
      llvm::MDString::get(ctx, "branch_weights"),
      llvm::ConstantAsMetadata::get(llvm::ConstantInt::get(int32, w_hot)),
      llvm::ConstantAsMetadata::get(llvm::ConstantInt::get(int32, w_cold)),
    };
    br->setMetadata(llvm::LLVMContext::MD_prof, llvm::MDNode::get(ctx, ops));
  }

  if_taken->add_incoming(if_taken_state);
  not_taken->add_incoming(not_taken_state);
}

// Reads the caller MDO's BranchData slice for a conditional bytecode
// at `bci`.  Uses the same access pattern as the devirtualization
// planner: method_data_or_null() VM_ENTRY-snapshots the MDO, is_mature()
// gates on the live compilation-policy predicate, bci_to_data() returns
// the already-copied ciProfileData entry, and we tag-check before
// down-casting.  Never call ciMethodData::load_data() directly here --
// translate_from walks every entry and calls ciEnv::get_klass which
// asserts IS_IN_VM on this native compiler thread.
//
// Optimized tier only: profile-driven layout is a level-6 decision, so
// CompLevel_yuhu_fast (and any level below it) must emit the same IR it
// always did, without paying for MDO reads.  Same tier convention as
// YuhuInlinePlanner, which likewise no-ops outside CompLevel_yuhu_optimized.
bool YuhuTopLevelBlock::branch_profile(int bci, uint& taken, uint& not_taken) {
  taken = not_taken = 0;
  if (!YuhuBranchProbabilities) return false;
  if (env() == NULL || env()->comp_level() != CompLevel_yuhu_optimized) return false;
  ciMethodData* mdo = target()->method_data_or_null();
  if (mdo == NULL || !mdo->is_mature()) return false;
  ciProfileData* data = mdo->bci_to_data(bci);
  if (data == NULL) return false;
  // JDK8 lays conditional branches out as BranchData (a JumpData
  // subclass).  ProfileData exposes a generated `is_BranchData()`
  // virtual (the same pattern the devirtualization path uses with
  // `is_VirtualCallData()`); the underlying DataLayout::branch_data_tag
  // is not publicly readable via ProfileData::tag() in this fork.
  if (!data->is_BranchData()) return false;
  BranchData* bd = data->as_BranchData();
  taken     = bd->taken();
  not_taken = bd->not_taken();
  return (taken + not_taken) > 0;
}

// Returns true when profile evidence at the current bci permits speculating
// that the operand at this checkcast site is never null.  The null_seen bit
// is written by the template interpreter (interp_masm_aarch64.cpp
// profile_null_seen at checkcast/instanceof/aastore) and mirrored by Yuhu's
// tier-0 twin (write_insts_profile_null_seen in yuhu_templateTable_aarch64).
// A mature MDO at a checkcast bci whose BitData slice has never had its
// null_seen flag set is the signal that the JVMS-required null NO-OP path
// may be safely replaced by an uncommon trap.  The slice is either a plain
// BitData (TypeProfileCasts=off) or, under the aarch64 default of
// TypeProfileCasts=true, a larger VirtualCallData that inherits BitData
// transitively; the generated is_BitData()/as_BitData() virtuals dispatch
// correctly for both.  Gate order mirrors branch_profile / multi_branch_data:
// product flag first, comp_level second, then MDO liveness.
bool YuhuTopLevelBlock::speculate_never_null_at_cast() {
  if (!YuhuProfileNullCast) return false;
  if (env() == NULL || env()->comp_level() != CompLevel_yuhu_optimized) return false;
  ciMethodData* mdo = target()->method_data_or_null();
  if (mdo == NULL || !mdo->is_mature()) return false;
  ciProfileData* data = mdo->bci_to_data(bci());
  if (data == NULL) return false;
  if (!data->is_BitData()) return false;
  return !data->as_BitData()->null_seen();
}

void YuhuTopLevelBlock::do_switch() {
  int len = switch_table_length();

  // Option R2 (metadata-only): weight vector for !prof branch_weights,
  // ordered [default successor, then cases in addCase order] -- the
  // layout LLVM 20's BPI expects (verified against the linked
  // toolchain).  Case emission order stays in bytecode order: jump
  // tables dispatch by value-lo index and clusterifySwitch re-sorts by
  // value and clusters from these probabilities, so operand order is
  // cosmetic; the weights are the optimization.
  MultiBranchData* mb = multi_branch_data(bci());
  GrowableArray<julong> weights(len + 1);
  const bool have_profile = (mb != NULL);
  if (have_profile) {
    weights.append(mb->default_count());
  }

  YuhuTopLevelBlock *dest_block = successor(ciTypeFlow::SWITCH_DEFAULT);
  SwitchInst *switchinst = builder()->CreateSwitch(
    pop()->jint_value(), dest_block->entry_block(), len);
  dest_block->add_incoming(current_state());

  for (int i = 0; i < len; i++) {
    int dest_bci = switch_dest(i);
    // MultiBranchData row i corresponds 1:1 to bytecode case index i
    // (value - lo for tableswitch, pair index for lookupswitch), which
    // is exactly this loop's iteration variable.
    const uint case_cnt = (have_profile && i < mb->number_of_cases())
                              ? mb->count_at(i) : 0;
    if (dest_bci != switch_default_dest()) {
      dest_block = bci_successor(dest_bci);
      switchinst->addCase(
        LLVMValue::jint_constant(switch_key(i)),
        dest_block->entry_block());
      dest_block->add_incoming(current_state());
      if (have_profile) {
        weights.append(case_cnt);
      }
    } else if (have_profile) {
      // Cases folded into the default successor must move their traffic
      // into the default weight, or BPI understates the default edge.
      weights.at_put(0, weights.at(0) + case_cnt);
    }
  }

  // Attach the weights.  The LLVM verifier rejects zero entries, so
  // clamp zeros to 1 (same policy as do_if_helper) and cap at max uint
  // for the i32 operand type.  If the row count disagreed with the
  // bytecode table (corrupt or oddly-sized MDO), emit no metadata
  // rather than a positional mismatch.
  if (have_profile && weights.length() == (int)(switchinst->getNumCases() + 1)) {
    llvm::LLVMContext& ctx = builder()->GetInsertBlock()->getContext();
    llvm::Type* int32 = llvm::Type::getInt32Ty(ctx);
    llvm::SmallVector<llvm::Metadata*, 16> ops;
    ops.push_back(llvm::MDString::get(ctx, "branch_weights"));
    for (int k = 0; k < weights.length(); k++) {
      julong w = weights.at(k);
      if (w == 0)                 { w = 1; }
      else if (w > 0xFFFFFFFFull) { w = 0xFFFFFFFFull; }
      ops.push_back(llvm::ConstantAsMetadata::get(
          llvm::ConstantInt::get(int32, w)));
    }
    switchinst->setMetadata(llvm::LLVMContext::MD_prof, llvm::MDNode::get(ctx, ops));
  }
}

// Reads the caller MDO's MultiBranchData slice for a switch bytecode
// at `bci`.  Same snapshot discipline as branch_profile: this fork
// allocates multi_branch_data_tag for every tableswitch/lookupswitch
// with one row per case index and no truncation, and all cells are
// plain ints, so reads after method_data_or_null() are pure memory
// reads on the already-copied buffer and safe in native state.
// Returns NULL on any of: flag off, compiling below the optimized tier,
// missing/immature MDO, wrong tag, or every counter zero.
//
// The tier gate mirrors branch_profile: only CompLevel_yuhu_optimized
// consumes switch profiles, so the fast tier keeps its original IR.
MultiBranchData* YuhuTopLevelBlock::multi_branch_data(int bci) {
  if (!YuhuSwitchProfile) return NULL;
  if (env() == NULL || env()->comp_level() != CompLevel_yuhu_optimized) return NULL;
  ciMethodData* mdo = target()->method_data_or_null();
  if (mdo == NULL || !mdo->is_mature()) {
    return NULL;
  }
  ciProfileData* data = mdo->bci_to_data(bci);
  if (data == NULL) {
    return NULL;
  }
  if (!data->is_MultiBranchData()) {
    return NULL;
  }
  MultiBranchData* mb = data->as_MultiBranchData();
  julong total = mb->default_count();
  const int nc = mb->number_of_cases();
  for (int i = 0; i < nc; i++) {
    total += mb->count_at(i);
  }
  return total > 0 ? mb : NULL;
}

ciMethod* YuhuTopLevelBlock::improve_virtual_call(ciMethod*   caller,
                                              ciInstanceKlass* klass,
                                              ciMethod*        dest_method,
                                              ciType*          receiver_type) {
  // If the method is obviously final then we are already done
  if (dest_method->can_be_statically_bound())
    return dest_method;

  // Array methods are all inherited from Object and are monomorphic
  if (receiver_type->is_array_klass() &&
      dest_method->holder() == java_lang_Object_klass())
    return dest_method;

  // This code can replace a virtual call with a direct call if this
  // class is the only one in the entire set of loaded classes that
  // implements this method.  This makes the compiled code dependent
  // on other classes that implement the method not being loaded, a
  // condition which is enforced by the dependency tracker.  If the
  // dependency tracker determines a method has become invalid it
  // will mark it for recompilation, causing running copies to be
  // deoptimized.  Yuhu now supports dependent deoptimization through
  // YuhuCompiler::generate_deopt_handler (adr lr, current_pc + far
  // jump to SharedRuntime::deopt_blob()->unpack()), so this
  // optimization is safe to enable.
  // Historically disabled while the deopt entry was missing:
  // http://icedtea.classpath.org/bugzilla/show_bug.cgi?id=481

  // All other interesting cases are instance classes
  if (!receiver_type->is_instance_klass())
    return NULL;

  // Attempt to improve the receiver
  ciInstanceKlass* actual_receiver = klass;
  ciInstanceKlass *improved_receiver = receiver_type->as_instance_klass();
  if (improved_receiver->is_loaded() &&
      improved_receiver->is_initialized() &&
      !improved_receiver->is_interface() &&
      improved_receiver->is_subtype_of(actual_receiver)) {
    actual_receiver = improved_receiver;
  }

  // Attempt to find a monomorphic target for this call using
  // class heirachy analysis.
  ciInstanceKlass *calling_klass = caller->holder();
  ciMethod* monomorphic_target =
    dest_method->find_monomorphic_target(calling_klass, klass, actual_receiver);
  if (monomorphic_target != NULL) {
    assert(!monomorphic_target->is_abstract(), "shouldn't be");

    function()->dependencies()->assert_unique_concrete_method(actual_receiver, monomorphic_target);
  }

  // Replace the virtual call with a direct one.  This makes
  // us dependent on that target method not getting overridden
  // by dynamic class loading.  A later class load that violates
  // assert_unique_concrete_method flushes this nmethod and any
  // live frames deoptimize through the dependent-deopt entry.
  if (monomorphic_target != NULL) {
    return monomorphic_target;
  }

  // Because Opto distinguishes exact types from inexact ones
  // it can perform a further optimization to replace calls
  // with non-monomorphic targets if the receiver has an exact
  // type.  We don't mark types this way, so we can't do this.


  return NULL;
}

// Increment 2: profile-driven devirtualization guard.  Emitted before the
// body/callee substituted for the site's runtime receiver.  Exact klass
// equality is sufficient because the profile records the concrete klass the
// site actually dispatched to; a mismatch means the speculative target may
// be wrong, so we back out to the interpreter (which performs the real
// vtable dispatch) via a Reason_class_check / Action_reinterpret trap.
//
// do_trap() builds the deopt bundle from current_state(); we invoke it
// before the inlinee or direct call has popped the receiver/args, so the
// pre-invoke frame state is what gets materialized.  The interpreter then
// reexecutes the invokevirtual normally against the actual receiver.
void YuhuTopLevelBlock::emit_devirtualize_guard(YuhuValue* receiver, ciKlass* expected_klass) {
  assert(receiver != NULL, "receiver required for devirt guard");
  assert(expected_klass != NULL, "profiled klass required");

  Value* recv_obj   = receiver->jobject_value();
  Value* recv_klass = builder()->load_klass_from_object(recv_obj);
  Value* expected   = builder()->CreateInlineMetadata(expected_klass, YuhuType::klass_type());
  Value* klass_eq   = builder()->CreateICmpEQ(recv_klass, expected);

  BasicBlock* guard_ok   = function()->CreateBlock("deopt_guard_ok");
  BasicBlock* guard_fail = function()->CreateBlock("deopt_guard_fail");
  builder()->CreateCondBr(klass_eq, guard_ok, guard_fail);

  // Guard-fail path:  terminate the block with the trap.  do_trap decaches
  // the complete pre-invoke state and emits llvm.experimental.deoptimize;
  // register_call_site sets CallSiteType::deopt_call, which the debug-info
  // recorder maps to reexecute=true so the interpreter redoes the invoke.
  builder()->SetInsertPoint(guard_fail);
  do_trap(Deoptimization::make_trap_request(
      Deoptimization::Reason_class_check,
      Deoptimization::Action_reinterpret));

  // Continue in guard_ok with the same pre-invoke virtual state.  do_trap
  // only reads current_state() and terminates guard_fail with a Return, so
  // current_state() is unchanged here.
  builder()->SetInsertPoint(guard_ok);
}

bool YuhuTopLevelBlock::do_llvm_inline_call(YuhuFunction*        func,
                                             YuhuInlineTree*      inline_tree,
                                             YuhuInlineNode*      inline_node,
                                             bool                 is_static) {
    ciMethod* call_method = inline_node->method();
  // Name the inlinee the same way YuhuCompiler::compile_method() names a
  // top-level function, purely for readability in IR dumps; LLVM
  // automatically uniquifies the name if it happens to collide with one
  // already in the module.
  const char* base_name = YuhuCompiler::methodname(
    call_method->holder()->name()->as_utf8(),
    call_method->name()->as_utf8());
  const char* inlinee_name = YuhuCompiler::funcname(base_name);

  YuhuFunction* inlinee = func->get_or_build_inlinee(inline_tree, inline_node, inlinee_name);

  // Collect arguments in natural Java order (deepest slot first), matching
  // the inlinee's own signature (see YuhuFunction::
  // generate_inlinee_entry_point_type): no dummy x0, just (this?, params...).
  // Unlike the real invoke path there is no register-vs-stack split to worry
  // about -- this call is guaranteed to be flattened away by the AlwaysInliner
  // pass long before it ever reaches a register allocator.
  std::vector<llvm::Value*> call_args;
  int arg_slots = call_method->arg_size();

  int i = arg_slots - 1;
  if (!is_static) {
    YuhuValue* recv_val = xstack(i);
    call_args.push_back(recv_val->jobject_value());
    i--;
  }
  for (; i >= 0; i--) {
    YuhuValue* v = xstack(i);
    switch (v->basic_type()) {
      case T_BOOLEAN:
      case T_BYTE:
      case T_CHAR:
      case T_SHORT:
      case T_INT:
        call_args.push_back(v->jint_value());
        break;
      case T_LONG:
        call_args.push_back(v->jlong_value());
        i--;  // skip the padding slot of the two-word value
        break;
      case T_FLOAT:
        call_args.push_back(v->jfloat_value());
        break;
      case T_DOUBLE:
        call_args.push_back(v->jdouble_value());
        i--;  // skip the padding slot of the two-word value
        break;
      case T_OBJECT:
      case T_ARRAY: {
        call_args.push_back(v->jobject_value());
        break;
      }
      default:
        ShouldNotReachHere();
    }
  }

  // Pop the receiver (if any) and the arguments off the expression stack.  The
  // inlinee cannot trap or safepoint on its own and its call vanishes before
  // codegen, so no OopMap is generated *for this call site*.  The caller's live
  // state is still materialized below (decache_for_inlinee_call) because its
  // deopt bundle is pulled into the enclosing poll's inline scope chain.
  for (int j = 0; j < arg_slots; j++)
    xpop();

    uint64_t statepoint_id = YuhuStatepointIDGenerator::next();
    // Materialize the caller's live locals / expression stack into the frame so
    // the deopt bundle below can describe the caller's scope level in the inline
    // chain.  The invoke arguments were already popped above, so this captures the
    // caller's post-invoke state -- matching the "register deopt bundle after
    // decache" ordering used for Java calls.
    decache_for_inlinee_call(statepoint_id);
    // must register deopt bundle after decache_for_Java_call pops values from expression stack
    // bci here doesn't need to be re-executed
    register_deopt_bundle(statepoint_id);
    // register call site to form scope desc chain
    YuhuDebugInformationRecorder::get()->register_call_site(statepoint_id,
                                                            inline_node_or_method(),
                                                            0,
                                                            CallSiteType::inlinee_call,
                                                            bci());

  llvm::CallInst* call = builder()->CreateCall(inlinee->function(), call_args);

  // Re-read the caller's oop slots after the (flattened) inlinee call, keeping the
  // cache/decache symmetry with the Java-call path.  No-op in practice: the inlinee
  // cannot suspend here and the cacher skips values that still hold a live LLVM
  // value.
  cache_after_inlinee_call();

  // M2: snapshot the caller's throw-site state BEFORE the result is
  // pushed onto xstack.  Same convention as do_call: the check_pending_
  // exception path we emit below captures this state and uses it to
  // build the caller's deopt bundle in case the caller's handler lookup
  // needs to fall back to interpreter re-execution (unloaded catch klass
  // via marshal_exception_mixed, or no caller-side handler at all).
  YuhuState *throw_state = current_state()->copy();

  // Push the result back onto the expression stack, matching bytecode
  // semantics (compare cache_after_Java_call(), minus its caching scan which
  // is only needed for a call that can actually suspend or deoptimize).
  if (call_method->return_type()->size()) {
    ciType* type;
    switch (call_method->return_type()->basic_type()) {
      case T_BOOLEAN:
      case T_BYTE:
      case T_CHAR:
      case T_SHORT:
        type = ciType::make(T_INT);
        break;
      default:
        type = call_method->return_type();
    }
    push(YuhuValue::create_generic(type, call, false));
  }

  // M2: dispatch an inlinee-thrown exception through the CALLER's
  // exception table.  handle_return's inlinee branch (see yuhuTopLevel
  // Block.cpp:909+) sets Thread::pending_exception and returns to this
  // continuation instead of hitting the top-level unwind patchpoint; we
  // then run the caller's own emit_handler_checks so a caller-level
  // try/catch around the (flattened) inline call site is honored with-
  // out interpreter fallback.  If the caller doesn't handle it either,
  // handle_exception here falls through to handle_return(T_VOID, excep-
  // tion) at the CALLER's level, which does hit the top-level unwind
  // patchpoint -- using the caller's own statepoint-id + bundle, which
  // correctly reconstructs the caller's interpreter frame for re-run.
  check_pending_exception(EX_CHECK_FULL, throw_state);

  // Mark that a safepoint check has occurred, matching do_call's convention.
  current_state()->set_has_safepointed(true);

  return true;
}

// Escape analysis (M2 tag / M3-pre inlining): the confined-initializer
// recognition lives in YuhuInliner::is_confined_initializer.  When
// YuhuInlineInitializers is on, that predicate lets may_be_inlinable accept
// the callee, so Path B builds a real llvm::Function for the <init> and
// AlwaysInliner flattens it: the field stores become visible in the caller's
// IR and the classifier reaches NoEscape without any help from a tag.  When
// the flag is off (or the callee falls outside the confined shape) do_call
// still emits a real <init> call and, if the callee is confined, attaches
// !yuhu.init_confined to it so YuhuEscapeAnalysisPass does not degrade the
// allocation to ArgEscape at that call.

void YuhuTopLevelBlock::do_call() {
  // Check raw bytecode for invokehandle (java_code() converts it to invokevirtual)
  Bytecodes::Code raw_bc = iter()->cur_bc_raw();
  bool is_invokehandle = (raw_bc == Bytecodes::_invokehandle);

  // Set frequently used booleans
  // For invokehandle, treat as invokestatic or invokespecial based on target method
  bool is_static = bc() == Bytecodes::_invokestatic;
  bool is_dynamic = bc() == Bytecodes::_invokedynamic;
  bool is_virtual = bc() == Bytecodes::_invokevirtual;
  bool is_interface = bc() == Bytecodes::_invokeinterface;

  // Find the method being called
  bool will_link;
  ciSignature* sig;
  ciMethod *dest_method = iter()->get_method(will_link, &sig);

  // For invokehandle, override is_static based on target method's staticness (like C1)
  if (is_invokehandle) {
    is_static = dest_method->is_static();
    is_virtual = false;  // invokehandle is never virtual
  }

  assert(will_link || is_dynamic || is_invokehandle, "typeflow responsibility (invokedynamic/invokehandle may not be linked yet)");
  // invokedynamic target method is typically static (lambda factories, MH intrinsics)
  // but the spec allows instance methods too (receiver passed as explicit argument).
  // So we only assert is_static for invokestatic, not for invokedynamic.
  // For invokehandle, the target is a LambdaForm method which can be static or instance.
  if (!is_dynamic && !is_invokehandle) {
    assert(dest_method->is_static() == is_static, "must match bc");
  }

  // Find the class of the method being called.  Note
  // that the superclass check in the second assertion
  // is to cope with a hole in the spec that allows for
  // invokeinterface instructions where the resolved
  // method is a virtual method in java.lang.Object.
  // javac doesn't generate code like that, but there's
  // no reason a compliant Java compiler might not.

  // Precise definitions:
  // holder_klass: The class that declares/owns the method being called
  // klass: The declared type of the receiver object (from the bytecode)
  // Case #1:
  //  interface List {
  //          void add(Object x);  // ← declared in List
  //  }
  //  class ArrayList implements List {
  //          void add(Object x) { ... }  // ← implementation
  //  }
  //  void test() {
  //      List obj = new ArrayList();  // ← declared type is List
  //      obj.add("item");              // ← invokeinterface List.add
  //  }
  //  At the invokeinterface instruction:
  //  holder_klass = List (where add() is declared)
  //  klass = List (the declared type of obj)
  // Case #2:
  //  void test() {
  //      ArrayList obj = new ArrayList();  // ← declared type is ArrayList
  //      ((List)obj).toString();            // ← invokeinterface List.toString
  //  }
  //  holder_klass = Object (where toString() is actually declared - List doesn't declare it)
  //  klass = List (the type after the cast)
  ciInstanceKlass *holder_klass  = dest_method->holder();
  assert(holder_klass->is_loaded(), "typeflow responsibility");
  assert(holder_klass->is_interface() ||
         holder_klass->super() == NULL ||
         !is_interface, "must match bc");

  bool is_forced_virtual = is_interface && holder_klass == java_lang_Object_klass();

  ciKlass *holder = iter()->get_declared_method_holder();
  ciInstanceKlass *klass =
    ciEnv::get_instance_klass_for_declared_method_holder(holder);

  if (is_forced_virtual) {
    klass = java_lang_Object_klass();
  }

  // Find the receiver in the stack.  We do this before
  // trying to inline because the inliner can only use
  // zero-checked values, not being able to perform the
  // check itself.
  // invokedynamic has no receiver (like invokestatic).
  YuhuValue *receiver = NULL;
  if (!is_static && !is_dynamic) {
    receiver = xstack(dest_method->arg_size() - 1);
    check_null(receiver);
  }

  // Try to improve non-direct calls
  bool call_is_virtual = is_virtual || is_interface;
  ciMethod *call_method = dest_method;

  // Increment 2: profile-driven devirtualization takes precedence over the
  // CHA improve when the inline tree carries a devirtualized child for this
  // bci (recorded by YuhuInlinePlanner::virtual_call_target).  The runtime
  // receiver-klass guard emitted here is what makes the substitution safe;
  // the CHA improve below only returns non-null for already statically-bound
  // targets where no guard is required.
  //
  // Same path handles _invokeinterface sites: the planner accepts both
  // bytecode kinds (their MDO slices share the VirtualCallData layout in
  // JDK8), the guard only reads the receiver oop's klass and compares it
  // against the profiled concrete klass, and after substitution the site
  // becomes a direct call_method with call_is_virtual=false, which the
  // existing inline / real-call machinery below already supports.
  if (is_virtual || is_interface) {
    YuhuFunction* func_tree = function();
    YuhuInlineNode* devirt_child = NULL;
    if (func_tree != NULL && func_tree->inline_tree() != NULL &&
        func_tree->inline_tree()->llvm_inline_allowed() &&
        func_tree->inline_node_or_method() != NULL &&
        func_tree->inline_node_or_method()->is_inline_node()) {
      devirt_child = func_tree->inline_node_or_method()->as_inline_node()->find_child_by_bci(bci());
    }
    if (devirt_child != NULL && devirt_child->is_devirtualized()) {
      emit_devirtualize_guard(receiver, devirt_child->expected_recv_klass());
      call_method = devirt_child->method();
      call_is_virtual = false;
    }
  }

  if (call_is_virtual) {
    ciMethod *optimized_method = improve_virtual_call(
      target(), klass, dest_method, receiver->type());
    if (optimized_method) {
      call_method = optimized_method;
      call_is_virtual = false;
    }
  }

  // Try to inline the call
  if (!call_is_virtual && !is_dynamic && !is_invokehandle) {
    // Check if we have an inline tree and this BCI is marked for inlining
    YuhuInlineNode* child_inline_node = NULL;
    YuhuFunction* func = function();
    if (func != NULL && func->inline_tree() != NULL && func->inline_tree()->llvm_inline_allowed() &&
        func->inline_node_or_method() != NULL && func->inline_node_or_method()->is_inline_node()) {
        child_inline_node = func->inline_node_or_method()->as_inline_node()->find_child_by_bci(bci());
    }
    
    if (child_inline_node != NULL) {
        // Design-1 fix: when CHA (improve_virtual_call) resolved a different
        // concrete target than what the pre-pass planner recorded (which used
        // the declared CP method), re-plan the CHA target's subtree so depth-2+
        // nested calls inside the concrete method are also inlined.
        if (call_method != child_inline_node->method()) {
          if (YuhuTraceInlining) {
            tty->print_cr("[Yuhu] CHA target mismatch at bci %d: planner=%s cha=%s",
                          bci(),
                          child_inline_node->method()->name()->as_utf8(),
                          call_method->name()->as_utf8());
          }
          // Check the CHA target is inlineable with the hot-site size budget.
          if (YuhuInliner::is_llvm_inlineable(call_method, NULL, YuhuHotInlineSize)) {
            int depth = child_inline_node->inline_depth();
            YuhuInlineNode* parent = child_inline_node->parent();
            child_inline_node = new YuhuInlineNode(call_method, bci(), depth, parent);
            // Walk the new target's bytecodes to discover nested inlining opportunities.
            YuhuInlinePlanner::replan_node(func->inline_tree(), child_inline_node, depth);
          } else {
            child_inline_node = NULL;
          }
        }
    }

    if (child_inline_node != NULL) {
      // This BCI is marked for inlining in the inline tree
      if (YuhuTraceInlining) {
        tty->print_cr("[Yuhu] Inlining %s at bci %d (depth %d)",
                      call_method->name()->as_utf8(), bci(), child_inline_node->inline_depth());
      }

      // M0 of LLVM-IR inlining: for a branchy-but-quiescent callee, build it
      // as its own alwaysinline llvm::Function and emit a direct call to it
      // (see YuhuFunction::build_inlinee) instead of the stub-based compiled
      // call below.  AlwaysInlinerPass, run over the whole module in
      // YuhuCompiler::compile_method() once A's IR is complete, flattens
      // this call away before anything else looks at the IR.
        bool inlined = do_llvm_inline_call(func, func->inline_tree(), child_inline_node, is_static);
        assert(inlined, "just checking");
        return;
    } else {
      // No inline tree or this BCI is not marked - use old single-level inlining
      if (YuhuInliner::attempt_inline(call_method, current_state(), stack(), bci())) {
        return;
      }
    }
  }

    // IMPORTANT: Build argument list BEFORE decache_for_Java_call()!
    // decache will pop all arguments from the stack via xpop(),
    // so we must collect them first.
    //
    // CRITICAL: Must match HotSpot's Java calling convention for AArch64
    // x0 = dummy/return value slot (unused for input parameters)
    // x1 = first parameter (NULL for static, receiver for non-static)
    // x2+ = remaining parameters
    // See: assembler_aarch64.hpp line 77-82
    std::vector<Value*> call_args;
    int arg_slots = call_method->arg_size();

    // For invokedynamic and invokehandle, arg_size() includes the appendix slot, but the appendix
    // is NOT on the operand stack at the bytecode level. We need to collect only
    // the regular arguments from the stack, then push the appendix separately.
    bool has_appendix = (is_dynamic || is_invokehandle) && iter()->has_appendix();
    int stack_arg_slots = has_appendix ? (arg_slots - 1) : arg_slots;

    // calculate number of int registers, number of float register and number of parameters in stack
    // it is a little bit different with hotspot ABI
    // 8 int registers are x0-x7, and x0 is empty, need to manually populate x0 in stub
    // 8 float registers are d0-d7
    uint int_args = 0;
    uint fp_args = 0;
    GrowableArray<BasicType> reg_basic_types;
    GrowableArray<BasicType> stk_basic_types;

    // Add dummy value for x0 (unused input slot, used for return value)
    call_args.push_back(LLVMValue::intptr_constant(0));
    int_args++; // x0 is empty, but int_args increases

    if (is_static || is_dynamic) {
        // Static/dynamic: x1 = first parameter, x2+ = remaining parameters
        // invokedynamic has no receiver (like invokestatic).
        // Collect regular arguments from stack in reverse order (excluding appendix).
        for (int i = stack_arg_slots - 1; i >= 0; i--) {
            YuhuValue* v = xstack(i);
            switch (v->basic_type()) {
                case T_BOOLEAN:
                case T_BYTE:
                case T_CHAR:
                case T_SHORT:
                case T_INT:
                    call_args.push_back(v->jint_value());
                    if (int_args < 8) {
                        reg_basic_types.append(v->basic_type());
                        int_args++;
                    } else {
                        stk_basic_types.append(v->basic_type());
                    }
                    break;
                case T_LONG:
                    call_args.push_back(v->jlong_value());
                    if (int_args < 8) {
                        reg_basic_types.append(v->basic_type());
                        int_args++;
                    } else {
                        stk_basic_types.append(v->basic_type());
                    }
                    // the next slot is padding slot for T_LONG2, just skip it, otherwise xstack() fails
                    i--;
                    break;
                case T_FLOAT:
                    call_args.push_back(v->jfloat_value());
                    if (fp_args < 8) {
                        reg_basic_types.append(v->basic_type());
                        fp_args++;
                    } else {
                        stk_basic_types.append(v->basic_type());
                    }
                    break;
                case T_DOUBLE:
                    call_args.push_back(v->jdouble_value());
                    if (fp_args < 8) {
                        reg_basic_types.append(v->basic_type());
                        fp_args++;
                    } else {
                        stk_basic_types.append(v->basic_type());
                    }
                    // the next slot is padding slot for T_DOUBLE2, just skip it, otherwise xstack() fails
                    i--;
                    break;
                case T_OBJECT:
                case T_ARRAY:
                    call_args.push_back(v->jobject_value());
                    if (int_args < 8) {
                        reg_basic_types.append(v->basic_type());
                        int_args++;
                    } else {
                        stk_basic_types.append(v->basic_type());
                    }
                    break;
                default:
                    ShouldNotReachHere();
            }
        }
    } else {
        // Non-static: x1 = receiver
        YuhuValue* recv_val = xstack(stack_arg_slots - 1);
        // Explicit null check for method call receiver
        check_null(recv_val);
        call_args.push_back(recv_val->jobject_value());  // receiver in x1
        reg_basic_types.append(recv_val->basic_type());
        int_args++; // int_args increases coz receiver is in x1
        // Collect remaining Java arguments (excluding receiver)
        for (int i = stack_arg_slots - 2; i >= 0; i--) {
            YuhuValue* v = xstack(i);
            switch (v->basic_type()) {
                case T_BOOLEAN:
                case T_BYTE:
                case T_CHAR:
                case T_SHORT:
                case T_INT:
                    call_args.push_back(v->jint_value());
                    if (int_args < 8) {
                        reg_basic_types.append(v->basic_type());
                        int_args++;
                    } else {
                        stk_basic_types.append(v->basic_type());
                    }
                    break;
                case T_LONG:
                    call_args.push_back(v->jlong_value());
                    if (int_args < 8) {
                        reg_basic_types.append(v->basic_type());
                        int_args++;
                    } else {
                        stk_basic_types.append(v->basic_type());
                    }
                    // the next slot is padding slot for T_LONG2, just skip it, otherwise xstack() fails
                    i--;
                    break;
                case T_FLOAT:
                    call_args.push_back(v->jfloat_value());
                    if (fp_args < 8) {
                        reg_basic_types.append(v->basic_type());
                        fp_args++;
                    } else {
                        stk_basic_types.append(v->basic_type());
                    }
                    break;
                case T_DOUBLE:
                    call_args.push_back(v->jdouble_value());
                    if (fp_args < 8) {
                        reg_basic_types.append(v->basic_type());
                        fp_args++;
                    } else {
                        stk_basic_types.append(v->basic_type());
                    }
                    // the next slot is padding slot for T_DOUBLE2, just skip it, otherwise xstack() fails
                    i--;
                    break;
                case T_OBJECT:
                case T_ARRAY:
                    call_args.push_back(v->jobject_value());
                    if (int_args < 8) {
                        reg_basic_types.append(v->basic_type());
                        int_args++;
                    } else {
                        stk_basic_types.append(v->basic_type());
                    }
                    break;
                default:
                    ShouldNotReachHere();
            }
        }
    }

    // For invokedynamic, push the appendix (CallSite object) as an extra argument
    // if present. The appendix is stored in the constant pool's resolved references.
    // We must push it onto both the call_args (for the stub) AND the Yuhu stack
    // (so decache_for_Java_call can pop it correctly).
    if (has_appendix) {
        ciObject* appendix = iter()->get_appendix();
        assert(appendix != NULL, "appendix should not be null");
        // The appendix is an oop (CallSite), push it as an object argument
        // Use CreateInlineOop to create an LLVM value for the appendix
        llvm::Value* appendix_val = builder()->CreateInlineOop(appendix, "invokedynamic_appendix");
        // Push onto Yuhu stack so decache_for_Java_call can pop it
        push(YuhuValue::create_jobject(appendix_val, false));
        // Also add to call_args for the stub
        call_args.push_back(appendix_val);
        if (int_args < 8) {
            reg_basic_types.append(T_OBJECT);
            int_args++;
        } else {
            stk_basic_types.append(T_OBJECT);
        }
    }

  // Find the method we are calling
  address compiled_entry_address = nullptr;
  if (call_is_virtual) {
    if (is_virtual || is_forced_virtual) {
        assert(klass->is_linked(), "scan_for_traps responsibility");
        int vtable_index = call_method->resolve_vtable_index(target()->holder(), klass);
        assert(vtable_index >= 0, "should be");
        compiled_entry_address = YuhuRuntime::generate_virtual_call_stub(call_method, target(), vtable_index, &stk_basic_types);
    }
    else {
      assert(is_interface, "should be");
      if (call_method->itable_index() >= 0) {
          compiled_entry_address = YuhuRuntime::generate_interface_call_stub(call_method, target(), &stk_basic_types);
      } else {
        // Method has no itable index (e.g. Object methods re-declared in interface
        // like equals/hashCode/toString). These require dynamic resolution via
        // LinkResolver at runtime since compile-time indices are insufficient.
          compiled_entry_address = YuhuRuntime::generate_indeterminate_interface_call_stub(call_method, target(), &reg_basic_types, &stk_basic_types);
      }
    }
  } else {
    // For direct calls (including optimized virtual calls), use get_direct_callee
    // which now returns the stub address that jumps to _from_compiled_entry
      compiled_entry_address = YuhuRuntime::generate_static_call_stub(call_method, target(), &stk_basic_types);
  }

    uint64_t statepoint_id = YuhuStatepointIDGenerator::next();

  // NOW it's safe to decache (this will xpop() all arguments)
  // This creates an OopMap at the call site
  decache_for_Java_call(call_method, statepoint_id);

    // must register deopt bundle after decache_for_Java_call pops values from expression stack
    // bci here doesn't need to be re-executed
    register_deopt_bundle(statepoint_id);

  llvm::Value* call_target = LLVMValue::jlong_constant((uint64_t)compiled_entry_address);

  YuhuDebugInformationRecorder::get()->register_call_site(statepoint_id,
                                                          inline_node_or_method(),
                                                          (uint64_t) compiled_entry_address,
                                                          CallSiteType::java_call,
                                                          bci());

  // Cast from_compiled_entry to a function pointer matching the callee's signature
  // We need to construct the callee's FunctionType based on its Java signature
  std::vector<llvm::Type*> param_types;
  
  // First parameter: receiver (for non-static) or NULL (for static)
  // CRITICAL: Must match HotSpot's Java calling convention for AArch64
  // x0 = dummy/return value slot (unused for input)
  // x1 = receiver (for non-static) or NULL (for static)
  // x2+ = remaining parameters
  if (is_static || is_dynamic) {
    param_types.push_back(YuhuType::intptr_type());  // Dummy in x0 (unused)
    // invokedynamic has no receiver (like invokestatic)
    // x1, x2, ... will be filled by actual parameters (no NULL placeholder needed)
  } else {
    param_types.push_back(YuhuType::intptr_type());  // Dummy in x0 (unused)
    param_types.push_back(YuhuType::oop_addrspace1_type());     // FIXED - use same type as function definition, receiver in x1
  }
  
  // Add Java method parameters
  // for invokehandle, call_method is LambdaForm (call_method->signature())	(Object, Object, Object)Object, which has actual param count
  int param_count = is_invokehandle ? call_method->signature()->count() : sig->count();
  for (int i = 0; i < param_count; i++) {
    ciType* param_type = is_invokehandle ? call_method->signature()->type_at(i) : sig->type_at(i);
    param_types.push_back(YuhuType::to_stackType(param_type));
  }

  // For invokedynamic, add the appendix parameter (always an oop/CallSite)
  // The declared signature (sig) doesn't include the appendix, but the resolved
  // method's signature does, and we pass it as an argument.
  // For invokehandle, appendix param is already counted in signature()->count()
  if (is_dynamic && has_appendix) {
    param_types.push_back(YuhuType::oop_addrspace1_type());
  }

  // Use the actual return type of the method being called
  // This is critical: for methods returning objects (like array()), we need
  // to use oop_type (64-bit), not jint_type (32-bit)
  ciType* return_type = call_method->return_type();
  llvm::Type* llvm_return_type = YuhuType::to_stackType(return_type);

  // Create the correct function type with actual return type
  llvm::FunctionType* compiled_ftype = FunctionType::get(llvm_return_type, param_types, false);

  // NEW: Use virtual address placeholder as call target if we extracted the real address
  Value *compiled_entry_ptr;
    compiled_entry_ptr = builder()->CreateIntToPtr(call_target,
      PointerType::getUnqual(compiled_ftype),
      "compiled_entry_virtual");

  // Call the compiled entry and get the actual return value
  // Note: decache_for_Java_call() was already called above (line 1566)
  llvm::CallInst* call = builder()->CreateCall(
    compiled_ftype, compiled_entry_ptr, call_args);

  // Escape analysis (M2): an invokespecial of a confined <init> (see
  // YuhuInliner::is_confined_initializer) cannot leak its receiver, so the
  // pass may keep an allocation NoEscape across its own constructor even
  // when the constructor is NOT inlined (YuhuInlineInitializers off, or the
  // chain overruns a structural limit that only the inliner enforces).
  // call_args[1] is the receiver slot for every non-static direct call
  // (x0 dummy comes first).
  if (YuhuEscapeAnalysis && bc() == Bytecodes::_invokespecial &&
      !call_is_virtual && dest_method->is_initializer() &&
      YuhuInliner::is_confined_initializer(dest_method, 0)) {
    call->setMetadata("yuhu.init_confined",
                      MDNode::get(builder()->getContext(), SmallVector<llvm::Metadata *, 0>()));
  }

    llvm::LLVMContext &Ctx = builder()->getContext();
    llvm::AttrBuilder AB(Ctx);
    AB.addAttribute("statepoint-id", std::to_string(statepoint_id));
    llvm::AttributeList Attrs = llvm::AttributeList::get(Ctx, llvm::AttributeList::FunctionIndex, AB);
    call->setAttributes(Attrs);

    Value* call_result = call;

  // Pre-call interpreter frame: if handler dispatch deopts for an unloaded
  // catch klass, the re-executed invoke needs its operands, not the result.
  YuhuState *throw_state = current_state()->copy();

  cache_after_Java_call(call_method, call_result);  // ← Pass call_result here!

  // Check for pending exceptions
  check_pending_exception(EX_CHECK_FULL, throw_state);

  // Mark that a safepoint check has occurred
  current_state()->set_has_safepointed(true);
}

bool YuhuTopLevelBlock::static_subtype_check(ciKlass* check_klass,
                                              ciKlass* object_klass) {
  // If the class we're checking against is java.lang.Object
  // then this is a no brainer.  Apparently this can happen
  // in reflective code...
  if (check_klass == java_lang_Object_klass())
    return true;

  // Perform a subtype check.  NB in opto's code for this
  // (GraphKit::static_subtype_check) it says that static
  // interface types cannot be trusted, and if opto can't
  // trust them then I assume we can't either.
  if (object_klass->is_loaded() && !object_klass->is_interface()) {
    if (object_klass == check_klass)
      return true;

    if (check_klass->is_loaded() && object_klass->is_subtype_of(check_klass))
      return true;
  }

  return false;
}

void YuhuTopLevelBlock::do_instance_check() {
  // Get the class we're checking against
  bool will_link;
  ciKlass *check_klass = iter()->get_klass(will_link);

  // Get the class of the object we're checking
  ciKlass *object_klass = xstack(0)->type()->as_klass();

  // Can we optimize this check away?
  if (static_subtype_check(check_klass, object_klass)) {
    if (bc() == Bytecodes::_instanceof) {
      pop();
      push(YuhuValue::jint_constant(1));
    }
    return;
  }

  // Need to check this one at runtime
  if (will_link)
    do_full_instance_check(check_klass);
  else
    do_trapping_instance_check(check_klass);
}

bool YuhuTopLevelBlock::maybe_do_instanceof_if() {
  // Get the class we're checking against
  bool will_link;
  ciKlass *check_klass = iter()->get_klass(will_link);

  // If the class is unloaded then the instanceof
  // cannot possibly succeed.
  if (!will_link)
    return false;

  // Keep a copy of the object we're checking
  YuhuValue *old_object = xstack(0);

  // Get the class of the object we're checking
  ciKlass *object_klass = old_object->type()->as_klass();

  // If the instanceof can be optimized away at compile time
  // then any subsequent checkcasts will be too so we handle
  // it normally.
  if (static_subtype_check(check_klass, object_klass))
    return false;

  // Fused `instanceof; if*` never-null propagation: when the same profile
  // gate the checkcast path uses (`YuhuProfileNullCast` + tier 6 + mature
  // MDO + BitData slice with null_seen never fired) succeeds here, pre-mark
  // `old_object` so `new_object` (constructed a few lines below) inherits
  // `zero_checked=true`.  `new_state->replace_all(old_object, new_object)`
  // then swaps the true-branch's uses of the local / stack slot to the
  // hinted copy, and the existing yuhuBlock.hpp:187 gate elides downstream
  // check_null on getfield/invokevirtual/array-access in that branch.  This
  // is the win that makes extending the consumer past checkcast worth the
  // extra branch elimination: standalone instanceof only pushes an int
  // result, so its nullness would not flow anywhere.
  //
  // The same gate is checked inside do_full_instance_check just below so
  // the null successor is redirected to a Reason_null_check uncommon trap;
  // the helper is a pure read of the caller MDO and is cheap to call twice.
  if (speculate_never_null_at_cast()) {
    old_object->set_zero_checked(true);
  }

  // Perform the instance check
  do_full_instance_check(check_klass);
  Value *result = pop()->jint_value();

  // Create the casted object
  YuhuValue *new_object = YuhuValue::create_generic(
    check_klass, old_object->jobject_value(), old_object->zero_checked());

  // Create two copies of the current state, one with the
  // original object and one with all instances of the
  // original object replaced with the new, casted object.
  YuhuState *new_state = current_state();
  YuhuState *old_state = new_state->copy();
  new_state->replace_all(old_object, new_object);

  // Perform the check-and-branch
  switch (iter()->next_bc()) {
  case Bytecodes::_ifeq:
    // branch if not an instance
    do_if_helper(
      ICmpInst::ICMP_EQ,
      LLVMValue::jint_constant(0), result,
      old_state, new_state);
    break;

  case Bytecodes::_ifne:
    // branch if an instance
    do_if_helper(
      ICmpInst::ICMP_NE,
      LLVMValue::jint_constant(0), result,
      new_state, old_state);
    break;

  default:
    ShouldNotReachHere();
  }

  return true;
}

void YuhuTopLevelBlock::do_full_instance_check(ciKlass* klass) {
  BasicBlock *not_null      = function()->CreateBlock("not_null");
  BasicBlock *subtype_check = function()->CreateBlock("subtype_check");
  BasicBlock *is_instance   = function()->CreateBlock("is_instance");
  BasicBlock *not_instance  = function()->CreateBlock("not_instance");
  BasicBlock *merge1        = function()->CreateBlock("merge1");
  BasicBlock *merge2        = function()->CreateBlock("merge2");

  enum InstanceCheckStates {
    IC_IS_NULL,
    IC_IS_INSTANCE,
    IC_NOT_INSTANCE,
  };

  // Pop the object off the stack
  Value *object = pop()->jobject_value();

  // Null objects aren't instances of anything.  When YuhuProfileNullCast is
  // active at tier 6 and the caller MDO's BitData null_seen flag has never
  // fired at this checkcast bci, redirect the null successor to an uncommon-
  // trap block instead of the IC_IS_NULL merge path; the interpreter
  // re-executes the bytecode and per JVMS a null operand to checkcast is a
  // NO-OP, so the trap is always recoverable.  The success push downstream
  // then marks the cast value zero_checked=true so the existing
  // yuhuBlock.hpp:187 gate lets getfield/invokevirtual/array-access/athrow
  // on the same SSA elide their own check_null sites.
  const bool speculate_nonnull =
      (bc() == Bytecodes::_checkcast || bc() == Bytecodes::_instanceof)
      && speculate_never_null_at_cast();
  BasicBlock *null_successor = merge2;
  if (speculate_nonnull) {
    null_successor = function()->CreateBlock("checkcast_null_deopt");
  }
  builder()->CreateCondBr(
    builder()->CreateICmpEQ(object, LLVMValue::null()),
    null_successor, not_null);
  BasicBlock *null_block = builder()->GetInsertBlock();

  if (speculate_nonnull) {
    // Emit the uncommon-trap body.  do_trap() terminates the block, so the
    // compiler-side state used for the non-null continuation must be snap-
    // shot first.  The object is put back on the JVM stack before the trap
    // so register_deopt_bundle captures the pre-bytecode frame shape.
    YuhuState *post_pop_state = current_state()->copy();
    builder()->SetInsertPoint(null_successor);
    push(YuhuValue::create_generic(klass, object, /*zero_checked*/ false));
    do_trap(Deoptimization::make_trap_request(
        Deoptimization::Reason_null_check,
        Deoptimization::Action_reinterpret));
    set_current_state(post_pop_state);
  }

  // Get the class we're checking against
  builder()->SetInsertPoint(not_null);
  Value *check_klass = builder()->CreateInlineMetadata(klass, YuhuType::klass_type());

  // Get the class of the object being tested
  Value *object_klass = builder()->load_klass_from_object(object);

  // Perform the check
  builder()->CreateCondBr(
    builder()->CreateICmpEQ(check_klass, object_klass),
    is_instance, subtype_check);

  builder()->SetInsertPoint(subtype_check);

    // Manual call site registration (can't use call_vm from here)
    uint64_t statepoint_id = YuhuStatepointIDGenerator::next();

    // Extract actual helper address
    uint64_t helper_address = 0;

  Value* callee = builder()->is_subtype_of();

    if (auto* CastInst = llvm::dyn_cast<llvm::ConstantExpr>(callee)) {
        if (CastInst->getOpcode() == llvm::Instruction::IntToPtr) {
            if (auto* IntConst = llvm::dyn_cast<llvm::ConstantInt>(CastInst->getOperand(0))) {
                helper_address = IntConst->getZExtValue();
            }
        }
    }

    assert(helper_address != 0, "helper_address should have a value");

    YuhuDebugInformationRecorder::get()->register_call_site(
            statepoint_id, inline_node_or_method(), helper_address,
            CallSiteType::leaf_call, bci());

  llvm::FunctionType* func_type = YuhuBuilder::make_ftype("KK", "c");
  std::vector<Value*> args;
  args.push_back(check_klass);
  args.push_back(object_klass);

  llvm::CallInst* call = builder()->CreateCall(func_type, callee, args);

    llvm::LLVMContext &Ctx = builder()->getContext();
    llvm::AttrBuilder AB(Ctx);
    AB.addAttribute("statepoint-id", std::to_string(statepoint_id));
    llvm::AttributeList Attrs = llvm::AttributeList::get(Ctx, llvm::AttributeList::FunctionIndex, AB);
    call->setAttributes(Attrs);

  builder()->CreateCondBr(
    builder()->CreateICmpNE(
      call,
      LLVMValue::jbyte_constant(0)),
    is_instance, not_instance);

  builder()->SetInsertPoint(is_instance);
  builder()->CreateBr(merge1);

  builder()->SetInsertPoint(not_instance);
  builder()->CreateBr(merge1);

  // First merge
  builder()->SetInsertPoint(merge1);
  PHINode *nonnull_result = builder()->CreatePHI(
    YuhuType::jint_type(), 0, "nonnull_result");
  nonnull_result->addIncoming(
    LLVMValue::jint_constant(IC_IS_INSTANCE), is_instance);
  nonnull_result->addIncoming(
    LLVMValue::jint_constant(IC_NOT_INSTANCE), not_instance);
  BasicBlock *nonnull_block = builder()->GetInsertBlock();
  builder()->CreateBr(merge2);

  // Second merge
  builder()->SetInsertPoint(merge2);
  PHINode *result = builder()->CreatePHI(
    YuhuType::jint_type(), 0, "result");
  // Under never-null speculation the null successor deopts and never
  // flows into merge2, so merge2 has exactly one predecessor and the
  // phi drops the IC_IS_NULL incoming; SimplifyCFG collapses the trivial
  // phi during tier-6 codegen.
  if (!speculate_nonnull) {
    result->addIncoming(LLVMValue::jint_constant(IC_IS_NULL), null_block);
  }
  result->addIncoming(nonnull_result, nonnull_block);

  // Handle the result
  if (bc() == Bytecodes::_checkcast) {
    BasicBlock *failure = function()->CreateBlock("failure");
    BasicBlock *success = function()->CreateBlock("success");

    builder()->CreateCondBr(
      builder()->CreateICmpNE(
        result, LLVMValue::jint_constant(IC_NOT_INSTANCE)),
      success, failure);

    builder()->SetInsertPoint(failure);
    YuhuState *saved_state = current_state()->copy();

    call_vm(
      builder()->throw_ClassCastException(),
      builder()->CreateIntToPtr(
        LLVMValue::intptr_constant((intptr_t) __FILE__),
        PointerType::getUnqual(YuhuType::jbyte_type())),
      LLVMValue::jint_constant(__LINE__),
      EX_CHECK_NONE);

    Value *pending_exception = get_pending_exception();
    clear_pending_exception();
    handle_exception(pending_exception, EX_CHECK_FULL, saved_state);

    set_current_state(saved_state);
    builder()->SetInsertPoint(success);
    push(YuhuValue::create_generic(klass, object,
                                   /*zero_checked*/ speculate_nonnull));
  }
  else {
    push(
      YuhuValue::create_jint(
        builder()->CreateIntCast(
          builder()->CreateICmpEQ(
            result, LLVMValue::jint_constant(IC_IS_INSTANCE)),
          YuhuType::jint_type(), false), false));
  }
}

void YuhuTopLevelBlock::do_trapping_instance_check(ciKlass* klass) {
  BasicBlock *not_null = function()->CreateBlock("not_null");
  BasicBlock *is_null  = function()->CreateBlock("null");

  // Leave the object on the stack so it's there if we trap
  builder()->CreateCondBr(
    builder()->CreateICmpEQ(xstack(0)->jobject_value(), LLVMValue::null()),
    is_null, not_null);
  YuhuState *saved_state = current_state()->copy();

  // If it's not null then we need to trap
  builder()->SetInsertPoint(not_null);
  set_current_state(saved_state->copy());
  do_trap(
    Deoptimization::make_trap_request(
      Deoptimization::Reason_unloaded,
      Deoptimization::Action_reinterpret));

  // If it's null then we're ok
  builder()->SetInsertPoint(is_null);
  set_current_state(saved_state);
  if (bc() == Bytecodes::_checkcast) {
    push(YuhuValue::create_generic(klass, pop()->jobject_value(), false));
  }
  else {
    pop();
    push(YuhuValue::jint_constant(0));
  }
}

void YuhuTopLevelBlock::do_new() {
  bool will_link;
  ciInstanceKlass* klass = iter()->get_klass(will_link)->as_instance_klass();
  assert(will_link, "typeflow responsibility");

  // M4.2 (scenario 11): a unique id for THIS allocation, mirrored into every
  // escape-analysis tag this `new` emits (`!yuhu.alloc_fastpath` on the TLAB
  // bump, the shared-Eden CAS and the zero-init memset, `!yuhu.alloc_slowpath`
  // on the runtime call, and a third operand on the anchor's `!yuhu.new`).
  // A method may hold several allocations while scalarReplace runs once per
  // candidate; without an id the two tag-driven erasure passes cannot tell
  // their own allocation's heap side effects from a sibling's, so scalarizing
  // one `new` also stripped the bump/CAS/runtime call of a NON-scalarized
  // sibling, whose anchor then loaded null out of thread->vm_result and the
  // first putfield on it took an implicit-null SIGSEGV.
  static volatile jint alloc_id_seq = 0;
  const jint alloc_id = YuhuEscapeAnalysis ? Atomic::add(1, &alloc_id_seq) : 0;
  // llvm::-qualified: HotSpot declares its own global ::Metadata (codeBlob.hpp).
  llvm::MDNode *alloc_tag = NULL;
  if (YuhuEscapeAnalysis) {
    SmallVector<llvm::Metadata *, 1> id_ops;
    id_ops.push_back(llvm::ConstantAsMetadata::get(llvm::ConstantInt::getSigned(
      llvm::Type::getInt32Ty(builder()->getContext()), alloc_id)));
    alloc_tag = llvm::MDNode::get(builder()->getContext(), id_ops);
  }

  BasicBlock *got_tlab            = NULL;
  BasicBlock *heap_alloc          = NULL;
  BasicBlock *retry               = NULL;
  BasicBlock *got_heap            = NULL;
  BasicBlock *initialize          = NULL;
  BasicBlock *got_fast            = NULL;
  BasicBlock *slow_alloc_and_init = NULL;
  BasicBlock *got_slow            = NULL;
  BasicBlock *push_object         = NULL;

  YuhuState *fast_state = NULL;

  Value *tlab_object = NULL;
  Value *heap_object = NULL;
  Value *fast_object = NULL;
  Value *slow_object = NULL;
  Value *object      = NULL;

  // Only a heap that exports its shared bump pointer may be CASed inline.
  // C1 (C1_MacroAssembler::try_allocate) answers this by choosing between
  // tlab_allocate and eden_allocate, and MacroAssembler::eden_allocate starts
  // with "if (CMSIncrementalMode || !supports_inline_contig_alloc())
  // b(slow_case)"; the template table caches the same expression as
  // allow_shared_alloc.  CollectedHeap::top_addr()/end_addr() guarantee false
  // on a heap that says "no" -- G1, and ParallelScavengeHeap under UseNUMA,
  // which instead hands back the sentinel (HeapWord**)-1 -- so without this
  // gate a tier-6 compile of any method containing "new" aborts the compiler
  // thread on those heaps.  Same expression as YuhuTemplateTable's.
  const bool allow_shared_alloc =
    Universe::heap()->supports_inline_contig_alloc() && !CMSIncrementalMode;

  // The fast path
  //
  // A heap with no shared bump pointer still gets the thread-local TLAB bump
  // below, so G1 keeps an inline fast path and only an exhausted TLAB goes to
  // the runtime (YuhuRuntime::new_instance refills the TLAB, exactly like the
  // C1 stub and OptoRuntime::new_instance_C).  With no TLAB and no shared
  // allocation there is nothing to inline, and this method takes the slow path
  // for the object, the same exit as a klass whose layout_helper needs it.
  if (!Klass::layout_helper_needs_slow_path(klass->layout_helper()) &&
      (UseTLAB || allow_shared_alloc)) {
    if (UseTLAB) {
      got_tlab          = function()->CreateBlock("got_tlab");
      if (allow_shared_alloc) {
        heap_alloc      = function()->CreateBlock("heap_alloc");
      }
    }
    if (allow_shared_alloc) {
      retry             = function()->CreateBlock("retry");
      got_heap          = function()->CreateBlock("got_heap");
    }
    initialize          = function()->CreateBlock("initialize");
    slow_alloc_and_init = function()->CreateBlock("slow_alloc_and_init");
    push_object         = function()->CreateBlock("push_object");

    size_t size_in_bytes = klass->size_helper() << LogHeapWordSize;

    // Thread local allocation
    if (UseTLAB) {
      Value *top_addr = builder()->CreateAddressOfStructEntry(
        thread(), Thread::tlab_top_offset(),
        PointerType::getUnqual(YuhuType::intptr_type()),
        "top_addr");

      Value *end = builder()->CreateValueOfStructEntry(
        thread(), Thread::tlab_end_offset(),
        YuhuType::intptr_type(),
        "end");

      Value *old_top = builder()->CreateLoad(YuhuType::intptr_type(), top_addr, "old_top");
      Value *new_top = builder()->CreateAdd(
        old_top, LLVMValue::intptr_constant(size_in_bytes));

      builder()->CreateCondBr(
        builder()->CreateICmpULE(new_top, end),
        got_tlab, allow_shared_alloc ? heap_alloc : slow_alloc_and_init);

      builder()->SetInsertPoint(got_tlab);
      tlab_object = builder()->CreateIntToPtr(
        old_top, YuhuType::oop_addrspace1_type(), "tlab_object"); // FIXED - tlab object is still in Eden, part of heap, should GC

      // M3: tag the TLAB bump store so YuhuEscapeAnalysisPass can erase it
      // during scalar replacement.  A plain RAUW of %fast_object does not
      // reach this store (its operands are raw i64s and a thread-field
      // address), and ADCE cannot drop it either because it is a memory
      // write to a location outside the alloc's own address range.  If it
      // survives, Eden's top is advanced past 24 (or Size) zero bytes that
      // the klass-store redirection leaves without a header, and the next
      // Universe::verify trips Klass::decode_klass_not_null(0).
      llvm::StoreInst *TlabBump = builder()->CreateStore(new_top, top_addr);
      if (YuhuEscapeAnalysis)
        TlabBump->setMetadata("yuhu.alloc_fastpath", alloc_tag);
      builder()->CreateBr(initialize);

      if (allow_shared_alloc) {
        builder()->SetInsertPoint(heap_alloc);
      }
    }

    // Heap allocation.  Emitted only when the heap exports its bump pointer;
    // this mirrors MacroAssembler::eden_allocate, whose guard this replaces,
    // and unlike that helper the unsupported case never even reaches here.
    if (allow_shared_alloc) {
      Value *top_addr = builder()->CreateIntToPtr(
          LLVMValue::intptr_constant((intptr_t) Universe::heap()->top_addr()),
        PointerType::getUnqual(YuhuType::intptr_type()),
        "top_addr");

      Value *end = builder()->CreateLoad(
        YuhuType::intptr_type(),  // Explicitly pass type for LLVM 20+
        builder()->CreateIntToPtr(
          LLVMValue::intptr_constant((intptr_t) Universe::heap()->end_addr()),
          PointerType::getUnqual(YuhuType::intptr_type())),
        "end");

      builder()->CreateBr(retry);
      builder()->SetInsertPoint(retry);

      Value *old_top = builder()->CreateLoad(YuhuType::intptr_type(), top_addr, "top");
      Value *new_top = builder()->CreateAdd(
        old_top, LLVMValue::intptr_constant(size_in_bytes));

      builder()->CreateCondBr(
        builder()->CreateICmpULE(new_top, end),
        got_heap, slow_alloc_and_init);

      builder()->SetInsertPoint(got_heap);
      heap_object = builder()->CreateIntToPtr(
        old_top, YuhuType::oop_addrspace1_type(), "heap_object"); // FIXED - object is allocated in heap

      // LLVM 20+ requires alignment and success/failure ordering for CreateAtomicCmpXchg
#if LLVM_VERSION_MAJOR >= 20
      Value *check = builder()->CreateAtomicCmpXchg(
        top_addr, old_top, new_top,
        llvm::MaybeAlign(HeapWordSize),  // Alignment
        llvm::AtomicOrdering::SequentiallyConsistent,  // Success ordering
        llvm::AtomicOrdering::SequentiallyConsistent);  // Failure ordering
#else
      Value *check = builder()->CreateAtomicCmpXchg(top_addr, old_top, new_top, llvm::AtomicOrdering::SequentiallyConsistent);
#endif
      // Extract the success flag from the result (second element of the struct)
      Value *success = builder()->CreateExtractValue(check, 1, "success");
      // M3: tag the shared-Eden CAS with the same alloc_fastpath marker used
      // by the TLAB bump; scalarReplace RAUWs it with {0, true} so the CAS
      // is skipped without leaving a dangling extractvalue.
      if (YuhuEscapeAnalysis)
        llvm::cast<llvm::Instruction>(check)->setMetadata("yuhu.alloc_fastpath", alloc_tag);
      builder()->CreateCondBr(success, initialize, retry);
    } // allow_shared_alloc

    // Initialize the object
    builder()->SetInsertPoint(initialize);
    if (tlab_object && heap_object) {
      // Both fast paths exist: TLAB bump plus a shared-Eden CAS.
      PHINode *phi = builder()->CreatePHI(
        YuhuType::oop_addrspace1_type(), 0, "fast_object"); // FIXED - phi node should use oop_addrspace1_type as used in slow path and fast path
      phi->addIncoming(tlab_object, got_tlab);
      phi->addIncoming(heap_object, got_heap);
      fast_object = phi;
    }
    else {
      // Only one of them was emitted: the TLAB bump under a heap such as G1
      // that has no inlineable shared allocation, or the shared CAS alone when
      // -XX:-UseTLAB.
      fast_object = tlab_object ? tlab_object : heap_object;
    }

      // Convert oop (ptr addrspace(1)) → intptr_t → ptr (address space 0)
      Value* fast_object_int = builder()->CreatePtrToInt(fast_object, YuhuType::intptr_type());
      Value* memset_ptr = builder()->CreateIntToPtr(fast_object_int, PointerType::getUnqual(YuhuType::jbyte_type()));

    // M3: tag the heap-body memset.  InstCombine folds
    // `inttoptr(phi(i64))` before scalarReplace runs, so the memset target
    // is not Alloca-derived by the time step 3 completes; the tag is the
    // only handle the transform has to erase it (leaving the zeros in
    // place would still corrupt Eden after the bump survives).
    llvm::CallInst *ZeroInit = builder()->CreateMemset(memset_ptr,
      LLVMValue::jbyte_constant(0),
      LLVMValue::jint_constant(size_in_bytes),
      LLVMValue::jint_constant(HeapWordSize));
    if (YuhuEscapeAnalysis)
      ZeroInit->setMetadata("yuhu.alloc_fastpath", alloc_tag);

    Value *mark_addr = builder()->CreateAddressOfStructEntry(
      fast_object, in_ByteSize(oopDesc::mark_offset_in_bytes()),
      PointerType::getUnqual(YuhuType::intptr_type()),
      "mark_addr");

    // Set the mark
    intptr_t mark;
    if (UseBiasedLocking) {
      mark = (intptr_t) markOopDesc::biased_locking_prototype();
    }
    else {
      mark = (intptr_t) markOopDesc::prototype();
    }
    builder()->CreateStore(LLVMValue::intptr_constant(mark), mark_addr);

    // Set the class
    Value *rtklass = builder()->CreateInlineMetadata(klass, YuhuType::klass_type());
    builder()->store_klass_to_object(fast_object, rtklass);
    got_fast = builder()->GetInsertBlock();

    builder()->CreateBr(push_object);
    builder()->SetInsertPoint(slow_alloc_and_init);
    fast_state = current_state()->copy();
  }

  // The slow path
  // Option A: pass resolved Klass* directly (the same constant used by the
  // fast path above on line ~1964), instead of the cp index.
  llvm::CallInst* slow_alloc_call = call_vm(
    builder()->new_instance(),
    builder()->CreateInlineMetadata(klass, YuhuType::klass_type()),
    EX_CHECK_FULL);
  slow_object = get_vm_result();
  got_slow = builder()->GetInsertBlock();

  // M3: tag the slow-path allocation call so YuhuEscapeAnalysisPass can
  // identify and erase it during scalar replacement (ADCE cannot remove a
  // side-effectful call without an explicit hint).  Emitted only when the
  // escape-analysis feature is on, preserving byte-identical IR off-path.
  if (YuhuEscapeAnalysis)
    slow_alloc_call->setMetadata("yuhu.alloc_slowpath", alloc_tag);

  // Push the object
  if (push_object) {
    builder()->CreateBr(push_object);
    builder()->SetInsertPoint(push_object);
  }
  if (fast_object) {
    PHINode *phi = builder()->CreatePHI(YuhuType::oop_addrspace1_type(), 0, "object"); // FIXED - phi node should use oop_addrspace1_type as used in slow path and fast path
    phi->addIncoming(fast_object, got_fast);
    phi->addIncoming(slow_object, got_slow);
    object = phi;
    current_state()->merge(fast_state, got_fast, got_slow);
  }
  else {
    object = slow_object;
  }

  // Escape analysis (M1): tag the freshly allocated object with its size so
  // YuhuEscapeAnalysisPass, running in runGCPasses before RS4GC, has a
  // reliable allocation anchor instead of pattern-matching the TLAB/Eden
  // inttoptr + phi shape.  Emitted only when the feature is on, so a
  // YuhuEscapeAnalysis-off compile produces byte-identical IR.
  if (YuhuEscapeAnalysis) {
    size_t alloc_size = klass->size_helper() << LogHeapWordSize;
    // M4.2: klass mirror pool index encoded as the second operand of the
    // `!yuhu.new` MDNode.  Pool entries are owned by the per-compile
    // YuhuDebugInformationRecorder.
      jobject mirror = klass->java_mirror()->constant_encoding();
      int pool_idx = YuhuDebugInformationRecorder::get()->register_klass_mirror(mirror);
    SmallVector<llvm::Metadata *, 3> size_ops;
    size_ops.push_back(llvm::ConstantAsMetadata::get(llvm::ConstantInt::get(
      llvm::Type::getInt64Ty(builder()->getContext()), alloc_size)));
    size_ops.push_back(llvm::ConstantAsMetadata::get(llvm::ConstantInt::getSigned(
      llvm::Type::getInt32Ty(builder()->getContext()), pool_idx)));
    // Third operand: the allocation id shared with the alloc_fastpath /
    // alloc_slowpath tags, so scalarReplace erases only this allocation's
    // heap side effects.  Older single/two-operand shapes stay readable by
    // the EA fallback (no id => erase every tagged instruction, the M3
    // behavior that was correct while each candidate was the only one).
    size_ops.push_back(llvm::ConstantAsMetadata::get(llvm::ConstantInt::getSigned(
      llvm::Type::getInt32Ty(builder()->getContext()), alloc_id)));
    // setMetadata(StringRef, ...) is public on llvm::Instruction, protected on
    // llvm::Value; the anchor (fast/slow phi or the new_instance result) is
    // always an instruction.
    if (llvm::Instruction *anchor = dyn_cast<llvm::Instruction>(object))
      anchor->setMetadata("yuhu.new", MDNode::get(builder()->getContext(), size_ops));
  }

  push(YuhuValue::create_jobject(object, true));
}

void YuhuTopLevelBlock::do_newarray() {
  BasicType type = (BasicType) iter()->get_index();

  call_vm(
    builder()->newarray(),
    LLVMValue::jint_constant(type),
    pop()->jint_value(),
    EX_CHECK_FULL);

  ciArrayKlass *array_klass = ciArrayKlass::make(ciType::make(type));
  push(YuhuValue::create_generic(array_klass, get_vm_result(), true));
}

void YuhuTopLevelBlock::do_anewarray() {
  bool will_link;
  ciKlass *klass = iter()->get_klass(will_link);
  assert(will_link, "typeflow responsibility");

  ciObjArrayKlass *array_klass = ciObjArrayKlass::make(klass);
  if (!array_klass->is_loaded()) {
    Unimplemented();
  }

  // Option A: pass the resolved element Klass* directly.
  call_vm(
    builder()->anewarray(),
    builder()->CreateInlineMetadata(klass, YuhuType::klass_type()),
    pop()->jint_value(),
    EX_CHECK_FULL);

  push(YuhuValue::create_generic(array_klass, get_vm_result(), true));
}

void YuhuTopLevelBlock::do_multianewarray() {
  bool will_link;
  ciArrayKlass *array_klass = iter()->get_klass(will_link)->as_array_klass();
  assert(will_link, "typeflow responsibility");

  // The dimensions are stack values, so we use their slots for the
  // dimensions array.  Note that we are storing them in the reverse
  // of normal stack order.
  int ndims = iter()->get_dimensions();

  Value *dimensions = stack()->slot_addr(
    stack()->stack_slots_offset() + max_stack() - xstack_depth(),
    llvm::ArrayType::get(YuhuType::jint_type(), ndims),  // Use llvm::ArrayType to avoid conflict
    "dimensions");

  for (int i = 0; i < ndims; i++) {
    builder()->CreateStore(
      xstack(ndims - 1 - i)->jint_value(),
      builder()->CreateStructGEP(llvm::ArrayType::get(YuhuType::jint_type(), ndims), dimensions, i));
  }

  // Option A: pass the resolved array Klass* directly.
  call_vm(
    builder()->multianewarray(),
    builder()->CreateInlineMetadata(array_klass, YuhuType::klass_type()),
    LLVMValue::jint_constant(ndims),
    builder()->CreateStructGEP(llvm::ArrayType::get(YuhuType::jint_type(), ndims), dimensions, 0),
    EX_CHECK_FULL);

  // Now we can pop the dimensions off the stack
  for (int i = 0; i < ndims; i++)
    pop();

  push(YuhuValue::create_generic(array_klass, get_vm_result(), true));
}

void YuhuTopLevelBlock::acquire_method_lock() {
  Value *lockee;
  if (target()->is_static()) {
    lockee = builder()->CreateInlineOop(target()->holder()->java_mirror());
  }
  else
    lockee = local(0)->jobject_value();

  iter()->force_bci(start()); // for the decache in acquire_lock
  acquire_lock(lockee, EX_CHECK_NO_CATCH);
}

void YuhuTopLevelBlock::do_monitorenter() {
  YuhuValue *lockee = pop();
  check_null(lockee);
  acquire_lock(lockee->jobject_value(), EX_CHECK_FULL);
}

void YuhuTopLevelBlock::do_monitorexit() {
  pop(); // don't need this (monitors are block structured)
  release_lock(EX_CHECK_NO_CATCH);
}

// Correctness-first implementation: always drop into the runtime for both
// monitorenter and monitorexit. The runtime's ObjectSynchronizer::fast_enter
// and ObjectSynchronizer::fast_exit already implement the inline biased-lock
// check, thin-lock CAS, recursive-owner detection (including HotSpot's
// monitor_chunks walk) and inflation. Duplicating a narrower version of that
// fast path in Yuhu's IR caused semantic divergence with HotSpot (e.g.,
// Yuhu's inline is_lock_owned check only tested the raw stack range, while
// JavaThread::is_lock_owned additionally walks monitor_chunks) and produced
// "must not re-lock the same lock" assertion failures under class loading.
// Performance can be recovered later with a correct inline fast path.
void YuhuTopLevelBlock::acquire_lock(Value *lockee, int exception_action) {
  int monitor = num_monitors();
  Value *monitor_addr        = stack()->monitor_addr(monitor);
  Value *monitor_object_addr = stack()->monitor_object_addr(monitor);

  // Lock elision Phase C.3a: mint a unique id for THIS lock region (one monitorenter
  // plus its matching monitorexit(s)).  A method may lock several distinct objects --
  // two independent `synchronized` blocks being the common shape -- and the frame
  // reuses one BasicObjectLock slot per live monitor depth, so the slot index cannot
  // tell a second lockee's calls apart from this one's (nor two sequential locks on the
  // SAME object apart).  Escape analysis needs a per-region key to attribute each
  // stub-call pair and slot store to the right anchor without the old whole-function
  // "every monitor slot must store this one object" veto.  Same module-wide counter
  // discipline as do_new's alloc_id / next_barrier_region_id: AlwaysInliner merges
  // inlinee blocks into the caller, so a per-block counter would hand two regions the
  // same id.  The id is stamped on the monitor-slot store AND the monitorenter call at
  // this one emit site (so enter<->object is bound for free) and recorded for this
  // monitor depth in the YuhuState, so every matching monitorexit -- the normal one and
  // the exceptional one emitted in the same-block-reuse handler -- re-reads the SAME id
  // from the depth and stamps it back, tying all of a region's calls to its enter inside
  // elideLocksForAnchor.
  static volatile jint lock_region_seq = 0;
  const jint lock_rid = YuhuEscapeAnalysis ? Atomic::add(1, &lock_region_seq) : 0;
  // llvm::-qualified: HotSpot declares its own global ::Metadata (codeBlob.hpp).
  llvm::MDNode *lock_tag = NULL;
  if (YuhuEscapeAnalysis) {
    // Lock elision Phase C.3b Tier 2: the tag is `!{i32 rid, i32 depth}`.  Operand 0 is
    // the region id (unchanged, C.3a); operand 1 is THIS monitor's depth in the frame's
    // monitor stack -- `monitor == num_monitors()` before the ++ below, i.e. 0 for the
    // outermost synchronized block, 1 for one nested directly inside it.  This is the
    // same index as the BasicObjectLock slot just used, but it is NOT the slot (Yuhu
    // reuses a slot for sequential blocks): it is the logical nesting depth a deopt
    // bundle's num_monitors counts, so escape analysis can attribute each eliminated
    // monitor to the right owner position (record_scalar_lock_owner_at_depth) instead of
    // reconstructing the stack from the CFG.
    SmallVector<llvm::Metadata *, 2> rid_ops;
    rid_ops.push_back(llvm::ConstantAsMetadata::get(llvm::ConstantInt::getSigned(
      llvm::Type::getInt32Ty(builder()->getContext()), lock_rid)));
    rid_ops.push_back(llvm::ConstantAsMetadata::get(llvm::ConstantInt::getSigned(
      llvm::Type::getInt32Ty(builder()->getContext()), monitor)));
    lock_tag = llvm::MDNode::get(builder()->getContext(), rid_ops);
  }

  // Store the object into the BasicObjectLock slot so the runtime's
  // YuhuRuntime::monitorenter can read it back via lock->obj().
  //
  // Tag the store for YuhuEscapeAnalysisPass.  This is a frame-slot write whose
  // readers live outside the IR: the runtime stub dereferences lock->obj(), and
  // the debug recorder describes the same location as a monitor oop for both the
  // OopMap (monitor_object_offset_in_bytes -> oopmap->set_oop) and the scope's
  // BasicObjectLock value.  Nothing can forward or nullify it, so the pass must be
  // able to name the channel instead of lumping it in with unknown spills: it
  // records the slot, lets its runtime-call post-pass grade the candidate
  // (ArgEscape -- the stub may observe the oop but cannot publish it), and refuses
  // outright in scalarReplace's tripwire assert if a locked object ever reached the
  // nullification step.  Its `!{i32 rid}` operand names the lock region (see above),
  // which is how classifyAllocation records which regions belong to this anchor.
  llvm::StoreInst* mon_store = builder()->CreateStore(lockee, monitor_object_addr);
  mon_store->setMetadata("yuhu.monitor.slot", lock_tag != NULL
                         ? lock_tag
                         : MDNode::get(builder()->getContext(), SmallVector<llvm::Metadata *, 0>()));
  set_num_monitors(monitor + 1);
  // Phase C.3a: remember this region's id for its depth on the per-compile frame
  // (YuhuStack), parallel to the physical BasicObjectLock slot, so the matching
  // release_lock -- possibly emitted in a different, exception-handler or post-branch
  // block over the same slot -- can stamp the same id onto the monitorexit.  A later
  // sequential synchronized block reusing this depth overwrites it, exactly like the
  // lockee stored in the slot itself.
  stack()->set_monitor_rid(monitor, lock_rid);

  // Always go through the runtime stub; no inline fast path here.
  //
  // Lock elision Phase A: tag the monitorenter stub so YuhuEscapeAnalysisPass
  // can tell this frame-slot-reaching runtime call apart from a generic
  // deopt/publish helper.  The pass grades the lock channel on its own (it
  // observes the oop but cannot publish it), so a lock-only demotion no longer
  // has to force ArgEscape.  Phase C.3a: the tag now carries the same region id as
  // the slot store above, so the elision pass can select this object's own lock
  // calls even when a second object is locked elsewhere in the method.
  llvm::CallInst* mon_enter = call_vm(
    builder()->monitorenter(), monitor_addr,
    exception_action | EAM_MONITOR_FUDGE);
  mon_enter->setMetadata("yuhu.lock_enter", lock_tag != NULL
                         ? lock_tag
                         : MDNode::get(builder()->getContext(), SmallVector<llvm::Metadata *, 0>()));
}

void YuhuTopLevelBlock::release_lock(int exception_action) {
  int monitor = num_monitors() - 1;
  Value *monitor_addr = stack()->monitor_addr(monitor);

  // Always go through the runtime stub. ObjectSynchronizer::fast_exit
  // handles the biased-lock case, the displaced-header==0 recursive case,
  // the thin-lock CAS, and inflation internally.
  // The object slot is now dead -- decrement before the call so the
  // exception action's monitor-fudge bookkeeping stays consistent.
  set_num_monitors(monitor);
  // Lock elision Phase C.3a: stamp the exit with the region id its monitorenter recorded
  // for this depth (acquire_lock), so escape analysis can attribute this monitorexit to
  // that enter even though Yuhu reuses one BasicObjectLock slot per monitor depth and the
  // exit may be emitted in a different block.  The id lives on the per-compile YuhuStack
  // (not the per-block YuhuState, which is rebuilt from ciTypeFlow and would lose it).
  // `monitor` is the depth being released, so its slot entry still holds the pairing id.
  const int lock_rid = stack()->monitor_rid(monitor);
  llvm::MDNode *exit_tag = NULL;
  if (YuhuEscapeAnalysis && lock_rid >= 0) {
    // Lock elision Phase C.3b Tier 2: mirror the enter's `!{i32 rid, i32 depth}` -- `monitor`
    // here is the depth being released (num_monitors()-1), the SAME value acquire_lock stamped
    // for this region, so the exit carries its owner position too.
    SmallVector<llvm::Metadata *, 2> rid_ops;
    rid_ops.push_back(llvm::ConstantAsMetadata::get(llvm::ConstantInt::getSigned(
      llvm::Type::getInt32Ty(builder()->getContext()), lock_rid)));
    rid_ops.push_back(llvm::ConstantAsMetadata::get(llvm::ConstantInt::getSigned(
      llvm::Type::getInt32Ty(builder()->getContext()), monitor)));
    exit_tag = llvm::MDNode::get(builder()->getContext(), rid_ops);
  }
  // Always go through the runtime stub; no inline fast path here.
  llvm::CallInst* mon_exit = call_vm(builder()->monitorexit(), monitor_addr, exception_action);
  mon_exit->setMetadata("yuhu.lock_exit", exit_tag != NULL
                         ? exit_tag
                         : MDNode::get(builder()->getContext(), SmallVector<llvm::Metadata *, 0>()));
}
