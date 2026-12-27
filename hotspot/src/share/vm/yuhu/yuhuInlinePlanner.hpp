/*
 * Copyright (c) 2026, Yuhu Project. All rights reserved.
 * DO NOT ALTER OR REMOVE COPYRIGHT NOTICES OR THIS FILE HEADER.
 *
 * Inline planner for pre-pass inlining decisions
 */

#ifndef SHARE_VM_YUHU_YUHUINLINEPLANNER_HPP
#define SHARE_VM_YUHU_YUHUINLINEPLANNER_HPP

#include "ci/ciMethod.hpp"
#include "ci/ciStreams.hpp"
#include "ci/ciEnv.hpp"
#include "ci/ciUtilities.hpp"      // CURRENT_ENV
#include "ci/ciMethodData.hpp"
#include "ci/ciInstanceKlass.hpp"
#include "yuhu/yuhuInlineTree.hpp"
#include "yuhu/yuhuInliner.hpp"
#include "yuhu/yuhuCompiler.hpp"
#include "yuhu/yuhu_globals.hpp"
#include "utilities/ostream.hpp"          // tty (devirtualization / inline-site trace sink)
#include "memory/resourceArea.hpp"        // ResourceMark (as_utf8 -> as_C_string -> NEW_RESOURCE_ARRAY)

// Planner for inlining decisions - does a pre-pass before IR generation
class YuhuInlinePlanner : public StackObj {
 public:
  // Plan inlining for a method, building an inline tree
  static YuhuInlineTree* plan_inlining(ciMethod* root_method) {
      // Path B is offered for this whole compilation only when the develop flag is
      // on AND the root (caller) method has not been backed off by a previous
      // flatten-miss (see YuhuCompiler::disable_llvm_inline).  When false, no
      // candidate is ever marked llvm_inline, so the caller falls back to the
      // existing bytecode/do_call path on retry.
      bool llvm_inline_allowed = YuhuLLVMInlining && !YuhuCompiler::llvm_inline_disabled(root_method->get_Method());
    YuhuInlineTree* tree = new YuhuInlineTree(root_method, llvm_inline_allowed);
    if (llvm_inline_allowed) {
        YuhuInlinePlanner planner(tree);
        planner.walk_bytecodes(tree->root(), 0);
    }
    
    if (YuhuTraceInlining) {
      tree->print();
    }
    
    return tree;
  }

  // Re-plan inlining for a node discovered at IR-generation time when CHA
  // resolved a different target than the pre-pass planner recorded.  Walks
  // the node's bytecodes with the same eligibility and size logic so nested
  // calls (depth-2+) are available for recursive Path B inlining.
  static void replan_node(YuhuInlineTree* tree, YuhuInlineNode* node, int depth) {
    if (tree == NULL || !tree->llvm_inline_allowed()) return;
    YuhuInlinePlanner planner(tree);
    planner.walk_bytecodes(node, depth);
  }

 private:
  YuhuInlineTree* _tree;
  int _max_inline_depth;

  YuhuInlinePlanner(YuhuInlineTree* tree)
    : _tree(tree),
      _max_inline_depth(YuhuMaxInlineLevel) { }

