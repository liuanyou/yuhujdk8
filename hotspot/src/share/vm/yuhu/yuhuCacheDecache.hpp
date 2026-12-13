/*
 * Copyright (c) 1999, 2010, Oracle and/or its affiliates. All rights reserved.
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

#ifndef SHARE_VM_YUHU_YUHUCACHEDECACHE_HPP
#define SHARE_VM_YUHU_YUHUCACHEDECACHE_HPP

#include "ci/ciMethod.hpp"
#include "code/debugInfoRec.hpp"
#include "yuhu/yuhuBuilder.hpp"
#include "yuhu/yuhuFunction.hpp"
#include "yuhu/yuhuStateScanner.hpp"

// Class hierarchy:
// - YuhuStateScanner
//   - YuhuCacherDecacher
//     - YuhuDecacher
//       - YuhuJavaCallDecacher
//       - YuhuVMCallDecacher
//       - YuhuTrapDecacher
//     - YuhuCacher
//       - YuhuJavaCallCacher
//       - YuhuVMCallCacher
//       - YuhuFunctionEntryCacher
//         - YuhuNormalEntryCacher
//         - YuhuOSREntryCacher
//         - YuhuInlineEntryCacher   // Path B LLVM-IR inlinee entry binder

class YuhuCacherDecacher : public YuhuStateScanner {
 protected:
  YuhuCacherDecacher(YuhuFunction* function)
    : YuhuStateScanner(function) {}

  // Helper
 protected:
  static int adjusted_offset(YuhuValue* value, int offset) {
    if (value->is_two_word())
      offset--;
    return offset;
  }
};

class YuhuDecacher : public YuhuCacherDecacher {
 protected:
  YuhuDecacher(YuhuFunction* function, int bci, uint64_t statepoint_id)
    : YuhuCacherDecacher(function), _bci(bci), _statepoint_id(statepoint_id) {}

 private:
  int _bci;
  uint64_t _statepoint_id;

 protected:
  int bci() const {
    return _bci;
  }

  uint64_t statepoint_id() const {
      return _statepoint_id;
  }

 private:
  int                           _pc_offset;
  OopMap*                       _oopmap;

 private:
  int pc_offset() const {
    return _pc_offset;
  }
  OopMap* oopmap() const {
    return _oopmap;
  }

  // Callbacks
 protected:
  void start_frame();

  void start_stack(int stack_depth);
  void process_stack_slot(int index, YuhuValue** value, int offset);

  void start_monitors(int num_monitors);
  void process_monitor(int index, int box_offset, int obj_offset);

  void process_oop_tmp_slot(llvm::Value** value, int offset);
  void process_method_slot(llvm::Value** value, int offset);
  void process_pc_slot(int offset);

  void start_locals();
  void process_local_slot(int index, YuhuValue** value, int offset);

  void end_frame();

  // oopmap and debuginfo helpers
 private:
  static int oopmap_slot_munge(int offset) {
    return YuhuStack::oopmap_slot_munge(offset);
  }
  static VMReg slot2reg(int offset) {
    return YuhuStack::slot2reg(offset);
  }
  static Location slot2loc(int offset, Location::Type type) {
    return Location::new_stk_loc(type, offset * wordSize);
  }
  static LocationValue* slot2lv(int offset, Location::Type type) {
    return new LocationValue(slot2loc(offset, type));
  }
  static Location::Type location_type(YuhuValue** addr, bool maybe_two_word) {
    // low addresses this end
    //                           Type       32-bit    64-bit
    //   ----------------------------------------------------
    //   stack[0]    local[3]    jobject    oop       oop
    //   stack[1]    local[2]    NULL       normal    lng
    //   stack[2]    local[1]    jlong      normal    invalid
    //   stack[3]    local[0]    jint       normal    normal
    //
    // high addresses this end

    YuhuValue *value = *addr;
    if (value) {
      if (value->is_jobject())
        return Location::oop;
#ifdef _LP64
      if (value->is_two_word())
        return Location::invalid;
#endif // _LP64
      return Location::normal;
    }
    else {
      if (maybe_two_word) {
        value = *(addr - 1);
        if (value && value->is_two_word()) {
#ifdef _LP64
          if (value->is_jlong())
            return Location::lng;
          if (value->is_jdouble())
            return Location::dbl;
          ShouldNotReachHere();
#else
          return Location::normal;
#endif // _LP64
        }
      }
      return Location::invalid;
    }
  }

  // Stack slot helpers
 protected:
  virtual bool stack_slot_needs_write(int index, YuhuValue* value) = 0;
  virtual bool stack_slot_needs_oopmap(int index, YuhuValue* value) = 0;

  static Location::Type stack_location_type(int index, YuhuValue** addr) {
    return location_type(addr, *addr == NULL);
  }

  // Local slot helpers
 protected:
  virtual bool local_slot_needs_write(int index, YuhuValue* value) = 0;
  virtual bool local_slot_needs_oopmap(int index, YuhuValue* value) = 0;

  static Location::Type local_location_type(int index, YuhuValue** addr) {
    return location_type(addr, index > 0);
  }

  // Writer helper
 protected:
  llvm::Value* write_value_to_frame(llvm::Type* type,
                            llvm::Value*      value,
                            int               offset);
};

class YuhuJavaCallDecacher : public YuhuDecacher {
 public:
  YuhuJavaCallDecacher(YuhuFunction* function, int bci, uint64_t statepoint_id, ciMethod* callee)
    : YuhuDecacher(function, bci, statepoint_id), _callee(callee) {}

 private:
  ciMethod* _callee;

 protected:
  ciMethod* callee() const {
    return _callee;
  }

  // Full frame state: a deopt bundle records JVM state by type only (the actual
  // values live in the physical frame, not as LLVM deopt operands), so ANY deopt
  // at this site -- including a DeoptimizeALot one fired on exit from the runtime
  // system -- rebuilds the interpreter frame from the frame slots.  Every live
  // slot must therefore be materialized, not just the oops.
  // Stack slot helpers
 protected:
  bool stack_slot_needs_write(int index, YuhuValue* value) {
    return value != NULL;
  }
  bool stack_slot_needs_oopmap(int index, YuhuValue* value) {
    return value && value->is_jobject() && index >= callee()->arg_size();
  }

  // Local slot helpers
 protected:
  bool local_slot_needs_write(int index, YuhuValue* value) {
    return value != NULL;
  }
  bool local_slot_needs_oopmap(int index, YuhuValue* value) {
    return value && value->is_jobject();
  }
};

class YuhuVMCallDecacher : public YuhuDecacher {
 public:
  YuhuVMCallDecacher(YuhuFunction* function, int bci, uint64_t statepoint_id)
    : YuhuDecacher(function, bci, statepoint_id) {}

  // Full frame state (see YuhuJavaCallDecacher): materialize every live slot so a
  // deopt / DeoptimizeALot at this VM-call site can rebuild the interpreter frame.
  // Stack slot helpers
 protected:
  bool stack_slot_needs_write(int index, YuhuValue* value) {
    return value != NULL;
  }
  bool stack_slot_needs_oopmap(int index, YuhuValue* value) {
    return value && value->is_jobject();
  }

  // Local slot helpers
 protected:
  bool local_slot_needs_write(int index, YuhuValue* value) {
    return value != NULL;
  }
  bool local_slot_needs_oopmap(int index, YuhuValue* value) {
    return value && value->is_jobject();
  }
};

class YuhuTrapDecacher : public YuhuDecacher {
 public:
  YuhuTrapDecacher(YuhuFunction* function, int bci, uint64_t statepoint_id)
    : YuhuDecacher(function, bci, statepoint_id) {}

  // Stack slot helpers
 protected:
  bool stack_slot_needs_write(int index, YuhuValue* value) {
    return value != NULL;
  }
  bool stack_slot_needs_oopmap(int index, YuhuValue* value) {
    return value && value->is_jobject();
  }

  // Local slot helpers
 protected:
  bool local_slot_needs_write(int index, YuhuValue* value) {
    return value != NULL;
  }
  bool local_slot_needs_oopmap(int index, YuhuValue* value) {
    return value && value->is_jobject();
  }
};

class YuhuCacher : public YuhuCacherDecacher {
 protected:
  YuhuCacher(YuhuFunction* function)
    : YuhuCacherDecacher(function) {}

  // Callbacks
 protected:
  void process_stack_slot(int index, YuhuValue** value, int offset);

  void process_oop_tmp_slot(llvm::Value** value, int offset);
  virtual void process_method_slot(llvm::Value** value, int offset);

  virtual void process_local_slot(int index, YuhuValue** value, int offset);

  // Stack slot helper
 protected:
  virtual bool stack_slot_needs_read(int index, YuhuValue* value) = 0;

  // Local slot helper
 protected:
  virtual bool local_slot_needs_read(int index, YuhuValue* value) {
    return value && value->is_jobject();
  }

  // Writer helper
 protected:
  llvm::Value* read_value_from_frame(llvm::Type* type, int offset);
};

class YuhuJavaCallCacher : public YuhuCacher {
 public:
  YuhuJavaCallCacher(YuhuFunction* function, ciMethod* callee)
    : YuhuCacher(function), _callee(callee) {}

 private:
  ciMethod* _callee;

 protected:
  ciMethod* callee() const {
    return _callee;
  }

  // Stack slot helper
 protected:
  bool stack_slot_needs_read(int index, YuhuValue* value) {
    return value && (index < callee()->return_type()->size() ||
                     value->is_jobject());
  }
};

class YuhuVMCallCacher : public YuhuCacher {
 public:
  YuhuVMCallCacher(YuhuFunction* function)
    : YuhuCacher(function) {}

  // Stack slot helper
 protected:
  bool stack_slot_needs_read(int index, YuhuValue* value) {
    return value && value->is_jobject();
  }
};

class YuhuFunctionEntryCacher : public YuhuCacher {
 public:
  YuhuFunctionEntryCacher(YuhuFunction* function, llvm::Value* method)
    : YuhuCacher(function), _method(method) {}

 private:
  llvm::Value* _method;

 protected:
  llvm::Value* method() const {
    return _method;
  }

  // Method slot callback
 protected:
  void process_method_slot(llvm::Value** value, int offset);

  // Stack slot helper
 protected:
  bool stack_slot_needs_read(int index, YuhuValue* value) {
    ShouldNotReachHere(); // entry block shouldn't have stack
    return false; // Never reached, but required for non-void return
  }

  // Local slot helper
 protected:
  bool local_slot_needs_read(int index, YuhuValue* value) {
    return value != NULL;
  }
};

class YuhuNormalEntryCacher : public YuhuFunctionEntryCacher {
 public:
  // Simplified constructor: no longer needs arg_base and arg_count
  // Parameters are now direct function arguments, accessed via function()->arg_begin()
  YuhuNormalEntryCacher(YuhuFunction* function,
                        llvm::Value*   method)
    : YuhuFunctionEntryCacher(function, method) {}

 protected:
  void process_local_slot(int index, YuhuValue** addr, int offset);

 private:
  // Helper: Get function argument by index (0-based, accounting for static method NULL)
  llvm::Argument* get_function_arg(int local_index);
  
  // Helper: Read stack argument from x20 (esp) for arguments that are not in register but on stack
  // index is starting from 0
  llvm::Value* read_stack_arg(int stk_args_index);
};

class YuhuOSREntryCacher : public YuhuFunctionEntryCacher {
 public:
  // OSR entry: the adapter copies ALL live locals (including parameters)
  // from the OSR buffer into Yuhu frame slots.
  // This cacher reads them back from frame slots — no special parameter handling.
  // Uses inherited YuhuCacher::process_local_slot for locals.
  YuhuOSREntryCacher(YuhuFunction* function,
                      llvm::Value*   method)
    : YuhuFunctionEntryCacher(function, method) {}

 protected:
  void process_monitor(int index, int box_offset, int obj_offset);
};

// ---------------------------------------------------------------------------
// YuhuInlineEntryCacher -- Path B (LLVM-IR inlining) inlinee entry binder.
//
// A Path B inlinee's LLVM function is built by generate_inlinee_entry_point_type
// (see yuhuFunction.cpp), whose signature is the plain Java parameter list:
//   non-static:  (this, arg0, arg1, ...)         -- NO dummy x0 slot
//   static:      (arg0, arg1, ...)               -- NO dummy x0 slot
// This differs from a normal entry (generate_normal_entry_point_type) which
// always prepends an intptr dummy to line up with HotSpot's AArch64 Java ABI
// (x0 reserved, x1..x7 for receiver + first 7 params, x0 reused as the 8th
// int arg, deeper args on the caller's stack).
//
// Because the inlinee is never called through that ABI -- AlwaysInlinerPass
// flattens every call before codegen and substitutes each formal Argument*
// with the caller's actual Value -- the whole x0-spill / stack-arg machinery
// in YuhuNormalEntryCacher is inapplicable.  Reusing it caused the crash in
// hs_err_pid64956.log (bogus llvm::Type* dereference in process_local_slot's
// type-match chain, because get_function_arg skipped an argument that doesn't
// exist on an inlinee's LLVM function).
//
// This class binds Java bytecode parameter slots to llvm::Argument* directly,
// by formal-parameter index -- no register reads, no stack-arg reads, no
// x0-slot special case.
class YuhuInlineEntryCacher : public YuhuFunctionEntryCacher {
 public:
  YuhuInlineEntryCacher(YuhuFunction* function,
                        llvm::Value*   method)
    : YuhuFunctionEntryCacher(function, method) {}

 protected:
  void process_local_slot(int index, YuhuValue** addr, int offset);
};

#endif // SHARE_VM_YUHU_YUHUCACHEDECACHE_HPP
