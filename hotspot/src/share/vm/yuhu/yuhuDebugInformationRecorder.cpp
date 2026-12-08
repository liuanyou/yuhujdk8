/*
 * Copyright (c) 2024, Oracle and/or its affiliates. All rights reserved.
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
#include "runtime/os.hpp"

#pragma push_macro("assert")
#ifdef assert
#undef assert
#endif

#include "yuhu/llvmHeaders.hpp"
#include "llvm/Object/StackMapParser.h"

#pragma pop_macro("assert")

#include "yuhu/yuhuDebugInformationRecorder.hpp"
#include "interpreter/yuhu/yuhu_interpreter.hpp"

// File-based logging for debugging
static FILE* yuhu_stack_map_log = NULL;
static void yuhu_stack_map_log_init() {
    if (yuhu_stack_map_log == NULL) {
        yuhu_stack_map_log = fopen(YuhuStackMapFile, "a");
    }
}
#define YUHU_STACK_MAP_LOG(fmt, ...) \
    do { \
        yuhu_stack_map_log_init(); \
        if (yuhu_stack_map_log) { \
            fprintf(yuhu_stack_map_log, fmt "\n", ##__VA_ARGS__); \
            fflush(yuhu_stack_map_log); \
        } \
    } while(0)

// Per-thread instance pointer (zero-initialized in every thread by the runtime)
thread_local YuhuDebugInformationRecorder* YuhuDebugInformationRecorder::_self = NULL;

// Constructor
YuhuDebugInformationRecorder::YuhuDebugInformationRecorder()
  : _module(NULL) {
  // All memory (GrowableArrays, elements, nested objects) is allocated from this Arena.
  // Deleting the Arena frees everything in one shot — zero manual cleanup.
  _arena = new (mtCompiler) Arena();
  init_collections();
  _func_size = 0;
  _total_frame_size_in_bytes = -1;
  _num_of_prologue_registers = -1;
}

// (Re)initialize all collections from current _arena.
void YuhuDebugInformationRecorder::init_collections() {
  _call_site_entries = new (_arena) GrowableArray<CallSiteEntry*>(_arena, 10, 0, (CallSiteEntry*)NULL);
  _stack_map_entries = new (_arena) GrowableArray<StackMapEntry*>(_arena, 10, 0, (StackMapEntry*)NULL);
  _deopt_bundles = new (_arena) GrowableArray<DeoptBundle*>(_arena, 10, 0, (DeoptBundle*)NULL);
  _global_var_entries = new (_arena) GrowableArray<GlobalVarEntry*>(_arena, 10, 0, (GlobalVarEntry*)NULL);
  _symbol_entries = new (_arena) GrowableArray<SymbolEntry*>(_arena, 10, 0, (SymbolEntry*)NULL);
  _edge_entries = new (_arena) GrowableArray<EdgeEntry*>(_arena, 10, 0, (EdgeEntry*)NULL);
  _frame_layout_entries = new (_arena) GrowableArray<FrameLayoutEntry*>(_arena, 10, 0, (FrameLayoutEntry*)NULL);
  _klass_pool = new (_arena) GrowableArray<jobject>(_arena, 4, 0, (jobject)NULL);
  // M4.3: scope mirror pool, sibling of _klass_pool (see register_scope_mirror).
  _scope_pool = new (_arena) GrowableArray<YuhuInlineNodeOrMethod*>(_arena, 4, 0, (YuhuInlineNodeOrMethod*)NULL);
}

// Reset all data for reuse in next compilation.
// Delete the Arena (frees ALL memory), create a fresh one, reinitialize collections.
void YuhuDebugInformationRecorder::reset() {
  delete _arena;
  _arena = new (mtCompiler) Arena();
  init_collections();
  // Reset scalar fields
  _mangled_func_name.clear();
  _func_size = 0;
  _total_frame_size_in_bytes = -1;
  _num_of_prologue_registers = -1;
  _module = NULL;
}

// Destructor
YuhuDebugInformationRecorder::~YuhuDebugInformationRecorder() {
  // Deleting the Arena frees all memory allocated from it
  delete _arena;
}

// Get the calling thread's instance (creates it on first use).
// Storage is a plain C++ thread_local pointer, so no pthread key and no
// index-allocation step exist any more; each thread's cell starts zero-
// initialized and the recorder itself lives on the C heap.
YuhuDebugInformationRecorder* YuhuDebugInformationRecorder::get() {
  if (_self == NULL) {
    // Allocate on C heap to survive ResourceMark scope changes
    _self = new (ResourceObj::C_HEAP, mtCompiler) YuhuDebugInformationRecorder();
  }

  return _self;
}

// Release the calling thread's instance
void YuhuDebugInformationRecorder::release() {
  if (_self != NULL) {
    delete _self;
    _self = NULL;
  }
}

// ---- statepoint_id collision discriminator (see doc/yuhu/activities/088) ----
// The three registration routines below key solely on statepoint_id and skip a
// re-registration when the id already exists.  LLVM inlining can hand the SAME
// statepoint_id to several distinct call sites; the tier-6 loop passes
// (LoopRotate/LICM/Unroll, enabled by YuhuLoopOptimization) reorder blocks, which
// changes which physical site wins the skip-if-exists registration.  If the
// winner's bci/type/frame-shape differs from a colliding copy, the runtime later
// applies the wrong call-site / deopt-bundle / frame-layout metadata and a GC root
// scan can read a non-oop slot as an oop -> the "narrow klass value can never be
// zero" VM-root-table assert class.  These checks are diagnostic-only: a genuine
// mismatch prints both registrations and asserts; identical re-registrations (the
// common, harmless 1:M machine-code case) stay silent.  Debug builds only.
#ifdef ASSERT
static bool yuhu_same_inline_site(YuhuInlineNodeOrMethod* x, YuhuInlineNodeOrMethod* y) {
  if (x == y) return true;
  if (x == NULL || y == NULL) return false;
  if (x->is_inline_node() != y->is_inline_node()) return false;
  if (!x->is_inline_node()) return x->as_method() == y->as_method();
  YuhuInlineNode* nx = x->as_inline_node();
  YuhuInlineNode* ny = y->as_inline_node();
  return nx->method() == ny->method() && nx->bci() == ny->bci() &&
         nx->inline_depth() == ny->inline_depth() && nx->parent() == ny->parent();
}

static void yuhu_dump_inline_site(const char* tag, YuhuInlineNodeOrMethod* nm) {
  tty->print("%s=", tag);
  if (nm == NULL) { tty->print("(null)"); return; }
  if (!nm->is_inline_node()) { tty->print("method(m=%p)", (void*)nm->as_method()); return; }
  YuhuInlineNode* n = nm->as_inline_node();
  tty->print("node(m=%p bci=%d depth=%d parent=%p)",
             (void*)n->method(), n->bci(), n->inline_depth(), (void*)n->parent());
}
#endif // ASSERT

// Register call site for JITLink correlation
void YuhuDebugInformationRecorder::register_call_site(uint64_t statepoint_id,
                                                       YuhuInlineNodeOrMethod* node_method,
                                                       uint64_t call_target,
                                                       CallSiteType call_site_type,
                                                       int bci) {
    int index = _call_site_entries->find(&statepoint_id, [](void* token, CallSiteEntry* entry) -> bool {
        return *((uint64_t*)token) == entry->statepoint_id;
    });
    // skip registration if already exists
    if (index != -1) {
#ifdef ASSERT
        CallSiteEntry* prev = _call_site_entries->at(index);
        bool diff = (prev->bci != bci) ||
                    (prev->call_site_type != call_site_type) ||
                    (prev->call_target != call_target) ||
                    !yuhu_same_inline_site(prev->inline_node_or_method, node_method);
        if (diff) {
            tty->print_cr("[YuhuIdCollision][call_site] func='%s' duplicate statepoint_id=" UINT64_FORMAT
                          " but call-site metadata differs:", _mangled_func_name.c_str(), statepoint_id);
            tty->print("    winner: bci=%d type=%d target=" UINT64_FORMAT " ",
                       prev->bci, (int)prev->call_site_type, prev->call_target);
            yuhu_dump_inline_site("site", prev->inline_node_or_method); tty->cr();
            tty->print("    dup:    bci=%d type=%d target=" UINT64_FORMAT " ",
                       bci, (int)call_site_type, call_target);
            yuhu_dump_inline_site("site", node_method); tty->cr();
        }
        assert(!diff, "statepoint_id collision with differing call-site metadata (loop-pass reordering may pick the wrong winner) - see [YuhuIdCollision]");
#endif
        return;
    }
    auto call_site_entry = new (_arena) CallSiteEntry();
    call_site_entry->statepoint_id = statepoint_id;
    call_site_entry->inline_node_or_method = node_method;
    call_site_entry->call_target = call_target;
    call_site_entry->call_site_type = call_site_type;
    call_site_entry->bci = bci;
    _call_site_entries->append(call_site_entry);
}

// Embed call site mappings as LLVM named metadata
void YuhuDebugInformationRecorder::embed_call_site_metadata() {
  if (get_call_site_count() == 0) {
    return;  // No call sites to embed
  }
  
  if (_module == NULL) {
    return;  // Module not set
  }
  
  llvm::LLVMContext& ctx = _module->getContext();
  
  // Create metadata for each call site: {statepoint_id, call_target}
  std::vector<llvm::MDNode*> call_site_mds;
  
  for (int i = 0; i < get_call_site_count(); i++) {
    uint64_t statepoint_id = get_call_site_statepoint_id(i);
    uint64_t call_target = get_call_site_call_target(i);
    CallSiteType call_site_type = get_call_site_call_site_type(i);
    int bci = get_call_site_bci(i);
    
    // Create a tuple: !{i64 statepoint_id, i64 call_target}
    llvm::Metadata* operands[] = {
      llvm::ConstantAsMetadata::get(llvm::ConstantInt::get(llvm::Type::getInt64Ty(ctx), statepoint_id)),
      llvm::ConstantAsMetadata::get(llvm::ConstantInt::get(llvm::Type::getInt64Ty(ctx), call_target)),
      llvm::ConstantAsMetadata::get(llvm::ConstantInt::get(llvm::Type::getInt8Ty(ctx), static_cast<uint8_t>(call_site_type))),
      llvm::ConstantAsMetadata::get(llvm::ConstantInt::get(llvm::Type::getInt32Ty(ctx), bci))
    };
    
    call_site_mds.push_back(llvm::MDNode::get(ctx, operands));
  }
  
  // Create named metadata node: !yuhu.call_sites = {!{i64, i64}, ...}
  llvm::NamedMDNode* named_md = _module->getOrInsertNamedMetadata("yuhu.call_sites");
  
  for (auto* md : call_site_mds) {
    named_md->addOperand(md);
  }
  
  if (YuhuTraceIRCompilation) {
    llvm::errs() << "[YuhuDebugInformationRecorder] Embedded " 
                 << get_call_site_count() << " call site mappings\n";
  }
}

void YuhuDebugInformationRecorder::register_stack_map(uint64_t statepoint_id, uint32_t instruction_offset) {
    int index = -1;
    for (int i = 0; i < _stack_map_entries->length(); ++i) {
        StackMapEntry* stack_map = _stack_map_entries->at(i);
        if (stack_map->statepoint_id == statepoint_id && stack_map->instruction_offset == instruction_offset) {
            index = i;
            break;
        }
    }

    if (index != -1) {
        return;
    }

    auto stack_map_entry = new (_arena) StackMapEntry();
    stack_map_entry->statepoint_id = statepoint_id;
    stack_map_entry->instruction_offset = instruction_offset;
    stack_map_entry->locations = new (_arena) GrowableArray<StackMapLocation*>(_arena, 10, 0, (StackMapLocation*)NULL);
    _stack_map_entries->append(stack_map_entry);
}

void YuhuDebugInformationRecorder::register_stack_map_location_data(uint64_t statepoint_id,
                                                                    uint32_t instruction_offset,
                                                                    uint8_t location_kind,
                                                                    uint32_t location_reg_num,
                                                                    int32_t location_offset,
                                                                    uint64_t constant) {
    int index = -1;
    for (int i = 0; i < _stack_map_entries->length(); ++i) {
        StackMapEntry* stack_map = _stack_map_entries->at(i);
        if (stack_map->statepoint_id == statepoint_id && stack_map->instruction_offset == instruction_offset) {
            index = i;
            break;
        }
    }
    if (index == -1) {
        auto stack_map_entry = new (_arena) StackMapEntry();
        stack_map_entry->statepoint_id = statepoint_id;
        stack_map_entry->instruction_offset = instruction_offset;
        stack_map_entry->locations = new (_arena) GrowableArray<StackMapLocation*>(_arena, 10, 0, (StackMapLocation*)NULL);
        _stack_map_entries->append(stack_map_entry);
        index = _stack_map_entries->length() - 1;
    }

    StackMapEntry* entry = _stack_map_entries->at(index);
    auto location = new (_arena) StackMapLocation();
    location->kind = location_kind;
    location->reg_num = location_reg_num;
    location->offset = location_offset;
    location->constant = constant;
    entry->locations->append(location);
}

void YuhuDebugInformationRecorder::register_deopt_bundle(uint64_t statepoint_id, GrowableArray<uint8_t>* locals_basic_type_list, GrowableArray<uint8_t>* expressions_basic_type_list,
                                                         int num_monitors) {
    int index = _deopt_bundles->find(&statepoint_id, [](void* token, DeoptBundle* entry) -> bool {
        return *((uint64_t*)token) == entry->statepoint_id;
    });
    // skip registration if already exists
    if (index != -1) {
#ifdef ASSERT
        DeoptBundle* prev = _deopt_bundles->at(index);
        bool len_diff = (prev->locals->length() != locals_basic_type_list->length()) ||
                        (prev->expression_stacks->length() != expressions_basic_type_list->length()) ||
                        (prev->num_monitors != num_monitors);
        bool content_diff = false;
        if (!len_diff) {
            for (int i = 0; i < prev->locals->length(); ++i) {
                if (prev->locals->at(i) != locals_basic_type_list->at(i)) { content_diff = true; break; }
            }
            if (!content_diff) {
                for (int i = 0; i < prev->expression_stacks->length(); ++i) {
                    if (prev->expression_stacks->at(i) != expressions_basic_type_list->at(i)) { content_diff = true; break; }
                }
            }
        }
        bool diff = len_diff || content_diff;
        if (diff) {
            tty->print_cr("[YuhuIdCollision][deopt_bundle] func='%s' duplicate statepoint_id=" UINT64_FORMAT
                          " but deopt bundle differs: winner(locals=%d expr=%d monitors=%d) vs dup(locals=%d expr=%d monitors=%d)",
                          _mangled_func_name.c_str(), statepoint_id,
                          prev->locals->length(), prev->expression_stacks->length(), prev->num_monitors,
                          locals_basic_type_list->length(), expressions_basic_type_list->length(), num_monitors);
        }
        assert(!diff, "statepoint_id collision with differing deopt-bundle locals/stacks (wrong winner under loop reordering) - see [YuhuIdCollision]");
#endif
        return;
    }
    auto deopt_bundle = new (_arena) DeoptBundle();
    deopt_bundle->statepoint_id = statepoint_id;
    deopt_bundle->locals = new (_arena) GrowableArray<uint8_t>(_arena, 10, 0, (uint8_t)0);
    deopt_bundle->expression_stacks = new (_arena) GrowableArray<uint8_t>(_arena, 10, 0, (uint8_t)0);
    deopt_bundle->num_monitors = num_monitors;
    _deopt_bundles->append(deopt_bundle);
    for (int i = 0; i < locals_basic_type_list->length(); ++i) {
        deopt_bundle->locals->append(locals_basic_type_list->at(i));
    }
    for (int i = 0; i < expressions_basic_type_list->length(); ++i) {
        deopt_bundle->expression_stacks->append(expressions_basic_type_list->at(i));
    }
}

// M4.1: locate the DeoptBundle recorded for `statepoint_id`, or NULL.
// Linear scan mirrors the existing pattern used by the parent->child walk in
// generate_safepoint_and_describe_scope (line ~727); the array is bounded by
// the number of IR call sites in the compiled method so a b-tree would be
// premature optimisation.
DeoptBundle* YuhuDebugInformationRecorder::lookup_deopt_bundle(uint64_t statepoint_id) {
    int index = _deopt_bundles->find(&statepoint_id, [](void* token, DeoptBundle* entry) -> bool {
        return *((uint64_t*)token) == entry->statepoint_id;
    });
    return (index == -1) ? NULL : _deopt_bundles->at(index);
}

// M4.1: EA runs after IR emission, so every participating call site already
// has a DeoptBundle from register_deopt_bundle.  Sites without a bundle
// (leaf_call, unwind_call) or with no scalarized fields reaching them are
// silently skipped by the caller.  `fields` entries are copied into the
// arena so EA may reuse its local GrowableArray across candidates.
void YuhuDebugInformationRecorder::attach_mirror_fields(uint64_t statepoint_id, int object_index,
                                                        GrowableArray<MirrorFieldInfo*>* fields) {
    if (fields == NULL || fields->length() == 0) {
        return;
    }
    DeoptBundle* bundle = lookup_deopt_bundle(statepoint_id);
    if (bundle == NULL) {
        // Call site is not deopt-capable (leaf_call / unwind_call): EA did not
        // attach a bundle to it, so nothing to record here.  The pre-check on
        // bundle existence in EA already filters these out; this guard only
        // fires if the two sites disagree, which would be a bug.
        return;
    }
    if (bundle->mirror_fields == NULL) {
        bundle->mirror_fields = new (_arena) GrowableArray<MirrorFieldInfo*>(_arena, 4, 0, (MirrorFieldInfo*)NULL);
    }

    // M4.3: one group of descriptors per (site, scalar object), no more.
    //
    // EA step 8 iterates every statepoint-tagged instruction of the function
    // once per candidate, and distinct instructions may share a statepoint id
    // (LLVM inlining merges builder-assigned ids; observed on
    // exprStackAcrossCall: 14 gc.statepoint calls over 9 distinct ids, the
    // safepoint-poll id appearing on 5 instructions).  Both the id-keyed side
    // table and the per-record Locations array must therefore agree on ONE
    // group per candidate: appending per instruction made mirror_count a
    // multiple of the mirror entries of any single record, which tripped
    //   assert(total_deopt >= mirror_count && ...)
    // in generate_safepoint_and_describe_scope and, in a product build, would
    // have shifted mirror_start into the frame-state part of the deopt section
    // -- i.e. ObjectValue fields read from unrelated Locations.
    int group_start = -1, group_len = 0;
    for (int i = 0; i < bundle->mirror_fields->length(); ++i) {
        if (bundle->mirror_fields->at(i)->object_index == object_index) {
            if (group_start < 0) {
                group_start = i;
            }
            group_len++;
        }
    }
    if (group_start >= 0) {
        // Repeat attach for this candidate: it must describe the very same
        // field list (EA derives FieldList once per candidate, so a difference
        // means two genuinely different objects collapsed onto one id).
        assert(group_len == fields->length()
                   && "duplicate statepoint id recorded differently-sized mirror groups",
               "mirror group size must match on re-attach");
        for (int i = 0; i < group_len && i < fields->length(); ++i) {
            const MirrorFieldInfo* have = bundle->mirror_fields->at(group_start + i);
            const MirrorFieldInfo* want = fields->at(i);
            assert(have->field_offset == want->field_offset
                       && have->basic_type == want->basic_type
                       && "duplicate statepoint id recorded different mirror fields",
                   "mirror field descriptors must match on re-attach");
        }
        (void) group_start;
        return;
    }

    for (int i = 0; i < fields->length(); ++i) {
        MirrorFieldInfo* src = fields->at(i);
        assert(src->object_index == object_index
                   && "mirror field list mixes object indices",
               "attach_mirror_fields takes one candidate's fields at a time");
        // Groups stay contiguous and in EA's candidate order, which is also the
        // order appendDeoptBundle emitted the values in, so the position inside
        // the flat slice is simply the current tail.
        bundle->mirror_fields->append(new (_arena) MirrorFieldInfo(object_index, src->field_offset,
                                                                  src->basic_type,
                                                                  bundle->mirror_fields->length()));
    }
}

// M4.2: append a klass mirror to the per-compile pool and return its index.
// The frontend (do_new) embeds the returned index in the `!yuhu.new` MDNode
// as a ConstantInt operand.  Because LLVM's Instruction::clone() copies the
// full metadata list, any pass that clones the anchor (AlwaysInliner for
// inlined-internal allocs, LoopUnroll, LoopRotate) carries the index
// forward automatically.  RAUW-replaced anchors drop the metadata and EA
// simply never sees them, which is the safe-fallback case.
int YuhuDebugInformationRecorder::register_klass_mirror(jobject klass_mirror) {
    _klass_pool->append(klass_mirror);
    return _klass_pool->length() - 1;
}

// M4.2: decode a pool index back to its jobject mirror.  Returns NULL when
// the index is out of range (defensive: EA skips ObjectValue build then).
jobject YuhuDebugInformationRecorder::lookup_klass_mirror(int pool_idx) {
    if (_klass_pool == NULL || pool_idx < 0 || pool_idx >= _klass_pool->length()) {
        return NULL;
    }
    return _klass_pool->at(pool_idx);
}

// M4.3: scope pool.  Same clone-survival rationale as the klass pool: only a
// small integer can travel inside instruction metadata, and the scope of an
// anchor's frame home is needed much later, when the inline chain is walked.
// Dedup on the wrapper pointer so repeated stamps of one scope share an index;
// describe-time matching deliberately does NOT rely on wrapper identity (two
// YuhuInlineNodeOrMethod wrappers can name the same tree node), it goes through
// yuhu_scope_key() below.
int YuhuDebugInformationRecorder::register_scope_mirror(YuhuInlineNodeOrMethod* scope) {
    if (scope == NULL) return -1;
    for (int i = 0; i < _scope_pool->length(); ++i) {
        if (_scope_pool->at(i) == scope) return i;
    }
    _scope_pool->append(scope);
    return _scope_pool->length() - 1;
}

YuhuInlineNodeOrMethod* YuhuDebugInformationRecorder::lookup_scope_mirror(int pool_idx) {
    if (_scope_pool == NULL || pool_idx < 0 || pool_idx >= _scope_pool->length()) {
        return NULL;
    }
    return _scope_pool->at(pool_idx);
}

// M4.3: the identity of a scope as it can be compared across the recorder's
// two views.  A Path-B inlinee gets a fresh YuhuInlineNodeOrMethod wrapper per
// function (see YuhuFunction::build_inlinee) but always around the SAME
// YuhuInlineNode of the inline tree, and the inline chain is built from those
// tree nodes; the top-level/Path-A shapes wrap a bare ciMethod.  Reduce both
// to the underlying tree node / method pointer.
static void* yuhu_scope_key(YuhuInlineNodeOrMethod* node) {
    if (node == NULL) return NULL;
    return node->is_inline_node()
               ? (void*)node->as_inline_node()
               : (void*)node->as_method();
}

// M4.3: append one (i32 slot, i32 scope-pool index) pair to an anchor's home
// tag.  The tag is a flat pair LIST because a scalar-replaced anchor can have
// several frame homes -- `astore` in the outer method AND the receiver or an
// argument of an inlined callee -- and EA step 6 nullifies every one of those
// spill stores, so describe_scope must graft the ObjectValue onto all of them.
// Re-stamping an existing pair is a no-op: the same bytecode `astore` can be
// replayed by unrolling / block duplication, and the list must not grow.
static void append_anchor_home(llvm::Instruction* inst, const char* tag,
                               int slot_index, int scope_index) {
    llvm::LLVMContext &ctx = inst->getContext();
    llvm::SmallVector<llvm::Metadata *, 8> ops;
    if (llvm::MDNode *old = inst->getMetadata(tag)) {
        for (unsigned i = 0; i < old->getNumOperands(); ++i) {
            llvm::Metadata *op = old->getOperand(i);
            if (op == NULL) return;  // stale/unresolved node: do not extend
            ops.push_back(op);
        }
        for (unsigned i = 0; i + 1 < ops.size(); i += 2) {
            auto *ca = llvm::dyn_cast_or_null<llvm::ConstantAsMetadata>(ops[i]);
            auto *cb = llvm::dyn_cast_or_null<llvm::ConstantAsMetadata>(ops[i + 1]);
            if (ca == nullptr || cb == nullptr) continue;
            auto *sa = llvm::dyn_cast<llvm::ConstantInt>(ca->getValue());
            auto *sb = llvm::dyn_cast<llvm::ConstantInt>(cb->getValue());
            if (sa == NULL || sb == NULL) continue;
            if ((int)sa->getSExtValue() == slot_index
                && (int)sb->getSExtValue() == scope_index) {
                return;  // this home is already recorded
            }
        }
    }
    ops.push_back(llvm::ConstantAsMetadata::get(llvm::ConstantInt::getSigned(
        llvm::Type::getInt32Ty(ctx), slot_index)));
    ops.push_back(llvm::ConstantAsMetadata::get(llvm::ConstantInt::getSigned(
        llvm::Type::getInt32Ty(ctx), scope_index)));
    inst->setMetadata(tag, llvm::MDNode::get(ctx, ops));
}

// M4.2: stamp the anchor instruction's `!yuhu.astore_slot` metadata so that
// LLVM's Instruction::clone() carries the slot index across AlwaysInliner and
// friends that CLONE the anchor (inlined-internal allocs, the unroller,
// LoopRotate's block duplication).  RAUW-replaced anchors drop the metadata;
// EA then simply never sees them and skips the candidate, which is the safe
// fallback.
//
// M4.3: the tag now holds (slot, scope) PAIRS -- see append_anchor_home -- and
// `scope` is the block's own YuhuInlineNodeOrMethod, i.e. the scope whose
// locals band slot_index indexes into.
void YuhuDebugInformationRecorder::record_anchor_slot(void* anchor_value, int slot_index,
                                                      YuhuInlineNodeOrMethod* scope) {
    if (anchor_value == NULL) return;
    llvm::Instruction *inst = llvm::dyn_cast<llvm::Instruction>((llvm::Value*)anchor_value);
    if (inst == NULL) return;
    if (inst->getMetadata("yuhu.new") == NULL) return;
    append_anchor_home(inst, "yuhu.astore_slot", slot_index,
                       register_scope_mirror(scope));
}

// M4.2 (scenario 11): parallel to record_anchor_slot but writes the
// `!yuhu.astack_slot` tag.  Called when an anchor is bound as an argument (or
// receiver) of an inlined callee.  That path bypasses YuhuBlock::set_local, so
// without this stamp EA step 8 would see no binding for the anchor and skip
// attach_scalar_object, leaving the inlinee's receiver slot null after deopt
// (NPE on the first field access).
//
// M4.3: `scope` is the CALLEE's node because slot_index is the callee's local
// index, and EA no longer prefers astore over astack: both homes are recorded
// and both get the ObjectValue grafted, because step 6 nullified both spills.
void YuhuDebugInformationRecorder::record_anchor_stack_slot(void* anchor_value, int slot_index,
                                                            YuhuInlineNodeOrMethod* scope) {
    if (anchor_value == NULL) return;
    llvm::Instruction *inst = llvm::dyn_cast<llvm::Instruction>((llvm::Value*)anchor_value);
    if (inst == NULL) return;
    if (inst->getMetadata("yuhu.new") == NULL) return;
    append_anchor_home(inst, "yuhu.astack_slot", slot_index,
                       register_scope_mirror(scope));
}

// M4.1: attach ScalarObjectInfo to the DeoptBundle at statepoint_id.
//
// M4.3: idempotent per object_index for the same reason as attach_mirror_fields
// (several llvm::CallInsts can share one statepoint id, and EA visits each of
// them per candidate).  Without the guard, a bundle collected two ScalarObjectInfo
// entries for ONE object and describe_scope appended two ObjectValues for it,
// doubling the pool and mis-mapping the slot -> ObjectValue substitution.
void YuhuDebugInformationRecorder::attach_scalar_object(uint64_t statepoint_id, int object_index,
                                                        jobject klass_mirror, int slot_index,
                                                        uint8_t slot_kind,
                                                        GrowableArray<ScalarSlotBinding*>* bindings) {
    DeoptBundle* bundle = lookup_deopt_bundle(statepoint_id);
    if (bundle == NULL) return;
    if (bundle->scalar_objects == NULL) {
        bundle->scalar_objects = new (_arena) GrowableArray<ScalarObjectInfo*>(_arena, 2, 0, (ScalarObjectInfo*)NULL);
    }
    GrowableArray<ScalarSlotBinding*>* copied = NULL;
    if (bindings != NULL && bindings->length() > 0) {
        copied = new (_arena) GrowableArray<ScalarSlotBinding*>(_arena, bindings->length(), 0,
                                                                (ScalarSlotBinding*)NULL);
        for (int i = 0; i < bindings->length(); ++i) {
            ScalarSlotBinding* b = bindings->at(i);
            copied->append(new (_arena) ScalarSlotBinding(b->slot_index, b->slot_kind,
                                                          b->scope_index));
        }
    }
    for (int i = 0; i < bundle->scalar_objects->length(); ++i) {
        ScalarObjectInfo* have = bundle->scalar_objects->at(i);
        if (have->object_index != object_index) continue;
        bool same_bindings = (have->bindings == NULL && copied == NULL)
                             || (have->bindings != NULL && copied != NULL
                                 && have->bindings->length() == copied->length());
        if (same_bindings && have->bindings != NULL) {
            for (int b = 0; b < copied->length() && same_bindings; ++b) {
                same_bindings = have->bindings->at(b)->slot_index == copied->at(b)->slot_index
                                && have->bindings->at(b)->slot_kind == copied->at(b)->slot_kind
                                && have->bindings->at(b)->scope_index == copied->at(b)->scope_index;
            }
        }
        assert(have->klass_mirror == klass_mirror
                   && have->slot_index == slot_index
                   && have->slot_kind == slot_kind
                   && same_bindings
                   && "duplicate statepoint id recorded a different scalar object",
               "scalar object re-attach must be identical");
        return;
    }
    bundle->scalar_objects->append(new (_arena) ScalarObjectInfo(object_index, klass_mirror,
                                                                slot_index, slot_kind, copied));
}

void YuhuDebugInformationRecorder::register_global_var(uint64_t unique_id, GlobalVarType global_var_type, uint64_t target_value, jobject jobj) {
    int index = _global_var_entries->find(&unique_id, [](void* token, GlobalVarEntry* entry) -> bool {
        return *((uint64_t*)token) == entry->unique_id;
    });
    // skip registration if already exists
    if (index != -1) {
        return;
    }
    auto global_var_entry = new (_arena) GlobalVarEntry();
    global_var_entry->unique_id = unique_id;
    global_var_entry->global_var_type = global_var_type;
    global_var_entry->target_value = target_value;
    global_var_entry->oop = jobj;
    _global_var_entries->append(global_var_entry);
}

void YuhuDebugInformationRecorder::register_symbol(uint64_t addr, uint64_t start, uint64_t end, SectionType section_type) {
    int index = _symbol_entries->find(&addr, [](void* token, SymbolEntry* entry) -> bool {
        return *((uint32_t*)token) == entry->addr;
    });
    if (index == -1) {
        auto symbol_entry = new (_arena) SymbolEntry();
        symbol_entry->addr = addr;
        symbol_entry->start = start;
        symbol_entry->end = end;
        symbol_entry->section_type = section_type;
        _symbol_entries->append(symbol_entry);
    }
}

void YuhuDebugInformationRecorder::register_symbol_fixup(uint64_t word_addr, uint64_t target_addr, int64_t addend, SymbolFixupKind kind) {
    SymbolEntry* symbol_entry = NULL;
    for (int i = 0; i < _symbol_entries->length(); ++i) {
        SymbolEntry* entry = _symbol_entries->at(i);
        if (word_addr >= entry->start && word_addr < entry->end) {
            symbol_entry = entry;
            break;
        }
    }
    assert(symbol_entry != NULL, "interior fixup must belong to a registered symbol");
    if (symbol_entry == NULL) {
        return;
    }
    if (symbol_entry->fixups == NULL) {
        symbol_entry->fixups = new (_arena) GrowableArray<SymbolFixup*>(_arena, 4, 0, (SymbolFixup*)NULL);
    }
    // adrp-style edges can produce two edges for one word; record it once
    for (int i = 0; i < symbol_entry->fixups->length(); ++i) {
        if (symbol_entry->fixups->at(i)->word_addr == word_addr) {
            return;
        }
    }
    auto fixup = new (_arena) SymbolFixup();
    fixup->word_addr = word_addr;
    fixup->target_addr = target_addr;
    fixup->addend = addend;
    fixup->kind = kind;
    symbol_entry->fixups->append(fixup);
}

void YuhuDebugInformationRecorder::register_edge(uint32_t offset, EdgeTargetType edge_target_type, uint64_t target_address) {
    int index = _edge_entries->find(&offset, [](void* token, EdgeEntry* entry) -> bool {
        return *((uint64_t*)token) == entry->offset;
    });
    // skip registration if already exists
    if (index != -1) {
        return;
    }
    auto edge_entry = new (_arena) EdgeEntry();
    edge_entry->offset = offset;
    edge_entry->edge_target_type = edge_target_type;
    edge_entry->target_address = target_address;
    _edge_entries->append(edge_entry);
}

void YuhuDebugInformationRecorder::register_frame_layout_frame_fields(uint64_t statepoint_id, YuhuInlineNodeOrMethod* node_method,
                                                                      int header_words, int monitor_words, int stack_words, int locals_words, int extended_frame_words) {
    int index = _frame_layout_entries->find(&statepoint_id, [](void* token, FrameLayoutEntry* entry) -> bool {
        return *((uint64_t*)token) == entry->statepoint_id;
    });
    // skip registration if already exists
    if (index != -1) {
#ifdef ASSERT
        FrameLayoutEntry* prev = _frame_layout_entries->at(index);
        bool diff = (prev->header_words != header_words) ||
                    (prev->monitor_words != monitor_words) ||
                    (prev->stack_words != stack_words) ||
                    (prev->locals_words != locals_words) ||
                    (prev->extended_frame_words != extended_frame_words) ||
                    !yuhu_same_inline_site(prev->inline_node_or_method, node_method);
        if (diff) {
            tty->print_cr("[YuhuIdCollision][frame_layout] func='%s' duplicate statepoint_id=" UINT64_FORMAT
                          " but frame layout differs:", _mangled_func_name.c_str(), statepoint_id);
            tty->print("    winner: header=%d monitor=%d stack=%d locals=%d ext=%d ",
                       prev->header_words, prev->monitor_words, prev->stack_words, prev->locals_words, prev->extended_frame_words);
            yuhu_dump_inline_site("site", prev->inline_node_or_method); tty->cr();
            tty->print("    dup:    header=%d monitor=%d stack=%d locals=%d ext=%d ",
                       header_words, monitor_words, stack_words, locals_words, extended_frame_words);
            yuhu_dump_inline_site("site", node_method); tty->cr();
        }
        assert(!diff, "statepoint_id collision with differing frame layout (wrong winner under loop reordering) - see [YuhuIdCollision]");
#endif
        return;
    }
    auto frame_layout_entry = new (_arena) FrameLayoutEntry();
    frame_layout_entry->statepoint_id = statepoint_id;
    frame_layout_entry->inline_node_or_method = node_method;
    frame_layout_entry->header_words = header_words;
    frame_layout_entry->monitor_words = monitor_words;
    frame_layout_entry->stack_words = stack_words;
    frame_layout_entry->locals_words = locals_words;
    frame_layout_entry->extended_frame_words = extended_frame_words;
    _frame_layout_entries->append(frame_layout_entry);
}

void YuhuDebugInformationRecorder::register_prologue_fields(int total_frame_size_in_bytes, int num_of_prologue_registers) {
    _total_frame_size_in_bytes = total_frame_size_in_bytes;
    _num_of_prologue_registers = num_of_prologue_registers;
}

void YuhuDebugInformationRecorder::register_frame_layout_stack_map_fields(uint64_t statepoint_id, int extended_frame_reg_num, int extended_frame_kind, int extended_frame_offset) {
    int index = _frame_layout_entries->find(&statepoint_id, [](void* token, FrameLayoutEntry* entry) -> bool {
        return *((uint64_t*)token) == entry->statepoint_id;
    });
    // skip registration if doesn't exist
    if (index == -1) {
        return;
    }
    auto frame_layout_entry = _frame_layout_entries->at(index);
    frame_layout_entry->extended_frame_reg_num = extended_frame_reg_num;
    frame_layout_entry->extended_frame_kind = extended_frame_kind;
    frame_layout_entry->extended_frame_offset = extended_frame_offset;
}

// RS4GC doesn't include monitor objects in stack map, need to handle it manually
// a normal yuhu frame layout should be like:
/*
    0x16f7ea3f0: 0x0000000000000003 0x00000000d8001c5a - spill area
    0x16f7ea400: 0x00000006c000e280 0x0000000100000001 - spill area
    0x16f7ea410: 0x0000000102b50b40 0x000000012680c800 - spill area
    0x16f7ea420: 0x000000076ad73c30 0x000000076ad73c20 - spill area
    0x16f7ea430: 0x000000076ad744d8 0x000000076ad73c40 - spill area
    0x16f7ea440: 0x00000006c000e280 0x000000076ad73c30 - spill area
    0x16f7ea450: 0x000000076ad73c20 0x0000000000000001 - spill area
    0x16f7ea460: 0x00000006c000e308 0x0000000000000031 - expression stack (extra for method handle) / expression stack [0] (top)
    0x16f7ea470: 0x00000001bd5b7dde 0x000000076ad744d8 - expression stack [1] / expression stack [2] (physically 1 has T_LONG and 2 has T_LONG2, virtually it is opposite)
    0x16f7ea480: 0x00000006c000f660 0x00000006c000e2d0 - expression stack [3] / expression stack [4] (bottom)
    0x16f7ea490: 0x0000000000000005 0x000000076ad73c30 - monitor [1] header / monitor [1] object (newest at lower address with large index)
    0x16f7ea4a0: 0x0000000000000005 0x000000076ad73c20 - monitor [0] header / monitor [0] object
    0x16f7ea4b0: 0x0000000000000000 0x0000000102b50b40 - oop tmp / method slot
    0x16f7ea4c0: 0x000000016f7ea3f0 0x00000000dead00c0 - final sp / return slot
    0x16f7ea4d0: 0x00000000deadbeef 0x000000016f7ea5a0 - frame marker / fp
    0x16f7ea4e0: 0x0000000000000000 0x00000000dead00c0 - local [18] / local [17]
    0x16f7ea4f0: 0x000000016f7ea5c0 0x000000076ad744d8 - local [16] / local [15]
    0x16f7ea500: 0x0000000000016006 0x000000076ad73c30 - local [14] / local [13]
    0x16f7ea510: 0x00000001bd5b7dde 0x0000000130804f6c - local [12] / local [11]
    0x16f7ea520: 0x000000060000012c 0x000000076ad73c20 - local [10] / local [9]
    0x16f7ea530: 0x000000076ad73c40 0x00000006c000e280 - local [8] / local [7]
    0x16f7ea540: 0x00000000deadbeef 0x0000000000000000 - local [6] / local [5] (physically 6 has T_LONG and 5 has T_LONG2, virtually it is opposite)
    0x16f7ea550: 0x00000001000000c8 0x0000000100000064 - local [4] / local [3]
    0x16f7ea560: 0x000000076ad73c30 0x000000076ad73c20 - local [2] / local [1]
    0x16f7ea570: 0x0000000100000001 0x000000076ad73c30 - local [0] / padding
    0x16f7ea580: 0x0000000000000000 0x000000010c345060 - x0 slot / padding (x0 saves 8th int-like argument)
    0x16f7ea590: 0x0000000000000003 0x00000000dead0048 - prologue x20 / x19
    0x16f7ea5a0: 0x000000016f7ea5c0 0x00000001308185ec - prologue x29 / x30
 */
