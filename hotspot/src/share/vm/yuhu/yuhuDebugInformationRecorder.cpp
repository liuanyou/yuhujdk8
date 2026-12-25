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

void YuhuDebugInformationRecorder::attach_scalar_object(uint64_t statepoint_id, int object_index,
                                                        int pool_index, uint8_t slot_kind, int slot_index) {
    DeoptBundle* bundle = lookup_deopt_bundle(statepoint_id);
    assert(bundle != NULL, "Bundle should exist for passed statepoint id");
    if (bundle == NULL) return;
    if (bundle->scalar_objects == NULL) {
        bundle->scalar_objects = new (_arena) GrowableArray<ScalarObjectInfo*>(_arena, 2, 0, (ScalarObjectInfo*)NULL);
    }
    for (int i = 0; i < bundle->scalar_objects->length(); ++i) {
        ScalarObjectInfo* have = bundle->scalar_objects->at(i);
        // duplicate
        if (have->slot_kind == slot_kind && have->slot_index == slot_index) {
            assert(have->object_index == object_index && have->pool_index == pool_index, "Different scalar objects can't point to same slot");
            return;
        }
    }
    bundle->scalar_objects->append(new (_arena) ScalarObjectInfo(object_index, pool_index, slot_kind, slot_index));
}

// Lock elision Phase C.3b Tier 2 (SINK): bind the eliminated monitor at `depth` (0 = oldest,
// read by EA from operand 1 of the yuhu.monitor.slot / yuhu.lock_enter tag) to candidate
// `object_index`.  Grows the per-depth list filling skipped depths with -1.  EA now records one
// entry per NESTED region at that region's OWN depth: object_index >= 0 binds a scalarized
// lockee, -2 marks a heap-eliminated lockee (B.2 at that depth), and a depth left at -1 (or past
// the tail) is a monitor NO confined region elided -> emitted live so relock_objects asserts it
// is already locked rather than slow_entering it.  Each anchor pass fills its own depth, so the
// passes are independent; the emission loops resolve eliminated/owner per monitor j (see
// bundle_monitor_eliminated_at / bundle_scalar_lock_owner_at).
void YuhuDebugInformationRecorder::record_scalar_lock_owner_at_depth(uint64_t statepoint_id, int depth, int object_index) {
    DeoptBundle* bundle = lookup_deopt_bundle(statepoint_id);
    if (bundle == NULL) return;  // tolerated: site not deopt-capable
    assert(depth >= 0, "negative monitor depth");
    if (bundle->scalar_lock_owners == NULL)
        bundle->scalar_lock_owners = new (_arena) GrowableArray<int>(_arena, 2, 0, -1);
    GrowableArray<int>* owners = bundle->scalar_lock_owners;
    while (owners->length() <= depth)
        owners->append(-1);
    owners->at_put(depth, object_index);
}

// Lock elision Phase C.3b Tier 2 (SINK): the recorded owner object_index for monitor `depth`
// at this bundle, or -1 for "no owner bound at that depth" (keep the frame-slot owner + OopMap
// root claim, and for a plain -1 emit the monitor live).  A bundle that carries no per-depth list
// never had an elided lock recorded, so every depth reads back as -1 (live).
static int bundle_scalar_lock_owner_at(const DeoptBundle* bundle, int depth) {
    if (bundle->scalar_lock_owners == NULL)
        return -1;
    if (depth < 0 || depth >= bundle->scalar_lock_owners->length())
        return -1;
    return bundle->scalar_lock_owners->at(depth);
}

