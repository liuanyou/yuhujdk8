/*
 * Copyright (c) 1999, 2012, Oracle and/or its affiliates. All rights reserved.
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

#ifndef SHARE_VM_YUHU_YUHURUNTIME_HPP
#define SHARE_VM_YUHU_YUHURUNTIME_HPP

#include "memory/allocation.hpp"
#include "runtime/thread.hpp"
#include "utilities/hashtable.hpp"

class ciMethod;
class Symbol;
class YuhuRuntimeStub;
class Monitor;

// Record-time tracer for the buffered G1 non-heap root scan.  Called from
// BufferingOopClosure::do_oop_work with the slot address and its raw value
// just before the slot is pushed into the StarTask buffer, so a corrupt /
// interior root is captured where it is recorded rather than at flush time.
// Defined in yuhuRuntime.cpp; gated on the YuhuStarRootFile ccstr flag (no-op
// when unset).  slot is the reference-containing address, raw is the bits read
// from it, and is_narrow tells whether the slot is a narrowOop (compressed).
void yuhu_trace_star_root(const void* slot, uintptr_t raw, bool is_narrow);

// Stable cache key for a method: (klass_name, method_name, signature, access_flags)
// All Symbol* are interned in HotSpot, so pointer comparison is safe.
// This avoids collisions from ephemeral ciMethod* or reusable Method* pointers.
class YuhuRuntimeStubCacheKey : public ResourceObj {
private:
  Symbol* klass_name;
  Symbol* method_name;
  Symbol* signature;
  jint    access_flags;

public:
  void init_from(ciMethod* m);
  bool equals(const YuhuRuntimeStubCacheKey& other) const;
  unsigned int hash() const;
};

// Call type for YuhuRuntimeStub cache differentiation
enum YuhuStubCallType {
  YUHUSTUB_STATIC_CALL = 0,
  YUHUSTUB_VIRTUAL_CALL,
  YUHUSTUB_INTERFACE_CALL,
  YUHUSTUB_INDETERMINATE_INTERFACE_CALL,
  YUHUSTUB_DYNAMIC_CALL
};

// Hashtable entry for caching YuhuRuntimeStubs keyed by method properties
// (klass_name, method_name, signature, access_flags) for both target and current methods,
// plus the call type (static/virtual/interface/dynamic).
class YuhuRuntimeStubHashtableEntry : public HashtableEntry<YuhuRuntimeStub*, mtCode> {
  YuhuRuntimeStubCacheKey _target_key;
  YuhuRuntimeStubCacheKey _current_key;
  YuhuStubCallType       _call_type;

public:
  YuhuRuntimeStubCacheKey* target_key()   { return &_target_key; }
  YuhuRuntimeStubCacheKey* current_key()  { return &_current_key; }
  YuhuStubCallType call_type() const      { return _call_type; }

  void init(ciMethod* target, ciMethod* current, YuhuStubCallType call_type);

  bool matches(ciMethod* target, ciMethod* current, YuhuStubCallType call_type);
};

// Hashtable for caching YuhuRuntimeStubs to avoid duplicate stub generation
class YuhuRuntimeStubHashtable : public BasicHashtable<mtCode> {
public:
  YuhuRuntimeStubHashtable(int table_size)
    : BasicHashtable<mtCode>(table_size, sizeof(YuhuRuntimeStubHashtableEntry)) {}

  YuhuRuntimeStubHashtableEntry* new_entry(unsigned int hash,
                                            ciMethod* target, ciMethod* current,
                                            YuhuStubCallType call_type,
                                            YuhuRuntimeStub* stub);

  YuhuRuntimeStub* find(ciMethod* target, ciMethod* current, YuhuStubCallType call_type);

  void add(ciMethod* target, ciMethod* current, YuhuStubCallType call_type, YuhuRuntimeStub* stub);

  static unsigned int compute_hash(ciMethod* target, ciMethod* current, YuhuStubCallType call_type);
};

class YuhuRuntime : public AllStatic {
  // Stub cache for sharing YuhuRuntimeStubs
  static YuhuRuntimeStubHashtable* _stub_cache;

  // Guards _stub_cache find/add.  BasicHashtable is not thread safe and the
  // cache is read and written both by Yuhu compiler threads (IR build) and
  // by the adapter handler library path.  Rank is distinct from the Yuhu
  // execution engine lock (nonleaf+6); the two are never held nested.
  static Monitor* _stub_cache_lock;

  // VM call stubs (RuntimeStub wrappers)
 private:
  static address _new_instance_stub;
  static address _newarray_stub;
  static address _anewarray_stub;
  static address _multianewarray_stub;
  static address _monitorenter_stub;
  static address _monitorexit_stub;
  static address _register_finalizer_stub;
  static address _throw_ArithmeticException_stub;
  static address _throw_ArrayIndexOutOfBoundsException_stub;
  static address _throw_ClassCastException_stub;
  static address _throw_NullPointerException_stub;
  static address _throw_StackOverflowError_stub;

  static address _safepoint_poll_stub;

  static address _handle_deoptimization_stub;
  
  // Stub generation functions
  static address generate_vm_stub(const char* name, address C_function);

  static address generate_handle_deoptimization_stub();
  
  // VM calls
 public:
  // Initialize all VM call stubs
  static void initialize_vm_stubs();
  
  // Getter functions for stub addresses
  static address new_instance_stub() { return _new_instance_stub; }
  static address newarray_stub() { return _newarray_stub; }
  static address anewarray_stub() { return _anewarray_stub; }
  static address multianewarray_stub() { return _multianewarray_stub; }
  static address monitorenter_stub() { return _monitorenter_stub; }
  static address monitorexit_stub() { return _monitorexit_stub; }
  static address register_finalizer_stub() { return _register_finalizer_stub; }
  static address throw_ArithmeticException_stub() { return _throw_ArithmeticException_stub; }
  static address throw_ArrayIndexOutOfBoundsException_stub() { return _throw_ArrayIndexOutOfBoundsException_stub; }
  static address throw_ClassCastException_stub() { return _throw_ClassCastException_stub; }
  static address throw_NullPointerException_stub() { return _throw_NullPointerException_stub; }
  static address throw_StackOverflowError_stub() { return _throw_StackOverflowError_stub; }

  static address safepoint_poll_stub() { return _safepoint_poll_stub; }

  static address handle_deoptimization_stub() { return _handle_deoptimization_stub; }
  
  // Check if an address belongs to a Yuhu RuntimeStub
  static bool is_yuhu_call_stub(address addr);

    static bool is_yuhu_nmethod(address addr);

  static address exception_handler_begin(address addr);

  // Generate static call stub for direct method calls
  static address generate_static_call_stub(ciMethod* target_method, 
                                           ciMethod* current_method,
                                           GrowableArray<BasicType>* stk_basic_types);
  
  // Generate virtual call stub for virtual method calls
  // This stub performs vtable lookup at runtime and jumps to _from_compiled_entry
  static address generate_virtual_call_stub(ciMethod* target_method, 
                                            ciMethod* current_method, 
                                            int vtable_index,
                                            GrowableArray<BasicType>* stk_basic_types);
  
  // Generate interface call stub for interface method calls
  // This stub performs itable lookup at runtime and jumps to _from_compiled_entry
  static address generate_interface_call_stub(ciMethod* target_method, 
                                              ciMethod* current_method,
                                              GrowableArray<BasicType>* stk_basic_types);

  // Generate dynamic resolution call stub for interface methods with itable_index() < 0.
  // These are typically Object methods (equals, hashCode, toString) re-declared in interfaces.
  // The stub calls resolve_interface_call to dynamically resolve the target method at runtime.
  static address generate_indeterminate_interface_call_stub(ciMethod* target_method,
                                                        ciMethod* current_method,
                                                        GrowableArray<BasicType>* reg_basic_types,
                                                        GrowableArray<BasicType>* stk_basic_types);

  // Generate dynamic resolution call stub for invokedynamic bytecodes.
  // The stub calls resolve_dynamic_call to resolve the CallSite at runtime
  // via the bootstrap method, then jumps to the resolved target's compiled entry.
  static address generate_dynamic_call_stub(ciMethod* target_method,
                                            ciMethod* current_method,
                                            GrowableArray<BasicType>* reg_basic_types,
                                            GrowableArray<BasicType>* stk_basic_types);

  static void gc_safepoint_poll(JavaThread* thread);
  static void go_unwind();

  static void new_instance(JavaThread* thread, Klass* klass);
  static void newarray(JavaThread* thread, BasicType type, int size);
  static void anewarray(JavaThread* thread, Klass* element_klass, int size);
  static void multianewarray(JavaThread* thread,
                             Klass*      array_klass,
                             int         ndims,
                             int*        dims);

    static void monitorenter(JavaThread* thread, BasicObjectLock* lock);
    static void monitorexit(JavaThread* thread, BasicObjectLock* lock);

    static void register_finalizer(JavaThread* thread, oop object);

    // NOTE (Option A refactor): VM call entry points no longer derive the
    // current Method* / cp index by walking the caller frame, because the
    // RuntimeStub wrapper makes the youngest frame a non-nmethod CodeBlob.
    // The JIT now passes the resolved Method* / Klass* / oop directly.

    static bool is_subtype_of(Klass* check_klass, Klass* object_klass);

    // VerifyOops leaf helper emitted by the Yuhu JIT at every decache
    // (locals / expression-stack) oop-typed slot and immediately after
    // every CreateDecodeHeapOop.  Mirrors the checks in the shared
    // StubRoutines::verify_oop stub -- alignment + heap-range mask/bits
    // equality + non-null klass -- but implemented in C++ so the caller
    // can reach it as a plain leaf call (no wrapper stub, no non-standard
    // register shuffling).  No-op when VerifyOops is off.  Must never
    // safepoint or GC.
    //
    // Beyond the (target, msg) pair the caller passes a stable location
    // anchor so a stale read can be traced through the file log even when
    // the decoded pointer value itself is garbage: `holder` is the base
    // object address the field/array-element was loaded from (0 at decache
    // slots), `field_off` is the field byte offset (or frame slot offset at
    // decache sites), and `site_id` is a compile-time unique id per emitted
    // verify call site.
    static void verify_oop_wrapper(oop target, const char* msg,
                                   intptr_t holder, int64_t field_off,
                                   int64_t site_id);

  static void throw_ArithmeticException(JavaThread* thread,
                                        const char* file,
                                        int         line);
  static void throw_ArrayIndexOutOfBoundsException(JavaThread* thread,
                                                   const char* file,
                                                   int         line,
                                                   int         index);
  static void throw_ClassCastException(JavaThread* thread,
                                       const char* file,
                                       int         line);
  static void throw_NullPointerException(JavaThread* thread,
                                         const char* file,
                                         int         line);
  // throw_StackOverflowError - SharedRuntime::throw_StackOverflowError

  // Dynamic resolution of invokedynamic call sites.
  // Resolves the CallSite via the bootstrap method and returns the target's
  // verified_code_entry. Stores the resolved Method* in thread->vm_result_2()
  // for the stub to load into x12 (rmethod) for the c2i adapter.
  static address resolve_dynamic_call(JavaThread* thread,
                                      Method* target_method,
                                      Klass* current_klass);

  // Dynamic resolution of interface calls for methods with itable_index() < 0
  // (e.g. Object methods re-declared in interfaces like equals/hashCode/toString)
  static address resolve_interface_call(JavaThread* thread,
                                         oop recv_oop,
                                         Klass* interface_klass,
                                         Method* target_method,
                                         Klass* current_klass);

  // NOTE (Option A refactor): the previous private helpers
  //   last_frame() / method() / bcp() / two_byte_index() / tos_at()
  // walked the caller frame to recover the Method* / cp index / TOS.
  // After introducing the VM-call RuntimeStub wrapper, the youngest
  // frame at C-entry is the stub (not the nmethod), so frame-introspection
  // would assert. All required metadata is now passed explicitly by the
  // JIT via embedded Klass*/Method*/oop constants, mirroring C1/C2.

  // Non-VM calls
 public:
  static void dump(const char *name, intptr_t value);
  
  // Debug helper for stack overflow check
  static void debug_stack_overflow_check(JavaThread* thread,
                                         intptr_t current_sp,
                                         intptr_t new_sp,
                                         intptr_t stack_base,
                                         intptr_t stack_size,
                                         intptr_t stack_bottom,
                                         intptr_t min_stack);
};

#endif // SHARE_VM_YUHU_YUHURUNTIME_HPP