// for caller inlines callees, eg:
//
//     static long run(int lo, int hi) {
//        long acc = 0;
//        for (int x = lo; x <= hi; x++) {
//            acc += signAdd(x);
//            acc += choose(x, hi - x);
//            acc += clamp(x);
//        }
//        return acc;
//    }
// an inlined yuhu frame layout should be like:
/*
    0x16b59e540: 0x0000000500000000 0x0000000100000032 - spill area
    0x16b59e550: 0x000000056b59e5e0 0x000000000000001c - spill area
    0x16b59e560: 0x0000005600000005 0x000000016b59e680 - spill area
    0x16b59e570: 0x0000000106d0c718 0x0000000138816800 - spill area
    ------ method run [topmost frame layout] ------
    0x16b59e580: 0x000000016b59e650 0x000000013c899da0 - expression stack [0] (top) / expression stack [1]
    0x16b59e590: 0x000000013c87a1d0 0x0000000100000000 - expression stack [2] / expression stack [3]
    0x16b59e5a0: 0x000000016b59e690 0x000000016b59e650 - expression stack [4] / expression stack [5] (bottom)
    0x16b59e5b0: 0x000000011047ef58 0x0000000106d0c718 - oop tmp / method slot
    0x16b59e5c0: 0x000000016b59e540 0x0000000138816800 - final sp / return slot
    0x16b59e5d0: 0x00000000deadbabe 0x000000016b59e680 - frame marker / fp
    0x16b59e5e0: 0x00000001ffffffdc 0x000000000000001c - local [4] / local [3]
    0x16b59e5f0: 0x000000013c899da0 0x0000000100000032 - local [2] / local [1]
    0x16b59e600: 0x00000001ffffffce 0x0000600003134ab8 - local [0] / x0 slot
    ------ method signAdd [reused frame layout] ------
    0x16b59e610: 0x0000000000000000 0x000000016b59e600 - expression stack [0] (top) / expression stack [1]
    0x16b59e620: 0x000000016b59e690 0x000000013c87c688 - expression stack [2] (bottom) / oop tmp
    0x16b59e630: 0x0000000100000057 0x00000001ffffffdb - method slot / final sp
    0x16b59e640: 0x000000000000001b 0x00000000ffffffdb - return slot / frame marker
    0x16b59e650: 0x000000016b59e650 0x0000000106d0c6dd - fp / local [0]
    0x16b59e660: 0x000000016b59e6c8 0x0000000106d0ca40 - padding
    0x16b59e670: 0x000000016b59e690 0x000000013c817590 - prologue x20 / x19
    0x16b59e680: 0x000000016b59e710 0x000000013c87c7a0 - prologue x29 / x30
    ------ method choose [reused frame layout] ------
    0x16b59e610: 0x0000000000000000 0x000000016b59e600 - expression stack [0] (top) / expression stack [1]
    0x16b59e620: 0x000000016b59e690 0x000000013c87c688 - expression stack [2] (bottom) / oop tmp
    0x16b59e630: 0x0000000100000057 0x00000001ffffffdb - method slot / final sp
    0x16b59e640: 0x000000000000001b 0x00000000ffffffdb - return slot / frame marker
    0x16b59e650: 0x000000016b59e650 0x0000000106d0c6dd - fp / local [1]
    0x16b59e660: 0x000000016b59e6c8 0x0000000106d0ca40 - local [0] / padding
    0x16b59e670: 0x000000016b59e690 0x000000013c817590 - prologue x20 / x19
    0x16b59e680: 0x000000016b59e710 0x000000013c87c7a0 - prologue x29 / x30
    ------ method clamp [reused frame layout] ------
    0x16b59e610: 0x0000000000000000 0x000000016b59e600 - expression stack [0] (top) / expression stack [1]
    0x16b59e620: 0x000000016b59e690 0x000000013c87c688 - expression stack [2] (bottom) / oop tmp
    0x16b59e630: 0x0000000100000057 0x00000001ffffffdb - method slot / final sp
    0x16b59e640: 0x000000000000001b 0x00000000ffffffdb - return slot / frame marker
    0x16b59e650: 0x000000016b59e650 0x0000000106d0c6dd - fp / local [0]
    0x16b59e660: 0x000000016b59e6c8 0x0000000106d0ca40 - padding
    0x16b59e670: 0x000000016b59e690 0x000000013c817590 - prologue x20 / x19
    0x16b59e680: 0x000000016b59e710 0x000000013c87c7a0 - prologue x29 / x30
 */