// Lock elision Phase C.3b Tier 2: is the monitor at THIS depth eliminated (erased lock stub,
// re-acquired by relock_objects via slow_enter)?  scalar_lock_owners is the single source of
// truth: a depth is eliminated iff some confined region bound an owner there -- object_index >= 0
// (scalar lockee) or the -2 heap-eliminated sentinel (B.2 lockee read from the frame slot).  A -1
// entry, a missing tail entry, or no list at all means NO confined region claimed that monitor,
// so it stayed a live lock the compiled code still releases -- emit eliminated=false and
// relock_objects asserts it is already locked instead of double-acquiring it.
static bool bundle_monitor_eliminated_at(const DeoptBundle* bundle, int depth) {
    return bundle_scalar_lock_owner_at(bundle, depth) != -1;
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
            int mirror_count = (this_bundle != NULL && this_bundle->mirror_fields != NULL) ? this_bundle->mirror_fields->length() : 0;

            // Read TotalDeopt from the header entry (position 2).  Guard for
            // the degenerate case where the record has fewer than 3 entries
            // (a STACKMAP-only site with no statepoint header, which should
            // not reach this code path but be defensive).
            int total_deopt = 0;
            if (stack_map_entry->locations != NULL && stack_map_entry->locations->length() >= 3) {
                StackMapLocation* hdr = stack_map_entry->locations->at(2);
                // Kind 4 == Constant in StackMapParser::LocationKind.
                if (hdr != NULL && hdr->kind == static_cast<uint8_t>(StackMapParser::LocationKind::Constant)) {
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

            // Lock elision Phase C.2: reference-field mirror homes ARE GC roots.  The
            // gc-live loop above deliberately starts at gc_live_start, so the mirror
            // slice [mirror_start, gc_live_start) of the deopt section is skipped there
            // (primitive mirrors must not be claimed).  A scalarized object with ref
            // fields can now be live across a mid-region safepoint, and the collector
            // may compact under it, so each mirror entry whose basic type is a
            // reference must claim its own home: compressed narrow i32 entries get
            // set_narrowoop (OopMapStream narrowoop_value is scanned and relocated by
            // all_do; StackValue decodes Location::narrowoop at reconstruction), wide
            // oop entries get set_oop.  Constant/ConstantIndex entries hold no movable
            // home (folded constants stay alive through their static/global holder),
            // and every non-reference basic type is skipped -- claim only, never abort,
            // so one unrootable entry does not drop the siblings' roots.
            if (mirror_count > 0) {
                for (int j = mirror_start; j < gc_live_start; ++j) {
                    if (j < deopt_section_start || j >= stack_map_entry->locations->length()) {
                        continue;  // partition guard; the verifier assert above already covers this
                    }
                    MirrorFieldInfo* mf = this_bundle->mirror_fields->at(j - mirror_start);
                    uint8_t mbt = mf->basic_type;
                    if (mbt != T_NARROWOOP && mbt != T_OBJECT && mbt != T_ARRAY) {
                        continue;
                    }
                    uint8_t kind = stack_map_entry->locations->at(j)->kind;
                    if (kind == static_cast<uint8_t>(StackMapParser::LocationKind::Register)) {
                        uint32_t reg_num = stack_map_entry->locations->at(j)->reg_num;
                        if (processed_register_nums.contains(reg_num)) {
                            continue;
                        }
                        processed_register_nums.append(reg_num);
                        if (mbt == T_NARROWOOP) {
                            oopmap->set_narrowoop(VMRegImpl::as_VMReg(reg_num << 1));
                        } else {
                            oopmap->set_oop(VMRegImpl::as_VMReg(reg_num << 1));
                        }
                    } else if (kind == static_cast<uint8_t>(StackMapParser::LocationKind::Direct) ||
                               kind == static_cast<uint8_t>(StackMapParser::LocationKind::Indirect)) {
                        // Usually it should be sp register, same assumption as the gc-live loop
                        assert(stack_map_entry->locations->at(j)->reg_num == 31, "Should be sp register");
                        int32_t offset_in_bytes = stack_map_entry->locations->at(j)->offset;
                        if (processed_stack_offsets.contains(offset_in_bytes)) {
                            continue;
                        }
                        processed_stack_offsets.append(offset_in_bytes);
                        VMReg home = YuhuStack::slot2reg(offset_in_bytes >> LogBytesPerWord);
                        if (mbt == T_NARROWOOP) {
                            oopmap->set_narrowoop(home);
                        } else {
                            oopmap->set_oop(home);
                        }
                    }
                    // Constant / ConstantIndex: no movable home to root -- skipped.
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
                                {
                                    bool is_scalar = false;
                                    if (bundle->scalar_objects != NULL) {
                                        for (int soi = 0; soi < bundle->scalar_objects->length(); ++soi) {
                                            ScalarObjectInfo *scalar_obj = bundle->scalar_objects->at(soi);
                                            if (scalar_obj->slot_kind == SlotKind_Local && scalar_obj->slot_index == j) {
                                                is_scalar = true;
                                                break;
                                            }
                                        }
                                        if (is_scalar)
                                            break;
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
                                {
                                    bool is_scalar = false;
                                    if (bundle->scalar_objects != NULL) {
                                        for (int soi = 0; soi < bundle->scalar_objects->length(); ++soi) {
                                            ScalarObjectInfo *scalar_obj = bundle->scalar_objects->at(soi);
                                            if (scalar_obj->slot_kind == SlotKind_Expr && scalar_obj->slot_index == j) {
                                                is_scalar = true;
                                                break;
                                            }
                                        }
                                        if (is_scalar)
                                            break;
                                    }
                                }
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
                            YUHU_STACK_MAP_LOG("[StackMap] statepoint=%llu j=%d monitor_object_offset_in_bytes: %d", (unsigned long long)bundle->statepoint_id,
                                               j, monitor_object_offset_in_bytes);
                        }
                        // Phase C.2/C.3b: claim this monitor-slot root only when the lockee
                        // at THIS depth stayed a heap object.  A scalarized lockee's home was
                        // erased by EA, so its slot holds no live oop (see bundle_scalar_lock_owner_at).
                        if (bundle_scalar_lock_owner_at(bundle, j) < 0) {
                            oopmap->set_oop(YuhuStack::slot2reg(monitor_object_offset_in_bytes >> LogBytesPerWord));
                        }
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
            auto objs = new GrowableArray<ObjectValue*>();

            GrowableArray<GrowableArray<ScalarObjectValueHolder>> scalar_object_chain_list;

            // Reuse the `this_bundle` from line 798 above: it was resolved
            // from `call_site_entry->statepoint_id`, which is chain[0]'s
            // statepoint, so it IS the innermost inline-node bundle.  Assert
            // equality against chain[0]->deopt_bundle for regression safety.
            DeoptBundle* inner_bundle = frame_holder_chain_list.at(0)->deopt_bundle;
            assert(inner_bundle == this_bundle, "chain[0] bundle must equal call-site bundle");
            (void) inner_bundle;

            // Iterate from parent to child to check scalar objects
            for (int m = frame_holder_chain_list.length() - 1; m >= 0; --m) {
                DeoptBundle* bundle = frame_holder_chain_list.at(m)->deopt_bundle;
                GrowableArray<ScalarObjectValueHolder> scalar_object_holders;
                if (bundle->scalar_objects != NULL) {
                    for (int soi = 0; soi < bundle->scalar_objects->length(); ++soi) {
                        ScalarObjectInfo* so = bundle->scalar_objects->at(soi);
                        ObjectValue* ov = NULL;
                        // same object_index should resolve to the same ObjectValue*, see below they are the same object
                        // in different local slot. If they resolve to different ObjectValue*, then deoptimization will reallocate
                        // different heap object, and monitorexit won't find correct lock object in stack and throw
                        // IllegalMonitorStateException
                        //
                        // result = {ScalarObjectInfo *} 0x158569d08
                        // ResourceObj = {ResourceObj}
                        // object_index = {int} 0
                        // pool_index = {int} 0
                        // slot_kind = {uint8_t} 0 '\0'
                        // slot_index = {int} 1
                        //
                        // result = {ScalarObjectInfo *} 0x158569d38
                        // ResourceObj = {ResourceObj}
                        // object_index = {int} 0
                        // pool_index = {int} 0
                        // slot_kind = {uint8_t} 0 '\0'
                        // slot_index = {int} 2
                        for (int obj_i = 0; obj_i < objs->length(); ++obj_i) {
                            if (objs->at(obj_i)->id() == so->object_index) {
                                ov = objs->at(obj_i);
                                break;
                            }
                        }
                        if (ov == NULL) {
                            jobject klass_mirror = lookup_klass_mirror(so->pool_index);
                            assert(klass_mirror != NULL, "Klass mirror should exist");
                            ov = new ObjectValue(so->object_index, new ConstantOopWriteValue(klass_mirror));
                            // pure Object can be scalarized and have no fields ?
                            if (this_bundle->mirror_fields != NULL) {
                                int group_size = 0;
                                for (int fi = 0; fi < this_bundle->mirror_fields->length(); ++fi) {
                                    MirrorFieldInfo *mf = this_bundle->mirror_fields->at(fi);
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
                                    StackMapLocation *sml = stack_map_entry->locations->at(loc_idx);
                                    uint8_t bt = mf->basic_type;
                                    // Determine Location::Type for this field.
                                    Location::Type loc_type = Location::normal;
                                    if (bt == T_LONG) loc_type = Location::lng;
                                    else if (bt == T_DOUBLE) loc_type = Location::dbl;
                                    else if (bt == T_OBJECT || bt == T_ARRAY) loc_type = Location::oop;
                                    else if (bt == T_NARROWOOP) loc_type = Location::narrowoop;
                                    // Build a Location from the StackMapLocation.
                                    // StackMapParser::LocationKind: Register=1, Direct=2, Indirect=3, Constant=4, ConstantIndex=5.
                                    if (sml->kind == static_cast<uint8_t>(StackMapParser::LocationKind::Register)) {
                                        // Register
                                        if (bt == T_LONG || bt == T_DOUBLE) {
                                            ov->field_values()->append(new ConstantIntValue(0));
                                        }
                                        VMReg reg = VMRegImpl::as_VMReg(sml->reg_num << 1);
                                        ov->field_values()->append(
                                                new LocationValue(Location::new_reg_loc(loc_type, reg)));
                                    } else if (
                                            sml->kind == static_cast<uint8_t>(StackMapParser::LocationKind::Direct) ||
                                            sml->kind == static_cast<uint8_t>(StackMapParser::LocationKind::Indirect)) {
                                        // Direct or Indirect — value at [sp + offset]
                                        if (bt == T_LONG || bt == T_DOUBLE) {
                                            ov->field_values()->append(new ConstantIntValue(0));
                                        }
                                        ov->field_values()->append(
                                                new LocationValue(Location::new_stk_loc(loc_type, sml->offset)));
                                    } else if (
                                            sml->kind == static_cast<uint8_t>(StackMapParser::LocationKind::Constant) ||
                                            sml->kind ==
                                            static_cast<uint8_t>(StackMapParser::LocationKind::ConstantIndex)) {
                                        // Constant or ConstantIndex — value stored in sml->constant
                                        if (bt == T_LONG) {
                                            ov->field_values()->append(new ConstantIntValue(0));
                                            ov->field_values()->append(new ConstantLongValue((jlong) sml->constant));
                                        } else if (bt == T_DOUBLE) {
                                            ov->field_values()->append(new ConstantIntValue(0));
                                            double dval;
                                            int64_t ival = (int64_t) sml->constant;
                                            memcpy(&dval, &ival, sizeof(double));
                                            ov->field_values()->append(new ConstantDoubleValue(dval));
                                        } else if (bt == T_OBJECT || bt == T_ARRAY || bt == T_NARROWOOP) {
                                            // Reference field folded to a constant by SROA
                                            // (step-6b default-init null).  Must produce a
                                            // T_OBJECT-typed StackValue so FieldReassigner's
                                            // type-agreement assert passes at reassign_fields.
                                            assert(sml->constant == 0,
                                                   "constant reference mirror must be null (default-init)");
                                            ov->field_values()->append(new ConstantOopWriteValue(NULL));
                                        } else {
                                            ov->field_values()->append(new ConstantIntValue((jint) sml->constant));
                                        }
                                    } else {
                                        // Unknown kind — padding placeholder to maintain field count.
                                        Location invalid_location;
                                        ov->field_values()->append(new LocationValue(invalid_location));
                                    }
                                }
                            }
                            objs->append(ov);
                        }

                        scalar_object_holders.append(ScalarObjectValueHolder(so, ov));
                    }
                }
                // fill chain list
                scalar_object_chain_list.insert_before(0, scalar_object_holders);
            }
            // have to cast to ScopeValue* and set object pool
            auto object_pool = new GrowableArray<ScopeValue*>();
            for (int obj_i = 0; obj_i < objs->length(); ++obj_i) {
                object_pool->append(objs->at(obj_i));
            }
            real_recorder->dump_object_pool(object_pool);

            // Iterate from parent to child to describe scope
            for (int m = frame_holder_chain_list.length() - 1; m >= 0; --m) {
                DeoptBundle* bundle = frame_holder_chain_list.at(m)->deopt_bundle;
                FrameLayoutEntry* frame_entry = frame_holder_chain_list.at(m)->frame_layout_entry;
                CallSiteEntry* call_site = frame_holder_chain_list.at(m)->call_site_entry;
                GrowableArray<ScalarObjectValueHolder> sov_holders = scalar_object_chain_list.at(m);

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
                                ScopeValue* scopeValue = NULL;
                                for (int sovh_index = 0; sovh_index < sov_holders.length(); ++sovh_index) {
                                    ScalarObjectValueHolder sovh = sov_holders.at(sovh_index);
                                    if (sovh.scalar_object->slot_kind == SlotKind_Local && sovh.scalar_object->slot_index == j) {
                                        scopeValue = sovh.scope_value;
                                        break;
                                    }
                                }
                                if (scopeValue == NULL) {
                                    scopeValue = new LocationValue(Location::new_stk_loc(Location::oop, local_offset_in_bytes));
                                    if (YuhuTraceOffset && YuhuStackMapFile != NULL) {
                                        YUHU_STACK_MAP_LOG("[StackMap] statepoint=%llu j=%d local_offset_in_bytes: %d", (unsigned long long)bundle->statepoint_id,
                                                           j, local_offset_in_bytes);
                                    }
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
                                ScopeValue* scopeValue = NULL;
                                for (int sovh_index = 0; sovh_index < sov_holders.length(); ++sovh_index) {
                                    ScalarObjectValueHolder sovh = sov_holders.at(sovh_index);
                                    if (sovh.scalar_object->slot_kind == SlotKind_Expr && sovh.scalar_object->slot_index == j) {
                                        scopeValue = sovh.scope_value;
                                        break;
                                    }
                                }
                                if (scopeValue == NULL) {
                                    scopeValue = new LocationValue(Location::new_stk_loc(Location::oop, express_stack_offset_in_bytes));
                                    if (YuhuTraceOffset && YuhuStackMapFile != NULL) {
                                        YUHU_STACK_MAP_LOG("[StackMap] statepoint=%llu j=%d express_stack_offset_in_bytes: %d", (unsigned long long)bundle->statepoint_id,
                                                           j, express_stack_offset_in_bytes);
                                    }
                                }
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

                        const int owner_idx = bundle_scalar_lock_owner_at(bundle, j);
                        ScopeValue *scopeValue = NULL;
                        // Phase C.2/C.3b: bind the eliminated monitor's owner to the lockee's
                        // ObjectValue in this scope's pool (object_index = the EA candidate
                        // index, the same key ScalarObjectInfo carries).  compiledVFrame::
                        // monitors() then yields MonitorInfo(..., eliminated=true,
                        // owner_is_scalar_replaced=true) and realloc_objects materializes
                        // this ObjectValue into a fresh oop before relock_objects
                        // slow_enters it.  On lookup miss fall back to the slot home (the
                        // EA eligibility guard makes this unreachable; stay safe anyway).
                        if (owner_idx >= 0) {
                            for (int sovh_index = 0; sovh_index < sov_holders.length(); ++sovh_index) {
                                ScalarObjectValueHolder sovh = sov_holders.at(sovh_index);
                                if (sovh.scalar_object->object_index == owner_idx) {
                                    scopeValue = sovh.scope_value;
                                    break;
                                }
                            }
                            assert(scopeValue != NULL, "C.2/C.3b lockee must have an ObjectValue in the scope pool");
                        }
                        if (scopeValue == NULL) {
                            scopeValue = new LocationValue(Location::new_stk_loc(Location::oop, monitor_object_offset_in_bytes));
                        }
                        Location basicLockLoc = Location::new_stk_loc(Location::normal, monitor_object_offset_in_bytes - wordSize);

                        // Phase C.3b Tier 2: eliminated is resolved PER monitor depth, so a
                        // bundle that holds an eliminated confined lock AND a live enclosing /
                        // nested lock describes both correctly to relock_objects().
                        monitors->append(new MonitorValue(scopeValue, basicLockLoc, bundle_monitor_eliminated_at(bundle, j)));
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