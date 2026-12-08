/*
 * Copyright (c) 1999, 2013, Oracle and/or its affiliates. All rights reserved.
 * Copyright 2009 Red Hat, Inc.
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
#include "ci/ciConstant.hpp"
#include "ci/ciField.hpp"
#include "ci/ciMethod.hpp"
#include "ci/ciStreams.hpp"
#include "interpreter/bytecodes.hpp"
#include "memory/allocation.hpp"
#include "yuhu/yuhuBlock.hpp"
#include "yuhu/yuhuCacheDecache.hpp"
#include "yuhu/yuhuConstant.hpp"
#include "yuhu/yuhuInliner.hpp"
#include "yuhu/yuhuInlineTree.hpp"
#include "yuhu/yuhuIntrinsics.hpp"
#include "yuhu/yuhuState.hpp"
#include "yuhu/yuhuTopLevelBlock.hpp"
#include "yuhu/yuhuValue.hpp"
#include "yuhu/yuhu_globals.hpp"

using namespace llvm;

class YuhuInlineBlock : public YuhuBlock {
 public:
  YuhuInlineBlock(ciMethod* target, YuhuState* state)
    : YuhuBlock(state, new YuhuInlineNodeOrMethod(target)),
      _outer_state(state),
      _entry_state(new YuhuState(this)) {
    for (int i = target->max_locals() - 1; i >= 0; i--) {
      YuhuValue *value = NULL;
      if (i < target->arg_size())
        value = outer_state()->pop();
      entry_state()->set_local(i, value);
      // M4.2 (scenario 11): the inlinee's arg/receiver slot bypasses
      // YuhuBlock::set_local, so no !yuhu.astore_slot stamp fires.  Without a
      // parallel stamp here, EA step 8 sees slot_index=-1 for the anchor and
      // skips attach_scalar_object; after deopt the interpreter frame has
      // local[i] = null and any field access traps with NPE.  Stamp a
      // separate !yuhu.astack_slot so an outer bytecode astore can coexist
      // (EA prefers astore_slot in that case).  Only anchors carrying
      // !yuhu.new are affected; record_anchor_stack_slot is a no-op otherwise.
      // Gate on YuhuEscapeAnalysis (the tag that makes a value an anchor), not
      // on YuhuScalarReplacement, so the classifier sees the same IR shape in
      // analysis-only mode as in scalarizing mode.
      //
      // M4.3: pass this inline block's own node -- `i` indexes the callee's
      // locals, so the scope that owns the home is the callee, not the caller.
      if (YuhuEscapeAnalysis && value != NULL && value->is_jobject()) {
        llvm::Value* lv = value->jobject_value();
        if (lv != NULL) {
          YuhuDebugInformationRecorder::get()->record_anchor_stack_slot((void*)lv, i,
                                                                        inline_node_or_method());
        }
      }
    }
  }

 private:
  YuhuState* _outer_state;
  YuhuState* _entry_state;

 private:
  YuhuState* outer_state() {
    return _outer_state;
  }
  YuhuState* entry_state() {
    return _entry_state;
  }

 public:
  void emit_IR() {
    parse_bytecode(0, target()->code_size());
  }

 private:
  void do_return(BasicType type) {
    if (type != T_VOID) {
      YuhuValue *result = pop_result(type);
      outer_state()->push(result);
      if (result->is_two_word())
        outer_state()->push(NULL);
    }
  }
};

class YuhuInlinerHelper : public StackObj {
 public:
  YuhuInlinerHelper(ciMethod* target, YuhuState* entry_state)
    : _target(target),
      _entry_state(entry_state),
      _iter(target) {}

 private:
  ciBytecodeStream _iter;
  YuhuState*      _entry_state;
  ciMethod*        _target;

 public:
  ciBytecodeStream* iter() {
    return &_iter;
  }
  YuhuState* entry_state() const {
    return _entry_state;
  }
  ciMethod* target() const {
    return _target;
  }

 public:
  Bytecodes::Code bc() {
    return iter()->cur_bc();
  }
  int max_locals() const {
    return target()->max_locals();
  }
  int max_stack() const {
    return target()->max_stack();
  }

  // Inlinability check
 public:
  bool is_inlinable();

 private:
  void initialize_for_check();

  bool do_getstatic() {
    return do_field_access(true, false);
  }
  bool do_getfield() {
    return do_field_access(true, true);
  }
  bool do_putfield() {
    return do_field_access(false, true);
  }
  bool do_field_access(bool is_get, bool is_field);

  // Local variables for inlinability check
 private:
  bool* _locals;

 public:
  bool* local_addr(int index) const {
    assert(index >= 0 && index < max_locals(), "bad local variable index");
    return &_locals[index];
  }
  bool local(int index) const {
    return *local_addr(index);
  }
  void set_local(int index, bool value) {
    *local_addr(index) = value;
  }

  // Expression stack for inlinability check
 private:
  bool* _stack;
  bool* _sp;

 public:
  int stack_depth() const {
    return _sp - _stack;
  }
  bool* stack_addr(int slot) const {
    assert(slot >= 0 && slot < stack_depth(), "bad stack slot");
    return &_sp[-(slot + 1)];
  }
  void push(bool value) {
    assert(stack_depth() < max_stack(), "stack overrun");
    *(_sp++) = value;
  }
  bool pop() {
    assert(stack_depth() > 0, "stack underrun");
    return *(--_sp);
  }

  // Methods for two-word locals
 public:
  void push_pair_local(int index) {
    push(local(index));
    push(local(index + 1));
  }
  void pop_pair_local(int index) {
    set_local(index + 1, pop());
    set_local(index, pop());
  }

  // Code generation
 public:
  void do_inline() {
    (new YuhuInlineBlock(target(), entry_state()))->emit_IR();
  }
};

// M3-pre (escape analysis): the confined-initializer predicate.
//
// A primitive-push is any opcode that leaves exactly one non-reference value
// on the operand stack without any side effect.  The predicate accepts one
// of these between an {aload_0} and a {putfield} whose resolved field is
// primitive.  Anything else (getfield, arithmetic, arrayload, another
// reference push, invoke, branch) is a shape the classifier cannot reason
// about, so it must reject.  Constants that would push a reference (aconst_
// null) or a class/method-type ldc are rejected here or by the putfield
// primitive-type check; we conservatively reject aconst_null because it is a
// reference and we do not track whether it might reach the field write.
static bool is_primitive_push_opcode(Bytecodes::Code bc) {
  switch (bc) {
    case Bytecodes::_bipush:
    case Bytecodes::_sipush:
    case Bytecodes::_ldc:
    case Bytecodes::_ldc_w:
    case Bytecodes::_ldc2_w:
    case Bytecodes::_iconst_m1:
    case Bytecodes::_iconst_0:
    case Bytecodes::_iconst_1:
    case Bytecodes::_iconst_2:
    case Bytecodes::_iconst_3:
    case Bytecodes::_iconst_4:
    case Bytecodes::_iconst_5:
    case Bytecodes::_lconst_0:
    case Bytecodes::_lconst_1:
    case Bytecodes::_fconst_0:
    case Bytecodes::_fconst_1:
    case Bytecodes::_fconst_2:
    case Bytecodes::_dconst_0:
    case Bytecodes::_dconst_1:
    case Bytecodes::_iload_0:
    case Bytecodes::_iload_1:
    case Bytecodes::_iload_2:
    case Bytecodes::_iload_3:
    case Bytecodes::_lload_0:
    case Bytecodes::_lload_1:
    case Bytecodes::_lload_2:
    case Bytecodes::_lload_3:
    case Bytecodes::_fload_0:
    case Bytecodes::_fload_1:
    case Bytecodes::_fload_2:
    case Bytecodes::_fload_3:
    case Bytecodes::_dload_0:
    case Bytecodes::_dload_1:
    case Bytecodes::_dload_2:
    case Bytecodes::_dload_3:
      return true;
    default:
      return false;
  }
}

// Public: see yuhuInliner.hpp for the full contract.
//
// Accepted shape (strictly linear -- no branches, no helpers, no side-
// effecting bytecode other than the super-delegation and the bounded set
// of own-primitive-field writes):
//
//   aload_0
//   invokespecial <super>.<init>          // recursively confined
//   ( aload_0; PRIMITIVE_PUSH; putfield primitive-field )*
//   return
//
// The base case is Object.<init>: empty by JVM definition (the rewriter
// inserts the RegisterFinalizersAtInit check around the classfile's
// {aload_0; return}, but only when the holder is finalizable -- which the
// has_finalizer guard above excludes for every ancestor as well).  Depth
// counts the number of super-<init> links already accepted; callers pass
// 0 for the topmost callee and the check against YuhuMaxInlineLevel keeps
// the recursion honest even when the planner itself is not descending.
bool YuhuInliner::is_confined_initializer(ciMethod* m, int depth) {
  if (m == NULL) return false;
  if (!m->is_initializer()) {
    if (YuhuTraceInlineInitializers) {
      tty->print_cr("YuhuInlineInitializers: %s::%s rejected (not initializer)",
                    m->holder()->name()->as_utf8(), m->name()->as_utf8());
    }
    return false;
  }
  // <clinit> shares is_initializer(); it has no receiver to confine.
  if (m->name() != ciSymbol::object_initializer_name()) {
    if (YuhuTraceInlineInitializers) {
      tty->print_cr("YuhuInlineInitializers: %s::%s rejected (clinit, not init)",
                    m->holder()->name()->as_utf8(), m->name()->as_utf8());
    }
    return false;
  }
  // Finalizer guard: a finalizable receiver's Object.<init> is not the JVM-
  // spec empty method -- the rewriter rewrites it to a call to the runtime
  // helper that registers the receiver on the finalizer queue.  That helper
  // leaks the receiver, so we must not inline any <init> along such a chain.
  // InstanceKlass::has_finalizer() propagates up the class hierarchy at
  // class-load time, so one check on the holder covers every subclass in
  // the chain too.
  if (m->holder()->has_finalizer()) {
    if (YuhuTraceInlineInitializers) {
      tty->print_cr("YuhuInlineInitializers: %s::%s rejected (holder finalizable)",
                    m->holder()->name()->as_utf8(), m->name()->as_utf8());
    }
    return false;
  }
  // Bound the recursion depth so a pathological super chain (or a mistake
  // in the planner's depth accounting) cannot drive us past YuhuMaxInlineLevel.
  if (depth > YuhuMaxInlineLevel) {
    if (YuhuTraceInlineInitializers) {
      tty->print_cr("YuhuInlineInitializers: %s::%s rejected (depth %d > %d)",
                    m->holder()->name()->as_utf8(), m->name()->as_utf8(),
                    depth, YuhuMaxInlineLevel);
    }
    return false;
  }
  // Base case: Object.<init> on a non-finalizable holder.  Empty by spec.
  if (m->intrinsic_id() == vmIntrinsics::_Object_init) {
    if (YuhuTraceInlineInitializers) {
      tty->print_cr("YuhuInlineInitializers: Object.<init> accepted (base case, depth=%d)",
                    depth);
    }
    return true;
  }
  // Structural refusals before touching the bytecodes.
  if (m->is_synchronized() || m->has_monitor_bytecodes()) {
    if (YuhuTraceInlineInitializers) {
      tty->print_cr("YuhuInlineInitializers: %s::%s rejected (synchronized / monitors)",
                    m->holder()->name()->as_utf8(), m->name()->as_utf8());
    }
    return false;
  }
  if (m->has_exception_handlers() || m->has_jsrs()) {
    if (YuhuTraceInlineInitializers) {
      tty->print_cr("YuhuInlineInitializers: %s::%s rejected (handlers / jsrs)",
                    m->holder()->name()->as_utf8(), m->name()->as_utf8());
    }
    return false;
  }
  if (!m->holder()->is_linked()) {
    if (YuhuTraceInlineInitializers) {
      tty->print_cr("YuhuInlineInitializers: %s::%s rejected (holder not linked)",
                    m->holder()->name()->as_utf8(), m->name()->as_utf8());
    }
    return false;
  }
  if (m->code_size() > YuhuMaxInlineSize) {
    if (YuhuTraceInlineInitializers) {
      tty->print_cr("YuhuInlineInitializers: %s::%s rejected (code_size %d > %d)",
                    m->holder()->name()->as_utf8(), m->name()->as_utf8(),
                    m->code_size(), YuhuMaxInlineSize);
    }
    return false;
  }

  ciBytecodeStream stream(m);
  stream.reset_to_bci(0);

  // Header: aload_0 (push this), then invokespecial of the direct super-
  // class <init>.  The receiver operand for the super-call is the aload_0
  // we just pushed, and the JVM's own resolution rule for invokespecial
  // of <init> forces the target to be the direct super's <init> with the
  // same name-and-sigma; anything else (this-class delegation, an <init>
  // on an unrelated klass) is out of the confined shape.
  if (stream.next() != Bytecodes::_aload_0) {
    if (YuhuTraceInlineInitializers) {
      tty->print_cr("YuhuInlineInitializers: %s::%s rejected (missing aload_0 header)",
                    m->holder()->name()->as_utf8(), m->name()->as_utf8());
    }
    return false;
  }
  if (stream.next() != Bytecodes::_invokespecial) {
    if (YuhuTraceInlineInitializers) {
      tty->print_cr("YuhuInlineInitializers: %s::%s rejected (missing super <init>)",
                    m->holder()->name()->as_utf8(), m->name()->as_utf8());
    }
    return false;
  }
  {
    bool will_link;
    ciSignature* sig = NULL;
    ciMethod* sup = stream.get_method(will_link, &sig);
    if (!will_link || sup == NULL || !sup->is_initializer() ||
        sup->name() != ciSymbol::object_initializer_name()) {
      if (YuhuTraceInlineInitializers) {
        tty->print_cr("YuhuInlineInitializers: %s::%s rejected (super <init> unresolved)",
                      m->holder()->name()->as_utf8(), m->name()->as_utf8());
      }
      return false;
    }
    ciInstanceKlass* super_klass = m->holder()->super();
    if (super_klass == NULL ||
        sup != super_klass->find_method(ciSymbol::object_initializer_name(),
                                        sup->signature()->as_symbol())) {
      if (YuhuTraceInlineInitializers) {
        tty->print_cr("YuhuInlineInitializers: %s::%s rejected (target is not direct super <init>)",
                      m->holder()->name()->as_utf8(), m->name()->as_utf8());
      }
      return false;
    }
    if (!is_confined_initializer(sup, depth + 1)) {
      // Recursive call already emitted the reason.
      return false;
    }
  }

  // Body: zero or more (aload_0; PRIMITIVE_PUSH; putfield) triples followed
  // by a single plain return.  getfield, putstatic, invokevirtual, array
  // access, arithmetic, conversion, control flow, jsr/ret, new*, athrow,
  // monitorenter/exit are all outside this whitelist and reject.
  int writes = 0;
  for (;;) {
    Bytecodes::Code bc = stream.next();
    if (bc == Bytecodes::_return) break;
    if (bc != Bytecodes::_aload_0) {
      if (YuhuTraceInlineInitializers) {
        tty->print_cr("YuhuInlineInitializers: %s::%s rejected (body opcode %d, expected aload_0/return)",
                      m->holder()->name()->as_utf8(), m->name()->as_utf8(), (int)bc);
      }
      return false;
    }
    Bytecodes::Code push = stream.next();
    if (!is_primitive_push_opcode(push)) {
      if (YuhuTraceInlineInitializers) {
        tty->print_cr("YuhuInlineInitializers: %s::%s rejected (non-primitive push opcode %d)",
                      m->holder()->name()->as_utf8(), m->name()->as_utf8(), (int)push);
      }
      return false;
    }
    if (stream.next() != Bytecodes::_putfield) {
      if (YuhuTraceInlineInitializers) {
        tty->print_cr("YuhuInlineInitializers: %s::%s rejected (missing putfield after push)",
                      m->holder()->name()->as_utf8(), m->name()->as_utf8());
      }
      return false;
    }
    bool will_link;
    ciField* f = stream.get_field(will_link);
    if (!will_link || f == NULL || f->is_static() ||
        !f->type()->is_primitive_type()) {
      if (YuhuTraceInlineInitializers) {
        tty->print_cr("YuhuInlineInitializers: %s::%s rejected (putfield target not a primitive instance field)",
                      m->holder()->name()->as_utf8(), m->name()->as_utf8());
      }
      return false;
    }
    writes++;
  }
  // Nothing must remain after the trailing return.
  if (stream.next() != Bytecodes::_illegal) {
    if (YuhuTraceInlineInitializers) {
      tty->print_cr("YuhuInlineInitializers: %s::%s rejected (bytecode after return)",
                    m->holder()->name()->as_utf8(), m->name()->as_utf8());
    }
    return false;
  }
  if (YuhuTraceInlineInitializers) {
    tty->print_cr("YuhuInlineInitializers: %s::%s accepted (depth=%d, primitive writes=%d)",
                  m->holder()->name()->as_utf8(), m->name()->as_utf8(),
                  depth, writes);
  }
  return true;
}

// M3-pre+ (C2-style broad constructor inlining): the broad gate.
//
// Public: see yuhuInliner.hpp for the full contract.  Unlike
// is_confined_initializer above, this predicate does not inspect
// bytecodes.  It admits any non-finalizable <init> as a Path B inlining
// candidate; the outer may_be_inlinable still enforces the general
// size / jsr / native / abstract / holder-linked gates, and Path B's
// own allow_exception_handlers / allow_monitors policy decides whether
// a handler-bearing or synchronized initializer is claimable.  Escape
// correctness for shapes outside the confined whitelist is delegated
// entirely to yuhuEscapeAnalysis.cpp's classifier on the merged IR.
//
// The finalizer guard remains: it is the only hard rule that must
// survive broadening because the rewriter rewrites the Object.<init>
// CP entry of every finalizable subclass to a register_finalizer
// helper, and we would silently skip that registration if we inlined
// the raw empty body.  has_finalizer propagates down the class
// hierarchy at class-file parse time (classFileParser.cpp sets the
// subclass flag when either the super already has one or the subclass
// declares a non-empty finalize()), so one check on the holder covers
// every ancestor in the chain.
bool YuhuInliner::may_inline_initializer(ciMethod* m) {
  if (m == NULL) return false;
  if (!m->is_initializer()) return false;
  // <clinit> shares is_initializer(); it has no receiver to inline.
  if (m->name() != ciSymbol::object_initializer_name()) {
    if (YuhuTraceInlineInitializers) {
      tty->print_cr("YuhuInlineInitializers: broad gate rejects %s::%s (clinit, not init)",
                    m->holder()->name()->as_utf8(), m->name()->as_utf8());
    }
    return false;
  }
  if (m->holder()->has_finalizer()) {
    if (YuhuTraceInlineInitializers) {
      tty->print_cr("YuhuInlineInitializers: broad gate rejects %s::%s (holder finalizable)",
                    m->holder()->name()->as_utf8(), m->name()->as_utf8());
    }
    return false;
  }
  if (YuhuTraceInlineInitializers) {
    tty->print_cr("YuhuInlineInitializers: broad gate accepts %s::%s",
                  m->holder()->name()->as_utf8(), m->name()->as_utf8());
  }
  return true;
}

// Quick checks so we can bail out before doing too much
bool YuhuInliner::may_be_inlinable(ciMethod *target, bool allow_exception_handlers, bool allow_monitors) {
  // Guard against triggering constant-pool resolution on a klass that
  // has been loaded but not yet linked.  Downstream, both Path A's
  // YuhuInlineBlock::emit_IR and Path B's is_llvm_inlineable eventually
  // run the callee's ciTypeFlow (via target->get_flow_analysis()), whose
  // do_getfield/do_getstatic call ciEnv::get_field_by_index -> ciField's
  // ctor.  That ctor asserts klass->get_instanceKlass()->is_linked() at
  // hotspot/src/share/vm/ci/ciField.cpp:76; hitting the assert crashes
  // the compiler thread (see test_yuhu/hs_err_pid22469.log where
  // java/lang/Class$EnclosingMethodInfo had just been loaded and Yuhu
  // eagerly compiled java.lang.Class::getEnclosingClass at tier 6).
  // C2's InlineTree uses is_initialized(); is_linked() is the strict
  // minimum matching ciField's assertion and sufficient to unblock the
  // Path B inline tree.  An unlinked holder also means its bytecodes
  // haven't been verified, so refusing to inline is the safe choice
  // anyway -- the callee will become inlineable on a subsequent compile
  // once the klass transitions through the verify/prepare phase.
  if (!target->holder()->is_linked())
    return false;

  // We can't inline native methods
  if (target->is_native())
    return false;

  // Not much point inlining abstract ones, and in any
  // case we'd need a stack frame to throw the exception
  if (target->is_abstract())
    return false;

  // Don't inline anything huge
  if (target->code_size() > YuhuMaxInlineSize)
    return false;

  // Monitors aren't allowed without a frame to put them in.
  //
  // Path A (allow_monitors=false) merges the callee's bytecodes into the
  // caller's block stream, so a callee monitorenter would need a
  // BasicObjectLock slot in the CALLER's frame -- which the caller never
  // allocated, because its max_monitors() comes from its own ciTypeFlow
  // and does not fold in callees.  YuhuBlock::do_monitorenter is
  // ShouldNotCallThis() for exactly that reason, and YuhuInlineBlock's
  // YuhuTargetInvariants has _flow == NULL, so count_monitors() would
  // crash on a monitor-bearing callee.
  //
  // Path B (allow_monitors=true) builds the callee as its own
  // llvm::Function with its own YuhuStack: initialize() sizes a
  // monitor_words = max_monitors() * interpreter_frame_monitor_size()
  // area from the inlinee's OWN flow-derived max_monitors(), and
  // YuhuTopLevelBlock::do_monitorenter/do_monitorexit emit against
  // stack()->monitor_addr() in that per-level frame.  Both explicit
  // monitorenter/monitorexit and a synchronized callee's implicit method
  // lock (acquire_method_lock() in YuhuFunction::initialize, which is not
  // guarded on is_inlinee) are therefore frame-correct across the inline
  // boundary.
  if (!allow_monitors &&
      (target->is_synchronized() || target->has_monitor_bytecodes()))
    return false;

  // Path A cannot dispatch an inlinee's try/catch or athrow, so any
  // handler table (or jsr/ret subroutine) disqualifies the callee.
  // Path B gives the callee its own llvm::Function + its own ciMethod-
  // driven ciExceptionHandlerStream, so local try/catch works: only
  // jsrs remain disqualifying ( subroutine-call stack layout is not
  // modelled by Yuhu's inlinee frame).
  if (target->has_jsrs())
    return false;
  if (!allow_exception_handlers && target->has_exception_handlers())
    return false;

  // Constructors and Object.<init>: M3-pre+ (C2-style broad inlining)
  // admits any non-finalizable <init> that also survives the general
  // gates above (code_size <= YuhuMaxInlineSize, no jsrs, holder
  // linked, not native, not abstract, and Path B's allow_monitors /
  // allow_exception_handlers policy for synchronized / try-catch
  // constructors).  Escape correctness for shapes outside the confined
  // whitelist is the classifier's problem: a leaked receiver still
  // shows up in the caller's merged IR as either a foreign-address
  // store (GlobalEscape), a call arg (ArgEscape), or a frame-slot-
  // reaching runtime call (ArgEscape via the post-pass).
  //
  // The finalizer guard is the sole hard rule that must not be relaxed
  // -- see YuhuInliner::may_inline_initializer for the rewriter
  // rationale.  When YuhuInlineInitializers is off, we fall through to
  // the historic refusal so this commit is byte-identical to M3-pre
  // for a stock build.
  if (target->is_initializer()) {
    if (!(YuhuInlineInitializers && may_inline_initializer(target))) {
      if (YuhuTraceInlineInitializers) {
        tty->print_cr("YuhuInlineInitializers: may_be_inlinable rejects initializer %s::%s (flag=%d)",
                      target->holder()->name()->as_utf8(), target->name()->as_utf8(),
                      YuhuInlineInitializers ? 1 : 0);
      }
      return false;
    }
  }

  // Mustn't inline Object.<init> -- should be caught by the branch
  // above (Object.<init> IS an initializer), kept as a defensive
  // net in case the target reaches here via a non-standard path.
  // M3-pre+: same broad relaxation as above: Object.<init> on a
  // non-finalizable holder is {aload_0; return} and inlines to a
  // no-op; a finalizable holder must keep the call so the rewriter-
  // inserted register_finalizer helper still fires.
  if (target->intrinsic_id() == vmIntrinsics::_Object_init) {
    if (!(YuhuInlineInitializers && !target->holder()->has_finalizer())) {
      if (YuhuTraceInlineInitializers) {
        tty->print_cr("YuhuInlineInitializers: may_be_inlinable rejects Object.<init> (flag_off=%d, finalizable=%d)",
                      YuhuInlineInitializers ? 0 : 1,
                      target->holder()->has_finalizer() ? 1 : 0);
      }
      return false;
    }
  }

  return true;
}

// Detailed eligibility check for the LLVM-IR inlining path (M0/M1/M2).
//
// A method qualifies only if:
//   - it passes the quick may_be_inlinable() screen with both
//     allow_exception_handlers and allow_monitors set true (holder klass
//     already linked; size limit, no jsrs / native / abstract /
//     initializer; exception handler tables and monitors are permitted
//     under Path B because the inlinee gets its own frame),
//   - the bytecode inliner (Path A) cannot handle it.  Path B claims a
//     callee the moment it contains an opcode Path A structurally rejects
//     (branches, the invoke family, putstatic, arraylength, array load/
//     store, allocation, type checks, trapping idiv/ldiv/irem/lrem,
//     athrow, or monitorenter/monitorexit); a callee built only from
//     opcodes Path A already inlines
//     (constants, loads/stores, stack shuffles, non-trapping arithmetic,
//     fp arithmetic, conversions, comparisons, field get/put, returns)
//     stays with Path A, which never builds a separate LLVM Function for
//     it.  This replaced the pre-M2 rule that required at least one
//     branch, which let a straight-line callee that merely contained an
//     invoke (or alloc / array op / checkcast / trapping div / athrow)
//     slip through BOTH inliners un-inlined.  Callees neither path can
//     handle (invokehandle / jsr / goto_w)
//     still fall through to a normal do_call at the call site.
//   - every one of its bytecodes is in the whitelist below: constants,
//     local/stack manipulation, arithmetic (including the trapping
//     idiv/ldiv/irem/lrem), conversions, comparisons, branches (forward
//     or back), the invoke family (invokestatic / invokespecial /
//     invokevirtual / invokeinterface / invokedynamic), field access
//     (getstatic / putstatic / getfield / putfield), arraylength, array
//     load and store (iaload / iastore / aaload / aastore / baload /
//     bastore / etc.), allocation (new / newarray / anewarray /
//     multianewarray), type checks (instanceof / checkcast), and
//     monitorenter / monitorexit.
//     Still rejected: invokehandle (bytecode
//     0xf8, produced by rewriter.cpp when a call targets MethodHandle.
//     invoke / invokeExact; its polymorphic signature and appendix
//     handling require a DeoptMH entry point incompatible with Yuhu's
//     stub-based frame layout).  athrow is permitted since M2 (see below).
//     monitorenter / monitorexit are permitted now that the inlinee's own
//     YuhuStack reserves a monitor area sized from its own max_monitors();
//     see the whitelist case below.
//
// Loops ARE permitted since M1.  A backedge inside the inlinee triggers
// YuhuTopLevelBlock::maybe_add_backedge_safepoint on the inlinee's own
// block hierarchy; the resulting statepoint inherits the inlinee's
// YuhuInlineNodeOrMethod scope chain (installed by build_inlinee via
// YuhuFunction's inline_node ctor arg) and travels through AlwaysInlinerPass
// into the caller's merged IR with its statepoint-id preserved intact.
//
// Invokes ARE permitted since M1 (including invokedynamic).  Inside a
// Path B inlinee, do_invoke runs the same routing as for a top-level
// block: if the target is marked for depth-2 LLVM-inline in the caller's
// inline tree, do_llvm_inline_call handles it; if it is a straight-line
// trivial method, Path A's attempt_inline bytecode-inlines it into the
// inlinee's own llvm::Function; otherwise do_call emits a normal stub-
// based compiled call whose call-site statepoint carries the inlinee's
// YuhuInlineNodeOrMethod.  All three flows survive AlwaysInlinerPass.
// For virtual / interface sites, check_null on the receiver emits a
// null-check trap inside the inlinee's IR; post-inline that trap lives in
// the caller's function and its statepoint-id still resolves through the
// inlinee's scope chain.  For invokedynamic sites, the CallSite target
// MethodHandle is dispatched at runtime via Yuhu's dynamic-call stub
// path; scan_for_traps treats invokedynamic separately from the four
// resolved-target invokes (does not apply the compiled-lambda-form / MH-
// intrinsic bail to an indy site).  invokehandle (bytecode 0xf8) remains
// rejected -- polymorphic-signature dispatch requires DeoptMH entry-point
// machinery incompatible with Yuhu's stub-based frame layout.
//
// Field access, arraylength, array load/store, allocation, and type
// checks are permitted since the M1+ extension.  Each uses Yuhu's
// existing do_field_access / do_array_load / do_array_store / do_new_
// object / do_type_check infrastructure; that IR-emission code is
// shared with Path A and top-level compiles and does not need any Path
// B-specific change.  The constant-pool resolution checks in
// scan_for_traps (holder-linked, field-will-link, klass-loaded) already
// run against the inlinee's ciMethod during its own parse, and any trap
// they install carries the inlinee's YuhuInlineNode in the sender chain.
// Post-inline, all of the IR travels through AlwaysInlinerPass into the
// caller's merged function with statepoint-ids intact.
//
// Trapping division (idiv / ldiv / irem / lrem) is permitted since M1+.
// Yuhu's do_div emits the JVM's INT_MIN / -1 = INT_MIN overflow rule
// (AArch64 sdiv traps or returns 0 for that encoding) plus an explicit
// zero-divisor guard that calls the throw_ArithmeticException stub; the
// frame-state note below says what that implies across an inline edge.
//
// Frame state across the inline boundary -- this paragraph supersedes
// the one that used to sit here ("Known M1 gap"), which claimed that a
// deopt bundle inside an inlinee captured only the inlinee's own state.
// Two things about that claim were wrong:
//
//  (1) Yuhu raises NO uncommon trap for implicit exceptions.  check_null
//      (the receiver of getfield / putfield / arraylength / *aload /
//      *astore / invokevirtual / monitorenter / the athrow operand),
//      check_bounds, the divide-by-zero guard and the checkcast test all
//      call the throw_NullPointerException / throw_ArrayIndexOutOfBounds-
//      Exception / throw_ArithmeticException / throw_ClassCastException
//      stubs and then dispatch against the current method's handler table
//      -- see YuhuTopLevelBlock::zero_check_value, check_bounds and
//      do_type_check.  None of those paths can reach a deopt handler.
//      The traps that do exist are constant-pool conditions: the
//      Reason_unloaded trap ciTypeFlow reports through scan_for_traps
//      (unresolved ldc / klass / method / field) plus the unloaded-catch-
//      klass and unresolved-holder traps marshal_exception_mixed installs,
//      and Reason_uninitialized / Reason_unhandled at invoke and
//      exception dispatch sites.
//
//  (2) Those traps, and every safepoint poll, are already multi-level
//      safe.  A site inside an inlinee resolves through the statepoint-
//      id + inline-node chain, and YuhuDebugInformationRecorder::
//      generate_safepoint_and_describe_scope walks that chain building
//      one CallSiteDeoptBundleFrameHolder per level: the innermost
//      level's DeoptBundle comes from the raising site, each enclosing
//      level's from the inlinee_call site that pulled it in -- whose
//      caller state do_llvm_inline_call materializes with
//      decache_for_inlinee_call() before register_deopt_bundle(), which
//      is exactly what makes the ancestor level's slots describable.
//      The chain is then traversed twice, parent to child: once to union
//      every level's oop slots into the single flattened frame's OopMap,
//      once to describe_scope() one ScopeDesc per level, so
//      uncommon_trap unpacks a complete interpreter frame per inline
//      level.  Reproduce / re-check with a Path-B caller under
//      -XX:+DeoptimizeALot -XX:+TraceDeoptimization: the trace lists the
//      callee at its own bci with the caller at the invoke bci as its
//      sender, both unpacked from one nmethod.
bool YuhuInliner::is_llvm_inlineable(ciMethod *target, ciKlass *guard_klass) {
  if (!may_be_inlinable(target, /* allow_exception_handlers = */ true,
                             /* allow_monitors = */ true))
    return false;

  ciTypeFlow* flow = target->get_flow_analysis();
  if (flow->failing())
    return false;

  if (YuhuCompiler::contains_incomplete_state_analysis(flow)) {
      return false;
  }

  // Increment 2: profile-driven devirtualization.  A non-null guard_klass
  // means virtual_call_target already substituted a concrete receiver method
  // behind a runtime receiver-klass guard.  Claim it for Path B regardless of
  // needs_path_b, so even a straight-line callee (e.g. Mono.compute: iload /
  // imul / iadd -- every opcode Path A would normally absorb) is recorded in
  // the inline tree and materialised as an alwaysinline llvm::Function.  The
  // three safety gates above (may_be_inlinable, typeflow, state analysis)
  // still apply, so oversized/native/abstract/synchronized/jsr/unlinked or
  // incompletely-analysed callees keep being rejected here.
  if (guard_klass != NULL) {
    return true;
  }

  // Path B claims a callee only when the bytecode inliner (Path A)
  // cannot handle it.  Set true on the first opcode Path A structurally
  // rejects (branches, the invoke family, putstatic, arraylength, array
  // load/store, allocation, type checks, trapping div/rem, athrow).  A
  // method built only from opcodes Path A already inlines leaves this
  // false and is left to Path A.  Replaces the pre-M2 `saw_branch` gate.
  bool needs_path_b = false;

  ciBytecodeStream iter(target);
  while (iter.next() != ciBytecodeStream::EOBC()) {
    switch (iter.cur_bc()) {
      // ---- constants ----
    case Bytecodes::_nop:
    case Bytecodes::_aconst_null:
    case Bytecodes::_iconst_m1:
    case Bytecodes::_iconst_0:
    case Bytecodes::_iconst_1:
    case Bytecodes::_iconst_2:
    case Bytecodes::_iconst_3:
    case Bytecodes::_iconst_4:
    case Bytecodes::_iconst_5:
    case Bytecodes::_lconst_0:
    case Bytecodes::_lconst_1:
    case Bytecodes::_fconst_0:
    case Bytecodes::_fconst_1:
    case Bytecodes::_fconst_2:
    case Bytecodes::_dconst_0:
    case Bytecodes::_dconst_1:
    case Bytecodes::_bipush:
    case Bytecodes::_sipush:
      break;

      // ---- ldc family ----
      // Only primitive numeric constants are safe: a String or Class constant
      // can require a VM call (lazy class loading, StringTable interning) and
      // can throw -- neither of which an inlinee can do since it has no frame.
    case Bytecodes::_ldc:
    case Bytecodes::_ldc_w:
    case Bytecodes::_ldc2_w: {
      BasicType bt = iter.get_constant().basic_type();
      if (bt != T_INT && bt != T_LONG && bt != T_FLOAT && bt != T_DOUBLE)
        return false;
      break;
    }

      // ---- loads ----
    case Bytecodes::_iload: case Bytecodes::_iload_0: case Bytecodes::_iload_1:
    case Bytecodes::_iload_2: case Bytecodes::_iload_3:
    case Bytecodes::_lload: case Bytecodes::_lload_0: case Bytecodes::_lload_1:
    case Bytecodes::_lload_2: case Bytecodes::_lload_3:
    case Bytecodes::_fload: case Bytecodes::_fload_0: case Bytecodes::_fload_1:
    case Bytecodes::_fload_2: case Bytecodes::_fload_3:
    case Bytecodes::_dload: case Bytecodes::_dload_0: case Bytecodes::_dload_1:
    case Bytecodes::_dload_2: case Bytecodes::_dload_3:
    case Bytecodes::_aload: case Bytecodes::_aload_0: case Bytecodes::_aload_1:
    case Bytecodes::_aload_2: case Bytecodes::_aload_3:
      break;

      // ---- stores ----
    case Bytecodes::_istore: case Bytecodes::_istore_0: case Bytecodes::_istore_1:
    case Bytecodes::_istore_2: case Bytecodes::_istore_3:
    case Bytecodes::_lstore: case Bytecodes::_lstore_0: case Bytecodes::_lstore_1:
    case Bytecodes::_lstore_2: case Bytecodes::_lstore_3:
    case Bytecodes::_fstore: case Bytecodes::_fstore_0: case Bytecodes::_fstore_1:
    case Bytecodes::_fstore_2: case Bytecodes::_fstore_3:
    case Bytecodes::_dstore: case Bytecodes::_dstore_0: case Bytecodes::_dstore_1:
    case Bytecodes::_dstore_2: case Bytecodes::_dstore_3:
    case Bytecodes::_astore: case Bytecodes::_astore_0: case Bytecodes::_astore_1:
    case Bytecodes::_astore_2: case Bytecodes::_astore_3:
      break;

      // ---- stack manipulation ----
    case Bytecodes::_pop: case Bytecodes::_pop2:
    case Bytecodes::_dup: case Bytecodes::_dup_x1: case Bytecodes::_dup_x2:
    case Bytecodes::_dup2: case Bytecodes::_dup2_x1: case Bytecodes::_dup2_x2:
    case Bytecodes::_swap:
      break;

      // ---- int/long arithmetic (no idiv/irem/ldiv/lrem: those trap on 0) ----
    case Bytecodes::_iadd: case Bytecodes::_isub: case Bytecodes::_imul:
    case Bytecodes::_iand: case Bytecodes::_ior: case Bytecodes::_ixor:
    case Bytecodes::_ishl: case Bytecodes::_ishr: case Bytecodes::_iushr:
    case Bytecodes::_ineg:
    case Bytecodes::_ladd: case Bytecodes::_lsub: case Bytecodes::_lmul:
    case Bytecodes::_land: case Bytecodes::_lor: case Bytecodes::_lxor:
    case Bytecodes::_lshl: case Bytecodes::_lshr: case Bytecodes::_lushr:
    case Bytecodes::_lneg:
      break;

      // ---- fp arithmetic: IEEE division/remainder never trap ----
    case Bytecodes::_fadd: case Bytecodes::_fsub: case Bytecodes::_fmul:
    case Bytecodes::_fdiv: case Bytecodes::_frem: case Bytecodes::_fneg:
    case Bytecodes::_dadd: case Bytecodes::_dsub: case Bytecodes::_dmul:
    case Bytecodes::_ddiv: case Bytecodes::_drem: case Bytecodes::_dneg:
      break;

    case Bytecodes::_iinc:
      break;

      // ---- comparisons ----
    case Bytecodes::_lcmp:
    case Bytecodes::_fcmpl: case Bytecodes::_fcmpg:
    case Bytecodes::_dcmpl: case Bytecodes::_dcmpg:
      break;

      // ---- conversions ----
    case Bytecodes::_i2l: case Bytecodes::_i2f: case Bytecodes::_i2d:
    case Bytecodes::_l2i: case Bytecodes::_l2f: case Bytecodes::_l2d:
    case Bytecodes::_f2i: case Bytecodes::_f2l: case Bytecodes::_f2d:
    case Bytecodes::_d2i: case Bytecodes::_d2f: case Bytecodes::_d2l:
    case Bytecodes::_i2b: case Bytecodes::_i2c: case Bytecodes::_i2s:
      break;

      // ---- branches (forward AND back): this is what makes the method
      //      interesting for the LLVM-IR path rather than the bytecode
      //      path.  Backedges are permitted since M1 -- the backedge
      //      safepoint poll inside an inlinee inherits the inlinee's
      //      YuhuInlineNodeOrMethod scope chain (see the function-level
      //      doc above for the M1 deopt-bundle caveat). ----
    case Bytecodes::_ifeq: case Bytecodes::_ifne: case Bytecodes::_iflt:
    case Bytecodes::_ifge: case Bytecodes::_ifgt: case Bytecodes::_ifle:
    case Bytecodes::_if_icmpeq: case Bytecodes::_if_icmpne: case Bytecodes::_if_icmplt:
    case Bytecodes::_if_icmpge: case Bytecodes::_if_icmpgt: case Bytecodes::_if_icmple:
    case Bytecodes::_if_acmpeq: case Bytecodes::_if_acmpne:
    case Bytecodes::_ifnull: case Bytecodes::_ifnonnull:
    case Bytecodes::_goto: case Bytecodes::_tableswitch: case Bytecodes::_lookupswitch:
      needs_path_b = true;
      break;

      // ---- returns ----
    case Bytecodes::_return:
    case Bytecodes::_ireturn: case Bytecodes::_lreturn: case Bytecodes::_freturn:
    case Bytecodes::_dreturn: case Bytecodes::_areturn:
      break;

      // ---- invokes (M1) ----
      // YuhuTopLevelBlock::do_invoke runs the same routing here as for
      // a top-level block's own calls: depth-2 LLVM-inline target
      // (find_child_by_bci) -> do_llvm_inline_call; Path A straight-line
      // target -> attempt_inline; anything else -> do_call.  Call-site
      // safepoint polls and pending-exception checks are registered
      // against the inlinee's YuhuInlineNodeOrMethod and survive
      // AlwaysInlinerPass as ordinary CallInst instructions with their
      // statepoint-id attribute intact.
      // invokespecial to <init> is filtered upstream by may_be_inlinable
      // (constructor-target check).
      // invokedynamic dispatches through the CallSite's target Method-
      // Handle at runtime; scan_for_traps treats it separately from the
      // four resolved-target invokes (only checks holder-is-linked, does
      // NOT apply the is_method_handle_intrinsic / is_compiled_lambda_form
      // bail at yuhuTopLevelBlock.cpp:103).  do_call at yuhuTopLevelBlock
      // handles the is_dynamic case (appendix push + CallSite-based
      // dispatch) identically whether the site lives in a top-level
      // function or in a Path B inlinee; post-inline the call survives
      // AlwaysInlinerPass as an ordinary CallInst.
      // invokehandle (bytecode 0xf8, produced by rewriter.cpp when a call
      // targets MethodHandle.invoke / invokeExact) stays rejected: its
      // polymorphic signature + DeoptMH entry-point requirement is not
      // compatible with Yuhu's stub-based frame layout (see memory
      // "DeoptMH handler requirement for nmethods with method handle
      // invokes").
    case Bytecodes::_invokestatic:
    case Bytecodes::_invokespecial:
    case Bytecodes::_invokevirtual:
    case Bytecodes::_invokeinterface:
    case Bytecodes::_invokedynamic:
      needs_path_b = true;
      break;

      // ---- field access (M1+) ----
      // do_field_access handles getstatic / putstatic / getfield /
      // putfield including holder-linked check, constant-pool resolution
      // and receiver null-check (for getfield / putfield).  Static
      // initialisation not yet complete dispatches via Yuhu's variant-2
      // Reason_uninitialized reinterpret trap (see scan_for_traps),
      // which falls back to interpreter re-execution.
    case Bytecodes::_getstatic:
    case Bytecodes::_getfield:
    case Bytecodes::_putfield:
      break;
    case Bytecodes::_putstatic:
      // Path A's do_field_access asserts "can't inline putstatic" and
      // is_inlinable() has no _putstatic case, so a method containing it
      // is reachable only through Path B.
      needs_path_b = true;
      break;

      // ---- arraylength (M1+) ----
      // Emits a check_null on the receiver and a load from the array's
      // length field.  A null receiver calls the throw_NullPointer-
      // Exception stub, it does not deopt; no bounds concern.
    case Bytecodes::_arraylength:
      needs_path_b = true;
      break;

      // ---- array load / store (M1+) ----
      // do_array_load / do_array_store emit a check_null + check_bounds
      // pair; on failure they call the throw_NullPointerException /
      // throw_ArrayIndexOutOfBoundsException stubs and dispatch against
      // the method's own handler table, so no deopt is involved (see the
      // frame-state note in the function-level doc).  Note that, unlike
      // the template interpreter, do_array_store performs NO array-klass
      // store-type check: aastore of a wrong-typed reference is silently
      // accepted and no ArrayStoreException can be raised.  That is a
      // pre-existing Shark-inherited correctness hole, not a Path B one.
    case Bytecodes::_iaload: case Bytecodes::_laload: case Bytecodes::_faload:
    case Bytecodes::_daload: case Bytecodes::_aaload: case Bytecodes::_baload:
    case Bytecodes::_caload: case Bytecodes::_saload:
    case Bytecodes::_iastore: case Bytecodes::_lastore: case Bytecodes::_fastore:
    case Bytecodes::_dastore: case Bytecodes::_aastore: case Bytecodes::_bastore:
    case Bytecodes::_castore: case Bytecodes::_sastore:
      needs_path_b = true;
      break;

      // ---- allocation (M1+) ----
      // new / anewarray / newarray / multianewarray go through Yuhu's
      // slow-path allocation runtime call; fast-path inline TLAB bump-
      // pointer form is emitted when the klass size is a compile
      // constant.  Both flows can trigger GC + safepoint; RS4GC tracks
      // the freshly-allocated oop as gc-live at the statepoint.  Out-of-
      // memory arrives as a pending_exception rather than a trap, so it
      // is handled by the ordinary exception machinery.  An UNRESOLVED
      // klass is different: scan_for_traps installs a Reason_unloaded /
      // Action_reinterpret trap at the bytecode, which is a real
      // uncommon trap inside the inlinee and reconstructs every inline
      // level -- see the frame-state note in the function-level doc.
    case Bytecodes::_new: case Bytecodes::_anewarray:
    case Bytecodes::_newarray: case Bytecodes::_multianewarray:
      needs_path_b = true;
      break;

      // ---- type check (M1+) ----
      // instanceof emits a subtype test and pushes 0/1; it cannot trap.
      // checkcast emits the same test and, on failure, calls the
      // throw_ClassCastException stub and dispatches handlers -- a VM
      // call, not a deopt trap.  What checkcast CAN trap on is an
      // unresolved klass operand: scan_for_traps installs a
      // Reason_unloaded / Action_reinterpret trap for it, the same
      // request a top-level checkcast site makes.
    case Bytecodes::_instanceof:
    case Bytecodes::_checkcast:
      needs_path_b = true;
      break;

      // ---- trapping integer/long division (M1+) ----
      // Yuhu's do_div emits the JVM's INT_MIN / -1 = INT_MIN overflow
      // rule (AArch64 sdiv traps or returns 0 for that encoding) plus
      // an explicit zero-divisor guard that calls the throw_Arithmetic-
      // Exception stub; like the other checked opcodes it dispatches in
      // compiled code rather than raising a deopt trap.
    case Bytecodes::_idiv: case Bytecodes::_ldiv:
    case Bytecodes::_irem: case Bytecodes::_lrem:
      needs_path_b = true;
      break;

      // ---- athrow (M2) ----
      // YuhuTopLevelBlock::do_athrow at yuhuTopLevelBlock.cpp:1126
      // snapshots throw_state, pops the exception oop, null-checks it
      // and calls handle_exception(exception, EX_CHECK_FULL, throw_state).
      // handle_exception consults num_exceptions() against the current
      // target -- inside a Path B inlinee this is the inlinee's own
      // ciMethod -- and dispatches via emit_handler_checks / marshal_
      // exception_fast / marshal_exception_mixed.  Post-inline those
      // handler blocks live inside the caller's llvm::Function as
      // ordinary blocks; statepoint-ids and inline-node references from
      // the inlinee's dispatch survive AlwaysInlinerPass unchanged.
      //
      // Uncaught-by-inlinee path (either the inlinee has no local
      // handler or none of its entries match the exception klass):
      // handle_exception falls through to handle_return(T_VOID, excep-
      // tion).  When called inside a Path B inlinee, handle_return
      // (yuhuTopLevelBlock.cpp:909+) now stores the exception to
      // Thread::pending_exception and branches to the inlinee's
      // unified_exit_block instead of emitting the top-level unwind
      // patchpoint.  Post-AlwaysInlinerPass, that ret becomes a jump
      // into the caller's continuation right after do_llvm_inline_call's
      // CreateCall.  do_llvm_inline_call emits a check_pending_exception
      // at that continuation (yuhuTopLevelBlock.cpp:1453) which runs
      // the CALLER's emit_handler_checks against the caller's own
      // ciExceptionHandlerStream -- so a try/catch wrapping the Java-
      // level inline call site in the caller is dispatched correctly
      // at compiled-code level, using the caller's own statepoint-id +
      // deopt bundle.  If the caller doesn't match either, control
      // falls through to handle_return(T_VOID, exception) at the CALLER
      // level (which is NOT an inlinee, so it does hit the top-level
      // unwind patchpoint); the caller's own bundle reconstructs cor-
      // rectly.  Deopting at the inlinee's own throw site would be
      // frame-correct too now that every inline level travels with a
      // trap (frame-state note above), but it would pay a deopt plus a
      // full frame unpack for every throw, so dispatch stays in the
      // caller.  Note the caller's IR-level fast dispatch is the only
      // path that can
      // fire here (Yuhu still registers an empty ExceptionHandlerTable
      // per memory "Yuhu ExceptionHandlerTable population require-
      // ment"), so callers without a try/catch around the inline call
      // site fall through to interpreter re-execution -- semantically
      // correct, just not fast-pathed.
    case Bytecodes::_athrow:
      needs_path_b = true;
      break;

      // ---- _goto_w (unreachable in practice) ----
      // Semantically identical to _goto (just a 4-byte unsigned offset).
      // javac emits _goto_w only when the target bci exceeds _goto's
      // 2-byte signed range (±32767).  No method under YuhuMaxInlineSize
      // (32 bytes default) will ever contain one.  Whitelist alongside
      // _goto if the size limit is raised past 64 KB.
    case Bytecodes::_goto_w:

      // ---- _jsr / _jsr_w (unstructured control flow) ----
      // JSR pushes a returnAddress (bci after the jsr) onto the operand
      // stack and branches to a subroutine body; RET performs an indirect
      // jump back via that returnAddress.  This creates multi-entry /
      // multi-exit unstructured CFG requiring LLVM's indirectbr, which
      // AlwaysInlinerPass explicitly refuses to inline (blockaddress
      // references become invalid after merging).  Additionally,
      // may_be_inlinable's has_jsrs() gate already rejects these methods
      // upstream for both Path A and Path B, so whitelisting the opcode
      // here would be a no-op.  Dead since javac stopped emitting JSR/RET
      // in JDK 1.6 (finally-blocks are now duplicated at bytecode level).
    case Bytecodes::_jsr:
    case Bytecodes::_jsr_w:
      return false;

      // ---- monitorenter / monitorexit ----
      // Per-inlinee frame, per-inlinee monitor area.  The inlinee's own
      // YuhuStack::initialize reserves monitor_words =
      // max_monitors() * frame::interpreter_frame_monitor_size() slots,
      // sized from the inlinee's OWN flow-derived max_monitors()
      // (YuhuTargetInvariants::count_monitors walks the ciTypeFlow passed
      // by build_inlinee, which is non-NULL on this path -- unlike Path A's
      // YuhuInlineBlock, whose _flow == NULL makes count_monitors() and
      // YuhuBlock::do_monitorenter unusable).
      //
      // Emission is the shared top-level implementation:
      // YuhuTopLevelBlock::do_monitorenter null-checks the lockee, then
      // acquire_lock() stores it into stack()->monitor_object_addr(monitor),
      // bumps num_monitors() and calls the YuhuRuntime::monitorenter stub
      // with EAM_MONITOR_FUDGE so a trap raised mid-acquire decrements the
      // count again before any handler runs.  do_monitorexit calls
      // release_lock(EX_CHECK_NO_CATCH).  Both address the slot through
      // the inlinee's own frame, so nothing crosses the inline boundary at
      // IR level.
      //
      // Every exit drains this level's monitors: handle_return runs
      // `while (num_monitors()) release_lock(...)` before its inlinee
      // branch, so it fires on both the normal ret and the pending-
      // exception propagation return.  Runtime side is level-agnostic too:
      // StackValue::resolve_monitor_lock is unextended_sp + word_offset,
      // and the recorder emits a per-level monitor OopMap plus MonitorValue
      // scope entries onto the inlinee's frame_holder_chain element.
      //
      // Sets needs_path_b because Path A structurally cannot emit a
      // monitor, so even an otherwise straight-line callee containing a
      // synchronized block must be claimed by Path B rather than falling
      // through both inliners.
    case Bytecodes::_monitorenter:
    case Bytecodes::_monitorexit:
      needs_path_b = true;
      break;

    default:
      return false;
    }
  }

  // Loops are permitted since M1 (see function-level doc).  A backedge
  // inside the inlinee causes maybe_add_backedge_safepoint to fire on the
  // inlinee's own block hierarchy; the emitted statepoint call carries
  // the inlinee's YuhuInlineNodeOrMethod, and after AlwaysInlinerPass
  // flattens the callee, the call is relocated into the caller's merged
  // function with its statepoint-id attribute intact so RS4GC and the
  // debug-info recorder keep working.

  // Claim the callee only if it contains an opcode Path A cannot inline.
  // A purely straight-line method (Path A's territory) leaves this false
  // and is bytecode-inlined into the caller's block, which is cheaper
  // than materialising a separate alwaysinline llvm::Function and running
  // AlwaysInlinerPass over it.  Every opcode reaching here was already
  // whitelisted for Path B above, so returning true is always safe.
  return needs_path_b;
}