// btw,
// an interpreter layout should be like:
/*
    x22 = 0x0000000107736348
    x24 = 0x000000016b580c18
    x26 = 0x0000000107005c88
    x12 = 0x000000010707f9c0
    sp = 0x000000016b580b20
    x20 = 0x000000016b580b40

    0x16b580b20: 0x000000016b580b30 0x0000000148072ba8
    0x16b580b30: 0x000000016b580bb0 0x000000014807fa90
    0x16b580b40: 0x00000006c02f72e8 0xdeaddeaf00000009 - / expression stack [4] (top)
    0x16b580b50: 0x000000076aceb8b8 0xdeaddeaf32641199 - expression stack [3] / expression stack [2]
    0x16b580b60: 0x000000076b4e1688 0x00000006c0344020 - expression stack [1] / expression stack [0] (bottom)
    0x16b580b70: 0x000000016b580b70 0x0000000107004de0 - initial sp / byte code pointer
    0x16b580b80: 0x000000016b580c18 0x0000000107005c88 - locals pointer / constant pool cache
    0x16b580b90: 0x0000000107736348 0x0000000107004ef0 - method data / method
    0x16b580ba0: 0x0000000000000000 0x000000016b580c00 - last_esp / sender_sp
    0x16b580bb0: 0x000000016b580c80 0x000000014807cca8 - prologue x29 / x30
    0x16b580bc0: 0x0000000000000000 0x0000000000000000 - local [11] / local [10]
    0x16b580bd0: 0x0000000000000000 0x0000000000000000 - local [9] / local [8]
    0x16b580be0: 0x0000000000000000 0x000000076aceb8b8 - local [7] / local [6]
    0x16b580bf0: 0xdeaddeaf00000009 0xdeaddeaf00000001 - local [5] / local [4]

    0x16b580c00: 0x000000076b4e16e8 0x000000076b4e1688 - arg [3] / arg [2]
    0x16b580c10: 0xdeaddeaf32641199 0x00000006c0344020 - arg [1] / arg [0]
 */