  // Walk bytecodes of a method to find inlining opportunities
  void walk_bytecodes(YuhuInlineNode* parent_node, int current_depth) {
    if (current_depth >= _max_inline_depth) {
      return;
    }

    ciMethod* method = parent_node->method();
    // Skip if the method's holder class is not yet linked
    // (bytecodes haven't been rewritten, CP cache indices are invalid)
    if (!method->holder()->is_linked()) {
        return;
    }
    ciBytecodeStream iter(method);

    // Iterate through all bytecodes
    while (iter.next() != ciBytecodeStream::EOBC()) {
        int bci = iter.cur_bci();
        Bytecodes::Code bc = iter.cur_bc();

      // Check if this is an invoke bytecode
      if (is_invoke(bc)) {
        // Try to resolve the target method
        bool will_link;
        ciSignature* declared_signature = NULL;
        ciMethod* target = iter.get_method(will_link, &declared_signature);

        // Increment 2: profile-driven devirtualization.  For _invokevirtual
        // at the optimized tier, if the caller's MDO shows a monomorphic
        // receiver at this bci, substitute the profiled concrete method for
        // the CP-cache statically resolved target.  Only affects the inline
        // tree; the runtime receiver-klass guard is emitted at IR generation
        // (YuhuTopLevelBlock::do_call).  A null guard_klass means the site
        // stays on the existing path.
        //
        // The same path applies to _invokeinterface: in JDK8, both
        // _invokevirtual and _invokeinterface lay out their MDO slice as
        // VirtualCallData (see methodData.cpp allocate_data: both branches
        // share the code that picks virtual_call_data_tag).  Receiver rows
        // have identical semantics, and find_monomorphic_target resolves
        // through resolve_invoke against the profiled concrete receiver
        // klass (which walks the itable for interface method holders).
        ciKlass* guard_klass = NULL;
        if (will_link && target != NULL &&
            (bc == Bytecodes::_invokevirtual || bc == Bytecodes::_invokeinterface)) {
          ciMethod* devirt = virtual_call_target(method, bci, target, &guard_klass);
          if (devirt != NULL) {
            target = devirt;
          } else {
            guard_klass = NULL;
          }
        }

        if (will_link && target != NULL) {
          // Compute site hotness and select the effective inline-size cap
          // (analogous to C2: hot sites relax MaxInlineSize → FreqInlineSize).
          bool hot = is_hot_site(method, bci);
          int effective_max_size = hot ? YuhuHotInlineSize : YuhuMaxInlineSize;

          // Check if we should inline this method.  Pass guard_klass so a
          // devirtualized-but-straight-line callee (needs_path_b false) is
          // still claimed by Path B and recorded in the inline tree; its
          // node carries guard_klass for do_call's receiver-klass guard.
          if (should_inline(method, target, current_depth, bci) && YuhuInliner::is_llvm_inlineable(target, guard_klass, effective_max_size)) {

            // Create a new inline node for this method
            YuhuInlineNode* child = (guard_klass != NULL)
              ? new YuhuInlineNode(target, bci, current_depth + 1, parent_node, guard_klass)
              : new YuhuInlineNode(target, bci, current_depth + 1, parent_node);
            parent_node->add_child(child);
            
            // Recursively walk the inlined method's bytecodes
            walk_bytecodes(child, current_depth + 1);
          } else if (devirt_trace_on(target)) {
            // Site targeted an iterator-family callee but was NOT recorded in
            // the inline tree.  Reports whether devirt produced a concrete
            // target (guard=1) or the site stayed abstract (guard=0), plus the
            // hotness/size decision that rejected it -- subsumes is_hot_site.
            ResourceMark rm;   // as_utf8 allocates; scope it so the buffer is freed here
            tty->print_cr("[Yuhu][inline] %s.%s bci=%d -> NOT-INLINED target=%s.%s depth=%d guard=%d hot=%d size_cap=%d",
                          method->holder()->name()->as_utf8(), method->name()->as_utf8(), bci,
                          target->holder()->name()->as_utf8(), target->name()->as_utf8(),
                          current_depth, guard_klass != NULL ? 1 : 0, hot ? 1 : 0, effective_max_size);
          }
        }
      }
    }
  }

  // Check if a bytecode is an invoke
  bool is_invoke(Bytecodes::Code bc) {
    return bc == Bytecodes::_invokestatic ||
           bc == Bytecodes::_invokevirtual ||
           bc == Bytecodes::_invokespecial ||
           bc == Bytecodes::_invokeinterface;
  }

  // Decide whether to inline a method based on depth budget.
  //
  // The old version used an absolute count (YuhuInlineHotSiteThreshold) to
  // reject cold callees.  That is replaced by a size-tiered approach analogous
  // to C2: the walk_bytecodes loop computes hotness via call-site frequency
  // ratio and selects the effective inline-size cap (YuhuMaxInlineSize for
  // normal, YuhuHotInlineSize for hot); is_llvm_inlineable enforces size.
  // Small methods (<= YuhuMaxInlineSize=32) are always worth inlining regardless
  // of frequency; larger methods are inlined only at hot sites.
  bool should_inline(ciMethod* caller, ciMethod* target, int current_depth, int bci) {
    // Depth budget.
    if (current_depth + 1 >= _max_inline_depth) {
      return false;
    }
    return true;
  }