// Full-on detailed check for the bytecode-level inliner (Path A).  These
// rules apply to Path A only; the LLVM-IR inliner (Path B, checked by
// is_llvm_inlineable above) is dramatically more permissive since the
// M1+ extension -- it allows loops, the entire invoke family (including
// invokedynamic), field access, arraylength, array load/store, allo-
// cation, type checks (instanceof / checkcast), trapping div/rem,
// monitorenter / monitorexit, and (since M2) athrow and exception handler
// tables -- because a Path B
// inlinee gets a real llvm::Function with its own block hierarchy, its
// own frame (including a monitor area), and its safepoint-poll /
// call-site / trap metadata flows through Always-
// InlinerPass via the statepoint-id attribute; its local try/catch is
// dispatched via the inlinee's own ciMethod-driven ciExceptionHandler-
// Stream inside its own llvm::Function and merges into the caller post-
// flatten.  Only invokehandle (bytecode 0xf8) remains excluded from
// Path B (see is_llvm_inlineable's function-level doc for
// the specific reason).
//
// Under Path A, an inlined method has no stack frame of its own and its
// IR is emitted directly into the caller's llvm::Function.  That means no
// safepoints (and hence no loops) and no VM calls.  No VM calls means,
// amongst other things, that no exceptions can be created, which means no
// null checks or divide-by-zero checks are allowed.  The lack of null
// checks in particular would eliminate practically everything, but we
// can get around that restriction by relying on the zero-check eliminator
// to strip the checks.  To do that, we need to walk through the method,
// tracking which values are and are not zero-checked.
bool YuhuInlinerHelper::is_inlinable() {
  ResourceMark rm;
  initialize_for_check();

  YuhuConstant *sc;
  bool a, b, c, d;

  iter()->reset_to_bci(0);
  while (iter()->next() != ciBytecodeStream::EOBC()) {
    switch (bc()) {
    case Bytecodes::_nop:
      break;

    case Bytecodes::_aconst_null:
      push(false);
      break;

    case Bytecodes::_iconst_0:
      push(false);
      break;
    case Bytecodes::_iconst_m1:
    case Bytecodes::_iconst_1:
    case Bytecodes::_iconst_2:
    case Bytecodes::_iconst_3:
    case Bytecodes::_iconst_4:
    case Bytecodes::_iconst_5:
      push(true);
      break;

    case Bytecodes::_lconst_0:
      push(false);
      push(false);
      break;
    case Bytecodes::_lconst_1:
      push(true);
      push(false);
      break;

    case Bytecodes::_fconst_0:
    case Bytecodes::_fconst_1:
    case Bytecodes::_fconst_2:
      push(false);
      break;

    case Bytecodes::_dconst_0:
    case Bytecodes::_dconst_1:
      push(false);
      push(false);
      break;

    case Bytecodes::_bipush:
      push(iter()->get_constant_u1() != 0);
      break;
    case Bytecodes::_sipush:
      push(iter()->get_constant_u2() != 0);
      break;

    case Bytecodes::_ldc:
    case Bytecodes::_ldc_w:
    case Bytecodes::_ldc2_w:
      sc = YuhuConstant::for_ldc(iter());
      if (!sc->is_loaded())
        return false;
      push(sc->is_nonzero());
      if (sc->is_two_word())
        push(false);
      break;

    case Bytecodes::_iload_0:
    case Bytecodes::_fload_0:
    case Bytecodes::_aload_0:
      push(local(0));
      break;
    case Bytecodes::_lload_0:
    case Bytecodes::_dload_0:
      push_pair_local(0);
      break;

    case Bytecodes::_iload_1:
    case Bytecodes::_fload_1:
    case Bytecodes::_aload_1:
      push(local(1));
      break;
    case Bytecodes::_lload_1:
    case Bytecodes::_dload_1:
      push_pair_local(1);
      break;

    case Bytecodes::_iload_2:
    case Bytecodes::_fload_2:
    case Bytecodes::_aload_2:
      push(local(2));
      break;
    case Bytecodes::_lload_2:
    case Bytecodes::_dload_2:
      push_pair_local(2);
      break;

    case Bytecodes::_iload_3:
    case Bytecodes::_fload_3:
    case Bytecodes::_aload_3:
      push(local(3));
      break;
    case Bytecodes::_lload_3:
    case Bytecodes::_dload_3:
      push_pair_local(3);
      break;

    case Bytecodes::_iload:
    case Bytecodes::_fload:
    case Bytecodes::_aload:
      push(local(iter()->get_index()));
      break;
    case Bytecodes::_lload:
    case Bytecodes::_dload:
      push_pair_local(iter()->get_index());
      break;

    case Bytecodes::_istore_0:
    case Bytecodes::_fstore_0:
    case Bytecodes::_astore_0:
      set_local(0, pop());
      break;
    case Bytecodes::_lstore_0:
    case Bytecodes::_dstore_0:
      pop_pair_local(0);
      break;

    case Bytecodes::_istore_1:
    case Bytecodes::_fstore_1:
    case Bytecodes::_astore_1:
      set_local(1, pop());
      break;
    case Bytecodes::_lstore_1:
    case Bytecodes::_dstore_1:
      pop_pair_local(1);
      break;

    case Bytecodes::_istore_2:
    case Bytecodes::_fstore_2:
    case Bytecodes::_astore_2:
      set_local(2, pop());
      break;
    case Bytecodes::_lstore_2:
    case Bytecodes::_dstore_2:
      pop_pair_local(2);
      break;

    case Bytecodes::_istore_3:
    case Bytecodes::_fstore_3:
    case Bytecodes::_astore_3:
      set_local(3, pop());
      break;
    case Bytecodes::_lstore_3:
    case Bytecodes::_dstore_3:
      pop_pair_local(3);
      break;

    case Bytecodes::_istore:
    case Bytecodes::_fstore:
    case Bytecodes::_astore:
      set_local(iter()->get_index(), pop());
      break;
    case Bytecodes::_lstore:
    case Bytecodes::_dstore:
      pop_pair_local(iter()->get_index());
      break;

    case Bytecodes::_pop:
      pop();
      break;
    case Bytecodes::_pop2:
      pop();
      pop();
      break;
    case Bytecodes::_swap:
      a = pop();
      b = pop();
      push(a);
      push(b);
      break;
    case Bytecodes::_dup:
      a = pop();
      push(a);
      push(a);
      break;
    case Bytecodes::_dup_x1:
      a = pop();
      b = pop();
      push(a);
      push(b);
      push(a);
      break;
    case Bytecodes::_dup_x2:
      a = pop();
      b = pop();
      c = pop();
      push(a);
      push(c);
      push(b);
      push(a);
      break;
    case Bytecodes::_dup2:
      a = pop();
      b = pop();
      push(b);
      push(a);
      push(b);
      push(a);
      break;
    case Bytecodes::_dup2_x1:
      a = pop();
      b = pop();
      c = pop();
      push(b);
      push(a);
      push(c);
      push(b);
      push(a);
      break;
    case Bytecodes::_dup2_x2:
      a = pop();
      b = pop();
      c = pop();
      d = pop();
      push(b);
      push(a);
      push(d);
      push(c);
      push(b);
      push(a);
      break;

    case Bytecodes::_getfield:
      if (!do_getfield())
        return false;
      break;
    case Bytecodes::_getstatic:
      if (!do_getstatic())
        return false;
      break;
    case Bytecodes::_putfield:
      if (!do_putfield())
        return false;
      break;

    case Bytecodes::_iadd:
    case Bytecodes::_isub:
    case Bytecodes::_imul:
    case Bytecodes::_iand:
    case Bytecodes::_ixor:
    case Bytecodes::_ishl:
    case Bytecodes::_ishr:
    case Bytecodes::_iushr:
      pop();
      pop();
      push(false);
      break;
    case Bytecodes::_ior:
      a = pop();
      b = pop();
      push(a && b);
      break;
    case Bytecodes::_idiv:
    case Bytecodes::_irem:
      if (!pop())
        return false;
      pop();
      push(false);
      break;
    case Bytecodes::_ineg:
      break;

    case Bytecodes::_ladd:
    case Bytecodes::_lsub:
    case Bytecodes::_lmul:
    case Bytecodes::_land:
    case Bytecodes::_lxor:
      pop();
      pop();
      pop();
      pop();
      push(false);
      push(false);
      break;
    case Bytecodes::_lor:
      a = pop();
      b = pop();
      push(a && b);
      break;
    case Bytecodes::_ldiv:
    case Bytecodes::_lrem:
      pop();
      if (!pop())
        return false;
      pop();
      pop();
      push(false);
      push(false);
      break;
    case Bytecodes::_lneg:
      break;
    case Bytecodes::_lshl:
    case Bytecodes::_lshr:
    case Bytecodes::_lushr:
      pop();
      pop();
      pop();
      push(false);
      push(false);
      break;

    case Bytecodes::_fadd:
    case Bytecodes::_fsub:
    case Bytecodes::_fmul:
    case Bytecodes::_fdiv:
    case Bytecodes::_frem:
      pop();
      pop();
      push(false);
      break;
    case Bytecodes::_fneg:
      break;

    case Bytecodes::_dadd:
    case Bytecodes::_dsub:
    case Bytecodes::_dmul:
    case Bytecodes::_ddiv:
    case Bytecodes::_drem:
      pop();
      pop();
      pop();
      pop();
      push(false);
      push(false);
      break;
    case Bytecodes::_dneg:
      break;

    case Bytecodes::_iinc:
      set_local(iter()->get_index(), false);
      break;

    case Bytecodes::_lcmp:
      pop();
      pop();
      pop();
      pop();
      push(false);
      break;

    case Bytecodes::_fcmpl:
    case Bytecodes::_fcmpg:
      pop();
      pop();
      push(false);
      break;

    case Bytecodes::_dcmpl:
    case Bytecodes::_dcmpg:
      pop();
      pop();
      pop();
      pop();
      push(false);
      break;

    case Bytecodes::_i2l:
      push(false);
      break;
    case Bytecodes::_i2f:
      pop();
      push(false);
      break;
    case Bytecodes::_i2d:
      pop();
      push(false);
      push(false);
      break;

    case Bytecodes::_l2i:
    case Bytecodes::_l2f:
      pop();
      pop();
      push(false);
      break;
    case Bytecodes::_l2d:
      pop();
      pop();
      push(false);
      push(false);
      break;

    case Bytecodes::_f2i:
      pop();
      push(false);
      break;
    case Bytecodes::_f2l:
    case Bytecodes::_f2d:
      pop();
      push(false);
      push(false);
      break;

    case Bytecodes::_d2i:
    case Bytecodes::_d2f:
      pop();
      pop();
      push(false);
      break;
    case Bytecodes::_d2l:
      pop();
      pop();
      push(false);
      push(false);
      break;

    case Bytecodes::_i2b:
    case Bytecodes::_i2c:
    case Bytecodes::_i2s:
      pop();
      push(false);
      break;

    case Bytecodes::_return:
    case Bytecodes::_ireturn:
    case Bytecodes::_lreturn:
    case Bytecodes::_freturn:
    case Bytecodes::_dreturn:
    case Bytecodes::_areturn:
      break;

    default:
      return false;
    }
  }

  return true;
}