void YuhuDebugInformationRecorder::generate_safepoint_and_describe_scope(DebugInformationRecorder* real_recorder,
                                                                         int plus_offset,
                                                                         int frame_size) {
    using StackMapParser = llvm::StackMapParser<llvm::endianness::little>;
    GrowableArray<uint32_t> processed_instruction_offsets;
    GrowableArray<CallSiteInstructionHolder> call_site_instruction_holder_list;
    for (int i = 0; i < _call_site_entries->length(); ++i) {
        CallSiteEntry* call_site = _call_site_entries->at(i);

        for (int j = 0; j < _stack_map_entries->length(); ++j) {
            StackMapEntry* stack_map = _stack_map_entries->at(j);
            assert(stack_map->statepoint_id != 0, "statepoint id should exist");
            if (call_site->statepoint_id == stack_map->statepoint_id) {
                // 1. unwind/leaf call is also matched here, but they are filtered out in later check
                // 2. inlinee call is skipped
                call_site_instruction_holder_list.append(CallSiteInstructionHolder(call_site, stack_map)); // multiple stack map may match here
            }
        }
        // some call site may be eliminated from final machine code, so those call site won't be processed
    }

    // sort by instruction offset, oopmap should be registered in ascending order
    call_site_instruction_holder_list.sort([](CallSiteInstructionHolder* a, CallSiteInstructionHolder* b) -> int {
        if ((*a).instruction_offset() < (*b).instruction_offset()) return -1;
        if ((*a).instruction_offset() > (*b).instruction_offset()) return 1;
        return 0;
    });

    for (int i = 0; i < call_site_instruction_holder_list.length(); ++i) {
        CallSiteInstructionHolder holder = call_site_instruction_holder_list.at(i);
        CallSiteEntry* call_site_entry = holder.call_site_entry;
        YuhuInlineNodeOrMethod* inline_node_or_method = call_site_entry->inline_node_or_method;

        uint64_t return_pc_offset = holder.instruction_offset();

        // multiple call targets may use same blr, so skip processed return pc offset
        if (processed_instruction_offsets.contains(return_pc_offset)) {
            if (inline_node_or_method->is_inline_node()) {
                // same pc offset should belong to same method, usually this should not happen, just in case
                YuhuInlineNodeOrMethod* prev_inline_node_or_method = call_site_instruction_holder_list.at(i-1).call_site_entry->inline_node_or_method;
                assert(inline_node_or_method->target() == prev_inline_node_or_method->target(), "usually methods should be the same");
            }
            continue;
        }

        // since safepoint poll call is after stack frame is setup and arguments are copied,
        // the 9th, 10th arguments before current stack frame need no GC support
        int arg_count = 0;
        auto *oopmap = new OopMap(YuhuStack::oopmap_slot_munge(frame_size),
                                  YuhuStack::oopmap_slot_munge(arg_count));

        if (call_site_entry->call_site_type == CallSiteType::safepoint_poll ||
            call_site_entry->call_site_type == CallSiteType::vm_call ||
            call_site_entry->call_site_type == CallSiteType::java_call ||
            call_site_entry->call_site_type == CallSiteType::deopt_call) {
            assert(contains_stack_map_instruction_offset(return_pc_offset), "Call site should contain stack map");

            if (YuhuTraceOffset) {
                tty->print_cr("Yuhu: Found stack map site by return pc offset=%d", return_pc_offset);
            }

            // add plus_offset to get offset in code cache
            int pc_offset = return_pc_offset + plus_offset;

            // first, process gc-live oops
            GrowableArray<int32_t> processed_stack_offsets;
            GrowableArray<uint32_t> processed_register_nums;

            StackMapEntry* stack_map_entry = holder.stack_map_entry;

            // M4.1 partition: EA step 8 attached M mirror values as LLVM "deopt"
            // operand bundle entries on every deopt-capable call site.  RS4GC
            // M4.2 correction (verified against llvm/lib/CodeGen/StackMaps.cpp
            // parseStatepointOpers at lines 416-483 in LLVM 20.1.5): for a
            // STATEPOINT record the flat Location array is laid out as:
            //   [0] CC   (call address; may be implicit or a Constant)
            //   [1] Flags
            //   [2] NumDeopts  (the count is stored in the entry's Offset, which
            //                    is surfaced as StackMapLocation.constant when
            //                    Kind==Constant)
            //   [3 .. 3+TotalDeopt-1]  deopt operand bundle entries, i.e.
            //                            [frame-state args 0..N_old-1][M mirrors]
            //   [3+TotalDeopt ..]      gc base/derived pairs, then gc allocas.
            //
            // EA's appendDeoptBundle in yuhuEscapeAnalysis.cpp merges the pre-
            // existing frame-state inputs with the M mirror values into one
            // bundle, so the M mirror entries sit at the TAIL of the deopt
            // section (positions [3+TotalDeopt-M, 3+TotalDeopt-1]).  They hold
            // primitive field values (i32/i64 SSA), not oop references, so the
            // OopMap set_oop loop must skip them or we over-claim non-oop
            // registers/slots as GC roots.
            //
            // The bundle used here is the INNERMOST one for this call site:
            // stack_map_entry was parsed from call_site_entry->statepoint_id,
            // which belongs to chain[0] (frame_holder_chain_list is built
            // child-to-parent).  Ancestor bundles reached via
            // frame_holder_chain_list are described later; EA attaches mirror
            // values only to the site's own (innermost) bundle.
            DeoptBundle* this_bundle = lookup_deopt_bundle(call_site_entry->statepoint_id);
            int mirror_count = (this_bundle != NULL && this_bundle->mirror_fields != NULL)
                                   ? this_bundle->mirror_fields->length() : 0;

            // Read TotalDeopt from the header entry (position 2).  Guard for
            // the degenerate case where the record has fewer than 3 entries
            // (a STACKMAP-only site with no statepoint header, which should
            // not reach this code path but be defensive).
            int total_deopt = 0;
            if (stack_map_entry->locations != NULL && stack_map_entry->locations->length() >= 3) {
                StackMapLocation* hdr = stack_map_entry->locations->at(2);
                // Kind 4 == Constant in StackMapParser::LocationKind.
                if (hdr != NULL && hdr->kind ==
                        static_cast<uint8_t>(StackMapParser::LocationKind::Constant)) {
                    total_deopt = (int)hdr->constant;
                }
            }
            int deopt_section_start = 3;
            int gc_live_start = deopt_section_start + total_deopt;
            int mirror_start = gc_live_start - mirror_count;

            // m41e2 / m42 verifier: total Locations must cover the whole deopt
            // section AND the mirror slice must fit inside it.  A mismatch here
            // means either (a) EA attached values that SROA / dead-call
            // elimination dropped without removing them from the side table,
            // (b) a statepoint-id collision caused attach on two sites but only
            // one registration, or (c) the header parse is off.  All three must
            // fail loudly so the stackmap partition remains trustworthy.
            if (mirror_count > 0) {
                assert(stack_map_entry->locations != NULL
                           && total_deopt >= mirror_count
                           && stack_map_entry->locations->length() >= gc_live_start,
                       "M4.2: stackmap deopt section shorter than mirror field count");
                if (YuhuTraceOffset && YuhuStackMapFile != NULL) {
                    YUHU_STACK_MAP_LOG("[StackMap] statepoint=%llu locations=%d total_deopt=%d mirror_count=%d mirror_start=%d gc_live_start=%d",
                                       (unsigned long long)call_site_entry->statepoint_id,
                                       stack_map_entry->locations ? stack_map_entry->locations->length() : 0,
                                       total_deopt, mirror_count, mirror_start, gc_live_start);
                }
            }

            for (int j = gc_live_start; j < stack_map_entry->locations->length(); ++j) {
                uint8_t kind = stack_map_entry->locations->at(j)->kind;
                if (kind == static_cast<uint8_t>(StackMapParser::LocationKind::Direct)) {
                    uint32_t reg_num = stack_map_entry->locations->at(j)->reg_num;
                    // Usually it should be sp register, sometimes it uses fp register,
                    // but don't know when, assume it is always sp register
                    assert(reg_num == 31, "Should be sp register");
                    // offset in bytes
                    int32_t offset_in_bytes = stack_map_entry->locations->at(j)->offset;
                    if (processed_stack_offsets.contains(offset_in_bytes)) {
                        continue;
                    }
                    processed_stack_offsets.append(offset_in_bytes);
                    oopmap->set_oop(YuhuStack::slot2reg(offset_in_bytes >> LogBytesPerWord));
                } else if (kind == static_cast<uint8_t>(StackMapParser::LocationKind::Register)) {
                    uint32_t reg_num = stack_map_entry->locations->at(j)->reg_num;
                    if (processed_register_nums.contains(reg_num)) {
                        continue;
                    }
                    processed_register_nums.append(reg_num);
                    oopmap->set_oop(VMRegImpl::as_VMReg(reg_num << 1));
                } else if (kind == static_cast<uint8_t>(StackMapParser::LocationKind::Indirect)) {
                    uint32_t reg_num = stack_map_entry->locations->at(j)->reg_num;
                    assert(reg_num == 31, "Should be sp register");
                    // offset in bytes
                    int32_t offset_in_bytes = stack_map_entry->locations->at(j)->offset;
                    if (processed_stack_offsets.contains(offset_in_bytes)) {
                        continue;
                    }
                    processed_stack_offsets.append(offset_in_bytes);
                    oopmap->set_oop(YuhuStack::slot2reg(offset_in_bytes >> LogBytesPerWord));
                }
            }

            GrowableArray<CallSiteDeoptBundleFrameHolder*> frame_holder_chain_list;
            if (inline_node_or_method->is_inline_node()) {
                // from child to parent
                GrowableArray<YuhuInlineNode*> inline_node_chain_list;
                YuhuInlineNode* current_node = inline_node_or_method->as_inline_node();
                while (current_node) {
                    inline_node_chain_list.append(current_node);
                    current_node = current_node->parent();
                }
                for (int m = 0; m < inline_node_chain_list.length(); ++m) {
                    CallSiteEntry* node_call_site = NULL;
                    if (m == 0) {
                        // if it is first child, then current call site entry is the one we need
                        node_call_site = call_site_entry;
                    } else {
                        for (int n = 0; n < _call_site_entries->length(); ++n) {
                            CallSiteEntry* site = _call_site_entries->at(n);
                            YuhuInlineNode* prev_node = inline_node_chain_list.at(m-1);
                            // multiple call sites may match parent inline node, but bci makes unique match
                            // put call site type check in first condition, coz as_inline_node fails for leaf call
                            if (site->call_site_type == CallSiteType::inlinee_call && site->bci == prev_node->bci() && site->inline_node_or_method->as_inline_node() == inline_node_chain_list.at(m)) {
                                node_call_site = site;
                                break;
                            }
                        }
                    }
                    assert(node_call_site != NULL, "call site entry should exist");

                    DeoptBundle* node_deopt_bundle = NULL;
                    for (int n = 0; n < _deopt_bundles->length(); ++n) {
                        if (node_call_site->statepoint_id == _deopt_bundles->at(n)->statepoint_id) {
                            node_deopt_bundle = _deopt_bundles->at(n);
                            break;
                        }
                    }
                    assert(node_deopt_bundle != NULL, "deopt bundle should exist");

                    FrameLayoutEntry* node_frame_layout = NULL;
                    for (int n = 0; n < _frame_layout_entries->length(); ++n) {
                        if (inline_node_chain_list.at(m) == _frame_layout_entries->at(n)->inline_node_or_method->as_inline_node()) {
                            node_frame_layout = _frame_layout_entries->at(n);
                            break;
                        }
                    }
                    assert(node_frame_layout != NULL, "frame layout entry should exist");
                    frame_holder_chain_list.append(new CallSiteDeoptBundleFrameHolder(node_call_site, node_deopt_bundle, node_frame_layout));
                }
            } else {
                // non-inlined method, it is just topmost method
                DeoptBundle* node_deopt_bundle = NULL;
                for (int n = 0; n < _deopt_bundles->length(); ++n) {
                    if (call_site_entry->statepoint_id == _deopt_bundles->at(n)->statepoint_id) {
                        node_deopt_bundle = _deopt_bundles->at(n);
                        break;
                    }
                }
                assert(node_deopt_bundle != NULL, "deopt bundle should exist");
                frame_holder_chain_list.append(new CallSiteDeoptBundleFrameHolder(call_site_entry, node_deopt_bundle, get_topmost_frame_entry()));
            }

            // M4.3: resolve every frame home of every scalar-replaced object to
            // a chain index BEFORE the two passes below, so the oopmap claim skip
            // and the describe_scope locals substitution agree on which SCOPE owns
            // which slot.  M4.2 stamped every binding with chain[0] and only ever
            // consulted chain[0], so a caller-scope `astore` home was never grafted
            // once the statepoint moved inside a Path-B inlinee (the nullified slot
            // was read back as a null receiver -> NPE on the first field access).
            //
            // One ScalarHomeEntry per (object, home): the object it belongs to,
            // the chain index of the owning frame, the locals slot inside that
            // frame's bundle, and how the anchor got bound there (a Stack-kinded
            // home cannot be grafted yet).
            GrowableArray<ScalarHomeEntry*> homes;
            if (this_bundle != NULL && this_bundle->scalar_objects != NULL) {
                for (int si = 0; si < this_bundle->scalar_objects->length(); ++si) {
                    ScalarObjectInfo* so = this_bundle->scalar_objects->at(si);
                    if (so->bindings == NULL) continue;
                    for (int bi = 0; bi < so->bindings->length(); ++bi) {
                        ScalarSlotBinding* b = so->bindings->at(bi);
                        YuhuInlineNodeOrMethod* owner = lookup_scope_mirror(b->scope_index);
                        int owner_chain = -1;
                        if (owner == NULL) {
                            // No scope recorded (metadata written before the pair list,
                            // or a stamp site that had no node): keep the M4.2 fallback.
                            owner_chain = 0;
                        } else {
                            void* owner_key = yuhu_scope_key(owner);
                            for (int c = 0; c < frame_holder_chain_list.length(); ++c) {
                                FrameLayoutEntry* cfe = frame_holder_chain_list.at(c)->frame_layout_entry;
                                if (cfe == NULL) continue;
                                if (yuhu_scope_key(cfe->inline_node_or_method) != owner_key) continue;
                                owner_chain = c;
                                break;
                            }
                        }
                        if (owner_chain < 0) {
                            // The owning scope is not part of THIS site's frame chain
                            // (typically the callee's <init>, which has already returned,
                            // or a sibling inlinee).  Nothing to graft and nothing to
                            // suppress: the nullified word is not described here at all.
                            if (YuhuTraceOffset && YuhuStackMapFile != NULL) {
                                YUHU_STACK_MAP_LOG("[StackMap] statepoint=%llu drop scalar home object=%d slot=%d kind=%d (scope not in chain)",
                                                   (unsigned long long)call_site_entry->statepoint_id,
                                                   so->object_index, b->slot_index, (int)b->slot_kind);
                            }
                            continue;
                        }
                        homes.append(new ScalarHomeEntry(so->object_index, owner_chain,
                                                         b->slot_index, b->slot_kind));
                    }
                }
            }

            // second, process deopt bundle
            // Iterate from parent to child to collect oop map
            for (int m = frame_holder_chain_list.length() - 1; m >= 0; --m) {
                DeoptBundle* bundle = frame_holder_chain_list.at(m)->deopt_bundle;
                FrameLayoutEntry* frame_entry = frame_holder_chain_list.at(m)->frame_layout_entry;
                // 2 words is for x29,x30 in prologue
                int adjust_words = _total_frame_size_in_bytes / wordSize - 2
                                  - (-frame_entry->extended_frame_offset / wordSize);
                assert(adjust_words >= 0, "adjust_words has invalid value");
                // Convert locals
                if (bundle->locals && bundle->locals->length() > 0) {
                    for (int j = 0; j < bundle->locals->length(); j++) {
                        uint8_t basic_type = bundle->locals->at(j);
                        int local_offset_in_bytes = (adjust_words + frame_entry->stack_words + frame_entry->monitor_words +
                                frame_entry->header_words + frame_entry->locals_words - 1 - j) * wordSize;

                        // Determine Location::Type based on BasicType
                        switch (basic_type) {
                            case T_OBJECT:
                            case T_ARRAY:
                                // M4.1: skip GC-root claim for scalar-replaced object
                                // slots — the frame slot is nullified by EA step 6, so
                                // claiming it would present a null/narrow-klass-zero to GC.
                                //
                                // M4.2 hardening / M4.3 scope resolution: consult the
                                // per-home list built above, which pairs the slot index
                                // with the CHAIN INDEX that owns it.  Matching on the
                                // slot number alone suppressed the oopmap claim of an
                                // unrelated ancestor local that merely happens to share
                                // the index -- dropping a live GC root, which surfaces
                                // far away as a stale oop rather than here.  A Stack-
                                // kinded home addresses the expression stack, not the
                                // locals band iterated here, so it must never suppress
                                // an oopmap claim.
                                {
                                    bool is_scalar = false;
                                    for (int hi = 0; hi < homes.length(); ++hi) {
                                        ScalarHomeEntry* home = homes.at(hi);
                                        if (home->slot_kind == (uint8_t)ScalarSlotKind_Stack)
                                            continue;
                                        if (home->chain_index == m && home->slot_index == j) {
                                            is_scalar = true;
                                            break;
                                        }
                                    }
                                    if (is_scalar) {
                                        // Skip ONLY this slot.  The loop walks the
                                        // locals band in increasing index, so the
                                        // original `break` also abandoned the
                                        // oopmap claim of every higher-numbered
                                        // local: with two scalarized objects the
                                        // first hit silently dropped the second
                                        // one's slot AND every live oop above it
                                        // (a lost GC root, not a lost deopt value).
                                        continue;
                                    }
                                }
                                oopmap->set_oop(YuhuStack::slot2reg(local_offset_in_bytes >> LogBytesPerWord));
                                break;
                            default:
                                break;
                        }
                    }
                }

                // Convert expression stacks
                if (bundle->expression_stacks && bundle->expression_stacks->length() > 0) {
                    // deopt bundle is from top to bottom, but we need to iterate it from bottom to top, which is desired by deoptimization blob
                    for (int j = bundle->expression_stacks->length() - 1; j >= 0; j--) {
                        uint8_t basic_type = bundle->expression_stacks->at(j);
                        int express_stack_offset_in_bytes = (adjust_words + frame_entry->stack_words - bundle->expression_stacks->length() + j) * wordSize;

                        // Determine Location::Type based on BasicType
                        switch (basic_type) {
                            case T_OBJECT:
                            case T_ARRAY:
                                oopmap->set_oop(YuhuStack::slot2reg(express_stack_offset_in_bytes >> LogBytesPerWord));
                                break;
                            default:
                                break;
                        }
                    }
                }

                // Convert monitors
                if (bundle->num_monitors > 0) {
                    int max_monitors = frame_entry->monitor_words / 2;
                    // from oldest to newest
                    for (int j = 0; j < bundle->num_monitors; ++j) {
                        int monitor_object_offset_in_bytes = (adjust_words + frame_entry->stack_words + (max_monitors - j - 1) * 2 + 1) * wordSize;
                        if (YuhuTraceOffset && YuhuStackMapFile != NULL) {
                            YUHU_STACK_MAP_LOG("[StackMap] monitor_object_offset_in_bytes: %d", monitor_object_offset_in_bytes);
                        }
                        oopmap->set_oop(YuhuStack::slot2reg(monitor_object_offset_in_bytes >> LogBytesPerWord));
                    }
                }
            }

            // call sites need an oopmap even there is no live oop
            real_recorder->add_safepoint(pc_offset, oopmap);

            // M4.2: build ObjectValue per scalar-replaced candidate and
            // serialize the object pool.  The pool is keyed by object_index
            // (matching C2's use of SafePointScalarObjectNode::_idx).  Field
            // Locations come from the LAST M entries of the STATEPOINT record's
            // deopt section (positions [mirror_start, mirror_start + M - 1]);
            // see the M4.2 partition comment above for the LLVM source basis.
            // T_LONG/T_DOUBLE fields consume 2 field_values slots per the LP64
            // convention (ConstantIntValue(0) padding + Location).
            GrowableArray<ScopeValue*>* objs = NULL;
            // Per-slot map for the describe_scope locals loop to consume.
            //
            // M4.2 (scenario 11): the current stackmap record corresponds to
            // the INNERMOST inline node (chain[0]); EA attaches mirrors and
            // scalar_objects only at statepoints whose llvm::CallInst survives
            // the AlwaysInliner pass, which in a Path-B-inlined body means the
            // calls INSIDE the inlinee — not the caller's invoke-of-inlinee.
            // Reading chain[length-1] ("top_bundle") was correct only when the
            // chain length was 1 (no inline).  For multi-level chains we must
            // read chain[0]'s bundle.  The substitutions stay flat here but each
            // entry carries its owning scope (chain index) so the
            // describe_scope substitution loop can skip cross-scope hits.
            GrowableArray<ScalarSlotSubstitution*> substitutions;

            // Reuse the `this_bundle` from line 798 above: it was resolved
            // from `call_site_entry->statepoint_id`, which is chain[0]'s
            // statepoint, so it IS the innermost inline-node bundle.  Assert
            // equality against chain[0]->deopt_bundle for regression safety.
            DeoptBundle* inner_bundle = frame_holder_chain_list.at(0)->deopt_bundle;
            assert(inner_bundle == this_bundle, "chain[0] bundle must equal call-site bundle");
            (void) inner_bundle;
            if (this_bundle->scalar_objects != NULL && this_bundle->scalar_objects->length() > 0
                && this_bundle->mirror_fields != NULL) {
                objs = new GrowableArray<ScopeValue*>();
                // M4.3: mirror_fields holds one contiguous group per scalarized
                // object, in EA's candidate order, and each entry carries its own
                // position in that flat slice.  Resolve a candidate's group by
                // object_index and take the Location from `mirror_start +
                // bundle_pos` instead of the scan index, so a second object can
                // never read the first object's slots by positional accident.
                GrowableArray<MirrorFieldInfo*>* mirrors = this_bundle->mirror_fields;
#ifdef ASSERT
                // M4.3 tiling check: the slice must be a run of contiguous
                // per-object groups whose recorded positions cover [0, M) with no
                // hole and no interleaving.  A hole or an interleaved group means
                // EA attached its operand bundle to some but not all of the
                // instructions carrying this statepoint id, i.e. the mirror_start
                // partition would be reading the wrong Locations.
                {
                    GrowableArray<int> seen_objects;
                    int cur_object = -1;
                    for (int fi = 0; fi < mirrors->length(); ++fi) {
                        MirrorFieldInfo* mf = mirrors->at(fi);
                        assert(mf->bundle_pos == fi
                                   && "mirror entries must tile the slice in append order",
                               "mirror_fields position mismatch");
                        if (mf->object_index != cur_object) {
                            for (int s = 0; s < seen_objects.length(); ++s) {
                                assert(seen_objects.at(s) != mf->object_index
                                           && "one object's mirror entries must be contiguous",
                                       "interleaved mirror groups");
                            }
                            seen_objects.append(mf->object_index);
                            cur_object = mf->object_index;
                        }
                    }
                }
#endif
                if (YuhuTraceOffset && YuhuStackMapFile != NULL) {
                    // Observable multi-object state: how many objects share this
                    // site and how wide the mirror slice is.  The regression
                    // scenario greps this line for groups > 1.
                    YUHU_STACK_MAP_LOG("[StackMap] statepoint=%llu scalar_objects=%d mirror_fields=%d mirror_start=%d total_deopt=%d",
                                       (unsigned long long)call_site_entry->statepoint_id,
                                       this_bundle->scalar_objects->length(),
                                       mirrors->length(), mirror_start, total_deopt);
                }
                for (int si = 0; si < this_bundle->scalar_objects->length(); ++si) {
                    ScalarObjectInfo* so = this_bundle->scalar_objects->at(si);
                    if (so->klass_mirror == NULL) continue;
                    ObjectValue* ov = new ObjectValue(so->object_index,
                        new ConstantOopWriteValue(so->klass_mirror));
                    int group_size = 0;
                    for (int fi = 0; fi < mirrors->length(); ++fi) {
                        MirrorFieldInfo* mf = mirrors->at(fi);
                        if (mf->object_index != so->object_index) continue;
                        ++group_size;
                        assert(mf->bundle_pos == fi
                                   && "mirror group index must equal its recorded bundle position",
                               "mirror_fields was reordered or partially attached");
                        int loc_idx = mirror_start + mf->bundle_pos;
                        assert(loc_idx >= 0 && loc_idx < stack_map_entry->locations->length()
                                   && "mirror field has no stackmap Location",
                               "deopt section shorter than the recorded mirror groups");
                        if (loc_idx < 0 || loc_idx >= stack_map_entry->locations->length()) break;
                        StackMapLocation* sml = stack_map_entry->locations->at(loc_idx);
                        uint8_t bt = mf->basic_type;
                        // Determine Location::Type for this field.
                        Location::Type loc_type = Location::normal;
                        if (bt == T_LONG) loc_type = Location::lng;
                        else if (bt == T_DOUBLE) loc_type = Location::dbl;
                        else if (bt == T_OBJECT || bt == T_ARRAY) loc_type = Location::oop;
                        // Build a Location from the StackMapLocation.
                        // StackMapParser::LocationKind: Register=1, Direct=2, Indirect=3, Constant=4, ConstantIndex=5.
                        if (sml->kind == static_cast<uint8_t>(StackMapParser::LocationKind::Register)) {
                            // Register
                            if (bt == T_LONG || bt == T_DOUBLE) {
                                ov->field_values()->append(new ConstantIntValue(0));
                            }
                            VMReg reg = VMRegImpl::as_VMReg(sml->reg_num << 1);
                            ov->field_values()->append(new LocationValue(Location::new_reg_loc(loc_type, reg)));
                        } else if (sml->kind == static_cast<uint8_t>(StackMapParser::LocationKind::Direct) ||
                                    sml->kind == static_cast<uint8_t>(StackMapParser::LocationKind::Indirect)) {
                            // Direct or Indirect — value at [sp + offset]
                            if (bt == T_LONG || bt == T_DOUBLE) {
                                ov->field_values()->append(new ConstantIntValue(0));
                            }
                            ov->field_values()->append(new LocationValue(Location::new_stk_loc(loc_type, sml->offset)));
                        } else if (sml->kind == static_cast<uint8_t>(StackMapParser::LocationKind::Constant) ||
                                    sml->kind == static_cast<uint8_t>(StackMapParser::LocationKind::ConstantIndex)) {
                            // Constant or ConstantIndex — value stored in sml->constant
                            if (bt == T_LONG) {
                                ov->field_values()->append(new ConstantIntValue(0));
                                ov->field_values()->append(new ConstantLongValue((jlong)sml->constant));
                            } else if (bt == T_DOUBLE) {
                                ov->field_values()->append(new ConstantIntValue(0));
                                double dval;
                                int64_t ival = (int64_t)sml->constant;
                                memcpy(&dval, &ival, sizeof(double));
                                ov->field_values()->append(new ConstantDoubleValue(dval));
                            } else {
                                ov->field_values()->append(new ConstantIntValue((jint)sml->constant));
                            }
                        } else {
                            // Unknown kind — padding placeholder to maintain field count.
                            Location invalid_location;
                            ov->field_values()->append(new LocationValue(invalid_location));
                        }
                    }
                    // An ObjectValue with no field at all would be materialized
                    // by realloc_objects as an object with default fields rather
                    // than failing, so refuse loudly in debug builds.
                    assert(group_size > 0
                               && "scalar object recorded at this site owns no mirror field",
                           "missing mirror group for a scalarized object");
                    objs->append(ov);
                    // Build (scope, slot)→ObjectValue entries for the locals
                    // arrays below.  M4.3: one entry per RESOLVED home of this
                    // candidate (see the `homes` list built with the inline chain),
                    // not one per candidate: EA step 6 rewrote EVERY spill of the
                    // anchor to null, so each surviving home needs the ObjectValue
                    // grafted back, and each entry now carries its real chain index
                    // instead of the hardcoded 0 that made a caller-scope `astore`
                    // invisible whenever the statepoint sat inside a Path-B inlinee.
                    //
                    // Only Local and InlineeArg bindings index a scope's locals
                    // array, which is the only array the substitution loop below
                    // walks.  ScalarSlotKind_Stack would need a matching branch in
                    // the expression_stacks loops (both here and in the oopmap
                    // pass); until that exists, drop the substitution rather than
                    // graft an ObjectValue onto an expression-stack slot, and fail
                    // loudly in debug builds.
                    for (int hi = 0; hi < homes.length(); ++hi) {
                        ScalarHomeEntry* home = homes.at(hi);
                        if (home->object_index != so->object_index) continue;
                        if (home->slot_kind == (uint8_t)ScalarSlotKind_Stack) {
                            assert(so->slot_kind != ScalarSlotKind_Stack,
                                   "expression-stack scalar binding not yet reconstructable");
                            continue;
                        }
                        substitutions.append(new ScalarSlotSubstitution(home->slot_index,
                                                                       home->chain_index, ov));
                    }
                }
                real_recorder->dump_object_pool(objs);
            }

            // Iterate from parent to child to describe scope
            for (int m = frame_holder_chain_list.length() - 1; m >= 0; --m) {
                DeoptBundle* bundle = frame_holder_chain_list.at(m)->deopt_bundle;
                FrameLayoutEntry* frame_entry = frame_holder_chain_list.at(m)->frame_layout_entry;
                CallSiteEntry* call_site = frame_holder_chain_list.at(m)->call_site_entry;

                // 2 words is for x29,x30 in prologue
                int adjust_words = _total_frame_size_in_bytes / wordSize - 2
                                   - (-frame_entry->extended_frame_offset / wordSize);
                assert(adjust_words >= 0, "adjust_words has invalid value");

                GrowableArray<ScopeValue*>* locals = NULL;
                GrowableArray<ScopeValue*>* expressions = NULL;
                GrowableArray<MonitorValue*>* monitors = NULL;
                // Convert locals
                if (bundle->locals && bundle->locals->length() > 0) {
                    locals = new GrowableArray<ScopeValue*>();
                    for (int j = 0; j < bundle->locals->length(); j++) {
                        uint8_t basic_type = bundle->locals->at(j);
                        int local_offset_in_bytes = (adjust_words + frame_entry->stack_words + frame_entry->monitor_words +
                                frame_entry->header_words + frame_entry->locals_words - 1 - j) * wordSize;

                        // Determine Location::Type based on BasicType
                        switch (basic_type) {
                            case T_OBJECT:
                            case T_ARRAY: {
                                // M4.1: check if this slot holds a scalar-replaced object.
                                // M4.2 (scenario 11): only substitute when the entry
                                // was recorded for THIS scope; otherwise a slot_index
                                // collision across scopes would silently graft a foreign
                                // ObjectValue into a caller's local.
                                ScopeValue* scopeValue = NULL;
                                for (int ssi = 0; ssi < substitutions.length(); ++ssi) {
                                    ScalarSlotSubstitution* sub = substitutions.at(ssi);
                                    if (sub->chain_index != m) continue;
                                    if (sub->slot_index == j) {
                                        scopeValue = sub->value;
                                        break;
                                    }
                                }
                                if (scopeValue == NULL) {
                                    scopeValue = new LocationValue(Location::new_stk_loc(Location::oop, local_offset_in_bytes));
                                }
                                locals->append(scopeValue);
                            }
                                break;
                            case T_LONG: {
                                // in deopt bundle, j slot is T_LONG with actual value, j+1 slot is T_LONG2 with padding
                                // and in physical stack frame, local[j] slot has padding, local[j+1] slot has actual value, and this is
                                // the desired layout for interpreter
                                // construct second slot
                                ScopeValue *scopeValue = new LocationValue(Location::new_stk_loc(Location::lng, local_offset_in_bytes - wordSize));
                                // construct first slot
                                assert(bundle->locals->at(++j) == ciTypeFlow::StateVector::T_LONG2, "should be T_LONG2 type");
                                Location invalid_location;

                                locals->append(new LocationValue(invalid_location));
                                locals->append(scopeValue);
                            }
                                break;
                            case T_DOUBLE: {
                                // in deopt bundle, j slot is T_DOUBLE with actual value, j+1 slot is T_LONG2 with padding
                                // and in physical stack frame, local[j] slot has padding, local[j+1] slot has actual value, and this is
                                // the desired layout for interpreter
                                // construct second slot
                                ScopeValue *scopeValue = new LocationValue(Location::new_stk_loc(Location::dbl, local_offset_in_bytes - wordSize));
                                // construct first slot
                                assert(bundle->locals->at(++j) == ciTypeFlow::StateVector::T_DOUBLE2, "should be T_DOUBLE2 type");
                                Location invalid_location;

                                locals->append(new LocationValue(invalid_location));
                                locals->append(scopeValue);
                            }
                                break;
                            case ciTypeFlow::StateVector::T_BOTTOM: {
                                Location invalid_location; // use Location::invalid for default constructor
                                locals->append(new LocationValue(invalid_location));
                            }
                                break;
                            default: {
                                // T_INT, T_FLOAT, T_BYTE, T_SHORT, T_CHAR, T_BOOLEAN
                                ScopeValue *scopeValue = new LocationValue(Location::new_stk_loc(Location::normal, local_offset_in_bytes));
                                locals->append(scopeValue);
                            }
                                break;
                        }
                    }
                }
                // Convert expression stacks
                if (bundle->expression_stacks && bundle->expression_stacks->length() > 0) {
                    expressions = new GrowableArray<ScopeValue*>();
                    // deopt bundle is from top to bottom, but we need to iterate it from bottom to top, which is desired by deoptimization blob
                    for (int j = bundle->expression_stacks->length() - 1; j >= 0; j--) {
                        uint8_t basic_type = bundle->expression_stacks->at(j);
                        int express_stack_offset_in_bytes = (adjust_words + frame_entry->stack_words - bundle->expression_stacks->length() + j) * wordSize;

                        // Determine Location::Type based on BasicType
                        switch (basic_type) {
                            case T_OBJECT:
                            case T_ARRAY: {
                                ScopeValue *scopeValue = new LocationValue(Location::new_stk_loc(Location::oop, express_stack_offset_in_bytes));
                                expressions->append(scopeValue);
                            }
                                break;
                            case T_LONG: {
                                // in deopt bundle, j slot is T_LONG with actual value, j-1 slot is T_LONG2 with padding
                                // but in physical stack frame, expression[j] slot has padding, expression[j-1] slot has actual value, and this is
                                // not the desired layout for interpreter, we need to reverse
                                // construct second slot
                                ScopeValue *scopeValue = new LocationValue(Location::new_stk_loc(Location::lng, express_stack_offset_in_bytes - wordSize));
                                // construct first slot
                                assert(bundle->expression_stacks->at(--j) == ciTypeFlow::StateVector::T_LONG2, "should be T_LONG2 type");
                                Location invalid_location;

                                expressions->append(new LocationValue(invalid_location));
                                expressions->append(scopeValue);
                            }
                                break;
                            case T_DOUBLE: {
                                // in deopt bundle, j slot is T_DOUBLE with actual value, j-1 slot is T_LONG2 with padding
                                // but in physical stack frame, expression[j] slot has padding, expression[j-1] slot has actual value, and this is
                                // not the desired layout for interpreter, we need to reverse
                                // construct second slot
                                ScopeValue *scopeValue = new LocationValue(Location::new_stk_loc(Location::dbl, express_stack_offset_in_bytes - wordSize));
                                // construct first slot
                                assert(bundle->expression_stacks->at(--j) == ciTypeFlow::StateVector::T_DOUBLE2, "should be T_DOUBLE2 type");
                                Location invalid_location;

                                expressions->append(new LocationValue(invalid_location));
                                expressions->append(scopeValue);
                            }
                                break;
                            case ciTypeFlow::StateVector::T_BOTTOM: {
                                Location invalid_location; // use Location::invalid for default constructor
                                expressions->append(new LocationValue(invalid_location));
                            }
                                break;
                            default: {
                                // T_INT, T_FLOAT, T_BYTE, T_SHORT, T_CHAR, T_BOOLEAN
                                ScopeValue *scopeValue = new LocationValue(Location::new_stk_loc(Location::normal, express_stack_offset_in_bytes));
                                expressions->append(scopeValue);
                            }
                                break;
                        }
                    }
                }
                // Convert monitors
                if (bundle->num_monitors > 0) {
                    monitors = new GrowableArray<MonitorValue*>();
                    int max_monitors = frame_entry->monitor_words / 2;
                    // from oldest to newest
                    for (int j = 0; j < bundle->num_monitors; ++j) {
                        int monitor_object_offset_in_bytes = (adjust_words + frame_entry->stack_words + (max_monitors - j - 1) * 2 + 1) * wordSize;

                        ScopeValue *scopeValue = new LocationValue(Location::new_stk_loc(Location::oop, monitor_object_offset_in_bytes));
                        Location basicLockLoc = Location::new_stk_loc(Location::normal, monitor_object_offset_in_bytes - wordSize);

                        monitors->append(new MonitorValue(scopeValue, basicLockLoc));
                    }
                }
                // Create DebugTokens from the ScopeValue arrays
                DebugToken* locals_token = (locals != NULL) ? real_recorder->create_scope_values(locals) : NULL;
                DebugToken* expressions_token = (expressions != NULL) ? real_recorder->create_scope_values(expressions) : NULL;
                DebugToken* monitors_token = (monitors != NULL) ? real_recorder->create_monitor_values(monitors) : NULL;
                // Whether to re-execute the bytecode after deoptimization.
                // Explicit deopt_call (trap) sites keep reexecute=true; otherwise mirror
                // C1's IRScopeDebugInfo::should_reexecute(): derive the flag from the
                // recorded bci through the bytecode_should_reexecute table, and only for
                // the innermost (topmost) scope -- outer scopes sit on invoke bcis, and
                // unpack_on_stack asserts reexecute is allowed only for the top frame.
                bool reexecute = call_site->call_site_type == CallSiteType::deopt_call;
                if (!reexecute && m == 0 && call_site->bci >= 0) {
                    Bytecodes::Code code = call_site->inline_node_or_method->target()->java_code_at_bci(call_site->bci);
                    reexecute = YuhuInterpreter::bytecode_should_reexecute(code);
                }
                real_recorder->describe_scope(pc_offset, // PC offset in code (same as passed to add_safepoint)
                                              call_site->inline_node_or_method->target(), // the method being compiled (the caller)
                                              call_site->bci, // the BCI of the invoke bytecode in the caller
                                              reexecute, // Whether to re-execute the bytecode after deoptimization
                                              false, // Whether this is a MethodHandle invoke
                                              call_site->inline_node_or_method->target()->signature()->return_type()->is_object(), // Whether the return value is an oop
                                              locals_token, // DebugToken* for local variables
                                              expressions_token, // DebugToken* for expression stack
                                              monitors_token); // DebugToken* for synchronized monitors
            }
            real_recorder->end_safepoint(pc_offset);
        } else if (call_site_entry->call_site_type != CallSiteType::leaf_call &&
                    call_site_entry->call_site_type != CallSiteType::unwind_call) {
            ShouldNotReachHere();
        }

        // record processed instruction offset
        processed_instruction_offsets.append(return_pc_offset);
    }

    // all stack maps containing live oops should be processed, unless they have no live oops
    for (int i = 0; i < _stack_map_entries->length(); ++i) {
        if (processed_instruction_offsets.contains(_stack_map_entries->at(i)->instruction_offset)) {
            continue;
        }

        // If instruction offset is not processed, either it is not call site or it has no live oops
        for (int j = 0; j < _stack_map_entries->at(i)->locations->length(); ++j) {
            uint8_t kind = _stack_map_entries->at(i)->locations->at(j)->kind;
            assert(kind != static_cast<uint8_t>(StackMapParser::LocationKind::Direct)
                   && kind != static_cast<uint8_t>(StackMapParser::LocationKind::Register)
                   && kind != static_cast<uint8_t>(StackMapParser::LocationKind::Indirect), "Should contain no live oops");
        }
    }
}