  // Returns true when the invoke site at (caller, bci) is "hot": the site
  // fires at least YuhuInlineHotRatio times per invocation of the caller
  // (analogous to C2's InlineFrequencyRatio=20 check).
  bool is_hot_site(ciMethod* caller, int bci) {
    if (CURRENT_ENV == NULL || CURRENT_ENV->comp_level() != CompLevel_yuhu_optimized) {
      return false;
    }
    int site_count = call_site_count(caller, bci);
    if (site_count <= 0) return false;
    int inv_count = caller->interpreter_invocation_count();
    if (inv_count <= 0) return false;
    if ((site_count / inv_count) >= (int)YuhuInlineHotRatio) {
        return true;
    }
    return false;
  }

  // Execution count recorded at invoke bci in the caller's MethodData, or -1
  // when the caller has no profile or the site carries no counter.  Invoke
  // sites are CallTypeData / VirtualCallTypeData, all derived from CounterData,
  // so as_CounterData() reads the shared count cell without a sibling cast.
  // method_data_or_null() has already loaded the snapshot in VM state; reading
  // the copied data below is plain memory access and safe on this native thread.
  //
  // NOTE: for a virtual/interface invoke the aggregate CounterData::count() is
  // NOT the site total -- the interpreter only bumps it on the polymorphic-overflow
  // (and null-receiver) path, leaving it 0 for a strictly monomorphic site (see the
  // Dominance-test comment in virtual_call_target and record_klass_in_profile_helper
  // in yuhu_macroAssembler_aarch64.cpp).  So, exactly like ciMethod::call_profile_at_bci,
  // add the per-receiver-row counts.  Without this is_hot_site() saw site_count==0
  // for every monomorphic interface loop, so YuhuInlineHotRatio never fired and the
  // YuhuHotInlineSize relaxation stayed dead -- 66-byte callees (ArrayList$Itr.next)
  // were capped at YuhuMaxInlineSize=32 and never inlined.
  int call_site_count(ciMethod* caller, int bci) {
    ciMethodData* caller_mdo = caller->method_data_or_null();
    if (caller_mdo == NULL) {
      return -1;
    }
    if (!caller_mdo->is_mature()) {
      return -1;
    }
    ciProfileData* data = caller_mdo->bci_to_data(bci);
    if (data == NULL || !data->is_CounterData()) {
      return -1;
    }
    uint total = data->as_CounterData()->count();
    if (data->is_ReceiverTypeData()) {
      // ci-layer view: the snapshot cells hold ciKlass* pointers, so the rows
      // must be read through ciReceiverTypeData (which overrides receiver()
      // without the VM-layer "recv->is_klass()" assert).  Casting to the VM
      // ReceiverTypeData here fired that assert on every live receiver row
      // and crashed the assert-report oop printer (hs_err pid 87665).  Same
      // idiom as ciMethod::call_profile_at_bci.
      ciReceiverTypeData* rtd = (ciReceiverTypeData*)data->as_ReceiverTypeData();
      for (uint i = 0; i < rtd->row_limit(); i++) {
        if (rtd->receiver(i) != NULL) {
          total += rtd->receiver_count(i);
        }
      }
    }
    return (int)total;
  }

  // ---------------------------------------------------------------------------
  // Devirtualization / inline-site diagnostics.
  //
  // -XX:+YuhuTraceInlining normally only reports successful inlines plus the
  // Path-2 CHA-mismatch line, so a site that virtual_call_target REJECTS leaves
  // no trace -- the log can prove "next() was not inlined" but cannot say WHY.
  // These helpers add a reason line per rejection so a production run can be
  // attributed.  To keep the log readable on a big app (millions of invoke
  // sites) they filter to a small iterator-family callee-name allowlist; widen
  // or drop the name test to trace every site.
  static bool devirt_trace_on(ciMethod* dest) {
    if (!YuhuTraceInlining) return false;
    if (dest == NULL || dest->name() == NULL) return false;
    ResourceMark rm;   // as_utf8 -> as_C_string allocates from the resource area
    const char* n = dest->name()->as_utf8();
    return strcmp(n, "next") == 0 || strcmp(n, "hasNext") == 0 ||
           strcmp(n, "iterator") == 0 || strcmp(n, "checkForComodification") == 0 ||
           strcmp(n, "tryAdvance") == 0 || strcmp(n, "forEach") == 0 ||
           strcmp(n, "forEachRemaining") == 0;
  }