void YuhuInlinerHelper::initialize_for_check() {
  _locals = NEW_RESOURCE_ARRAY(bool, max_locals());
  _stack = NEW_RESOURCE_ARRAY(bool, max_stack());

  memset(_locals, 0, max_locals() * sizeof(bool));
  for (int i = 0; i < target()->arg_size(); i++) {
    YuhuValue *arg = entry_state()->stack(target()->arg_size() - 1 - i);
    if (arg && arg->zero_checked())
      set_local(i, true);
  }

  _sp = _stack;
}

bool YuhuInlinerHelper::do_field_access(bool is_get, bool is_field) {
  assert(is_get || is_field, "can't inline putstatic");

  // If the holder isn't linked then there isn't a lot we can do
  if (!target()->holder()->is_linked())
    return false;

  // Get the field
  bool will_link;
  ciField *field = iter()->get_field(will_link);
  if (!will_link)
    return false;

  // If the field is mismatched then an exception needs throwing
  if (is_field == field->is_static())
    return false;

  // Pop the value off the stack if necessary
  if (!is_get) {
    pop();
    if (field->type()->is_two_word())
      pop();
  }

  // Pop and null-check the receiver if necessary
  if (is_field) {
    if (!pop())
      return false;
  }

  // Push the result if necessary
  if (is_get) {
    bool result_pushed = false;
    if (field->is_constant() && field->is_static()) {
      YuhuConstant *sc = YuhuConstant::for_field(iter());
      if (sc->is_loaded()) {
        push(sc->is_nonzero());
        result_pushed = true;
      }
    }

    if (!result_pushed)
      push(false);

    if (field->type()->is_two_word())
      push(false);
  }

  return true;
}

bool YuhuInliner::attempt_inline(ciMethod *target, YuhuState *state, YuhuStack *stack, int bci) {
  if (YuhuIntrinsics::is_intrinsic(target)) {
    YuhuIntrinsics::inline_intrinsic(target, state, stack, bci);
    return true;
  }

  // No inline tree - use the old single-level inlining logic
  if (may_be_inlinable(target)) {
    YuhuInlinerHelper inliner(target, state);
    if (inliner.is_inlinable()) {
      inliner.do_inline();
      return true;
    }
  }
  return false;
}