  // Compact REJECT/SUCCESS line carrying a static reason literal.
  void trace_devirt(ciMethod* caller, int bci, ciMethod* dest, const char* reason) {
    if (!devirt_trace_on(dest)) return;
    ResourceMark rm;   // scope the as_utf8 buffers used by the print below
    tty->print_cr("[Yuhu][devirt] %s.%s bci=%d -> %s.%s : %s",
                  caller->holder()->name()->as_utf8(), caller->name()->as_utf8(), bci,
                  dest->holder()->name()->as_utf8(), dest->name()->as_utf8(), reason);
  }

  // Increment 2: profile-driven devirtualization lookup.
  //
  // Reads the caller's VirtualCallData (i.e., ReceiverTypeData rows) at the
  // given invoke bci and, if the site is monomorphic and hot, returns the
  // concrete method resolved for the profiled receiver klass, together with
  // that klass so IR generation can emit a receiver-klass guard.  Returns
  // NULL whenever the substitution is unsafe or unavailable (flag off, fast
  // tier, missing/immature MDO, non-virtual or polymorphic site, cold count,
  // already statically bound, or CHA could not resolve a unique concrete
  // target).  On success, *out_guard_klass is populated.
  //
  // The concrete target is derived via find_monomorphic_target so the same
  // CHA query that improve_virtual_call uses today also backs the substitution
  // here; the profile is what lets us swap in a target DIFFERENT from the CP
  // entry (which the existing CHA-only path explicitly inhibits).  Because
  // the substitution is profile-backed and NOT a compile-time CHA guarantee,
  // the caller-side guard emission (see YuhuTopLevelBlock::do_call) is
  // mandatory before this target reaches executable IR.
  //
  // Never call ciMethodData::load_data() directly on the compiler thread:
  // method_data_or_null() already snapshots under VM_ENTRY_MARK, so reads on
  // the returned object are pure memory reads in native state.
  ciMethod* virtual_call_target(ciMethod* caller, int bci, ciMethod* dest_method,
                                 ciKlass** out_guard_klass) {
    if (!YuhuDevirtualize) {
      trace_devirt(caller, bci, dest_method, "REJECT flag-off (YuhuDevirtualize=false)");
      return NULL;
    }
    *out_guard_klass = NULL;
    if (CURRENT_ENV == NULL || CURRENT_ENV->comp_level() != CompLevel_yuhu_optimized) {
      trace_devirt(caller, bci, dest_method, "REJECT not-tier6-optimized");
      return NULL;
    }
    // Private / final / static targets are already direct; nothing to gain.
    if (dest_method->can_be_statically_bound()) {
      trace_devirt(caller, bci, dest_method, "REJECT statically-bound (nothing to devirt)");
      return NULL;
    }

    ciMethodData* caller_mdo = caller->method_data_or_null();
    if (caller_mdo == NULL || !caller_mdo->is_mature()) {
      trace_devirt(caller, bci, dest_method,
                   caller_mdo == NULL ? "REJECT caller-mdo-NULL" : "REJECT caller-mdo-immature");
      return NULL;
    }
    ciProfileData* data = caller_mdo->bci_to_data(bci);
    if (data == NULL || !data->is_VirtualCallData()) {
      trace_devirt(caller, bci, dest_method,
                   data == NULL ? "REJECT no-data-at-bci" : "REJECT not-VirtualCallData");
      return NULL;
    }
    // ciProfileData is a typedef of ProfileData; cast the same way
    // ciMethodData.cpp:495 does.  The ci subclass exposes receiver(row)
    // returning ciKlass* rather than the VM Klass*.
    ciVirtualCallData* vcd = (ciVirtualCallData*) data->as_VirtualCallData();
    if (vcd == NULL) {
      trace_devirt(caller, bci, dest_method, "REJECT vcd-cast-null");
      return NULL;
    }

    // Dominance test: the row-0 receiver must account for at least
    // YuhuInlineHotReceiverPercent of the site's executions (analogous to
    // C2's TypeProfileMajorReceiverPercent=90 check).
    //
    // The aggregate CounterData::count() is NOT the call-site total.  The
    // interpreter's record_klass_in_profile_helper (yuhu_macroAssembler_aarch64.cpp,
    // mirroring stock interp_masm_aarch64.cpp) bumps that aggregate ONLY on the
    // polymorphic-overflow path ("Increment total counter to indicate polymorphic
    // case") or for a null receiver; on a normal receiver match or a fresh-row
    // insert it leaves the aggregate at 0 and only increments receiver_count(row).
    // So count()==0 means a strictly monomorphic site -- the best devirt target --
    // and using the raw aggregate as the denominator (or rejecting count()==0)
    // rejected exactly the sites we want.  Reconstruct the true total the same way
    // ciMethod::call_profile_at_bci does:  total = count() + sum(receiver_count(i)).
    ciKlass* recv0 = vcd->receiver(0);
    if (recv0 == NULL || !recv0->is_instance_klass()) {
      trace_devirt(caller, bci, dest_method, "REJECT no-receiver-row0 (interface site unprofiled)");
      return NULL;
    }
    const uint rows = vcd->row_limit();
    {
      uint receivers_total = 0;
      for (uint i = 0; i < rows; i++) {
        if (vcd->receiver(i) != NULL) {
          receivers_total += vcd->receiver_count(i);
        }
      }
      uint site_total = vcd->count() + receivers_total;   // C2-style normalization
      int recv_cnt = (int)vcd->receiver_count(0);
      if (site_total == 0 ||
          (int)(recv_cnt * 100 / site_total) < (int)YuhuInlineHotReceiverPercent) {
        if (devirt_trace_on(dest_method)) {
          int pct = (site_total == 0) ? 0 : (recv_cnt * 100 / (int)site_total);
          ResourceMark rm;   // scope the as_utf8 buffers used by the print below
          tty->print_cr("[Yuhu][devirt] %s.%s bci=%d -> %s.%s : REJECT receiver-pct %d%% (row0_count=%d site_total=%u [overflow=%u rows_sum=%u]) < YuhuInlineHotReceiverPercent=%d",
                        caller->holder()->name()->as_utf8(), caller->name()->as_utf8(), bci,
                        dest_method->holder()->name()->as_utf8(), dest_method->name()->as_utf8(),
                        pct, recv_cnt, site_total, vcd->count(), receivers_total,
                        (int)YuhuInlineHotReceiverPercent);
        }
        return NULL;
      }
    }
    for (uint i = 1; i < rows; i++) {
      if (vcd->receiver(i) != NULL) {   // polymorphic
        if (devirt_trace_on(dest_method)) {
          ResourceMark rm;   // scope the as_utf8 buffers used by the print below
          tty->print_cr("[Yuhu][devirt] %s.%s bci=%d -> %s.%s : REJECT polymorphic (second receiver row %u non-null)",
                        caller->holder()->name()->as_utf8(), caller->name()->as_utf8(), bci,
                        dest_method->holder()->name()->as_utf8(), dest_method->name()->as_utf8(), i);
        }
        return NULL;
      }
    }

    ciInstanceKlass* actual = recv0->as_instance_klass();
    // Reuse the CHA query to resolve the concrete method for the profiled
    // receiver klass.  Same call the existing improve_virtual_call uses, so
    // the resolution semantics stay consistent.
    ciMethod* concrete = dest_method->find_monomorphic_target(
        caller->holder(), actual, actual);
    if (concrete == NULL || concrete->is_abstract()) {
      trace_devirt(caller, bci, dest_method, "REJECT cha-no-concrete");
      return NULL;
    }
    // If CHA already yields the same target as the CP entry, there's nothing
    // to substitute.
    if (concrete == dest_method) {
      trace_devirt(caller, bci, dest_method, "REJECT concrete==dest (nothing to substitute)");
      return NULL;
    }
    *out_guard_klass = actual;
    if (devirt_trace_on(dest_method)) {
      ResourceMark rm;   // scope the as_utf8 buffers used by the print below
      tty->print_cr("[Yuhu][devirt] %s.%s bci=%d -> DEVIRT OK concrete=%s.%s recv_klass=%s",
                    caller->holder()->name()->as_utf8(), caller->name()->as_utf8(), bci,
                    concrete->holder()->name()->as_utf8(), concrete->name()->as_utf8(),
                    actual->name()->as_utf8());
    }
    return concrete;
  }
};

#endif // SHARE_VM_YUHU_YUHUINLINEPLANNER_HPP
