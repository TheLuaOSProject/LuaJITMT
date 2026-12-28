/*
** Per-OS-thread state and registration for LuaJIT-MT.
** Copyright (C) 2005-2026 Mike Pall. See Copyright Notice in luajit.h
*/

#define lj_tg_c
#define LUA_CORE

#include <stdlib.h>

#include "lj_obj.h"
#include "lj_atomic.h"
#include "lj_buf.h"
#if LJ_HASFFI
#include "lj_ccall.h"
#endif
#include "lj_dispatch.h"
#include "lj_err.h"
#include "lj_gc.h"
#include "lj_gc2.h"
#include "lj_profile.h"
#include "lj_prng.h"
#include "lj_safepoint.h"
#include "lj_str.h"
#include "lj_tg.h"
#include "lj_thr.h"
#include "lj_trace.h"
#include "lj_vm.h"

#if LJ_HASJIT && defined(LJ_GC2_TEST_HELPERS)
static uint32_t tg_hotcount_attach_pause;
static uint32_t tg_hotcount_attach_paused;

void lj_tg_test_hotcount_attach_pause(uint32_t enabled)
{
  if (enabled)
    la_store32_rel(&tg_hotcount_attach_paused, 0);
  la_store32_rel(&tg_hotcount_attach_pause, enabled != 0);
}

uint32_t lj_tg_test_hotcount_attach_paused(void)
{
  return la_load32_acq(&tg_hotcount_attach_paused);
}

static void tg_hotcount_test_pause_after_catchup(void)
{
  if (la_load32_acq(&tg_hotcount_attach_pause) != 0) {
    la_store32_rel(&tg_hotcount_attach_paused, 1);
    while (la_load32_acq(&tg_hotcount_attach_pause) != 0)
      (void)lj_thr_retry_yield(NULL);
    la_store32_rel(&tg_hotcount_attach_paused, 0);
  }
}
#else
#define tg_hotcount_test_pause_after_catchup() ((void)0)
#endif

static void tg_root_anchor_block_init(TGRootAnchorBlock *block)
{
  uint32_t i;
  lj_tg_root_anchor_next_rel(block, NULL);
  for (i = 0; i < TG_ROOT_ANCHOR_SLOTS; i++)
    setnilV(&block->slot[i]);
}

#if defined(LJ_TG_ROOT_TEST_HELPERS)
static uint32_t tg_root_test_fail_reserve;
static LJTGRootPushHook tg_root_test_push_hook;
#if LJ_HASJIT
static uint32_t tg_root_test_forjit_guard_calls;
#endif

void lj_tg_root_test_fail_reserve_after(uint32_t nth)
{
  la_store32_rel(&tg_root_test_fail_reserve, nth);
}

void lj_tg_root_test_set_push_hook(LJTGRootPushHook hook)
{
  la_storeptr_rel((void **)&tg_root_test_push_hook, (void *)hook);
}

#if LJ_HASJIT
void lj_tg_root_test_forjit_guard_reset(void)
{
  la_store32_rel(&tg_root_test_forjit_guard_calls, 0);
}

uint32_t lj_tg_root_test_forjit_guard_hits(void)
{
  return la_load32_acq(&tg_root_test_forjit_guard_calls);
}
#endif

static int tg_root_test_fail_reserve_take(void)
{
  uint32_t old = la_load32_acq(&tg_root_test_fail_reserve);
  while (old != 0) {
    if (la_cas32(&tg_root_test_fail_reserve, &old, old - 1u,
		 LA_ACQ_REL, LA_ACQ))
      return old == 1u;
  }
  return 0;
}

static void tg_root_test_push(lua_State *L, TGState *tg, uint32_t idx,
			      TValue *slot)
{
  LJTGRootPushHook hook = (LJTGRootPushHook)
    la_xchgptr_acqrel((void **)&tg_root_test_push_hook, NULL);
  if (hook)
    hook(L, tg, idx, slot);
}
#else
#define tg_root_test_fail_reserve_take() 0
#define tg_root_test_push(L, tg, idx, slot) ((void)0)
#endif

static TValue *tg_root_anchor_slot_create(lua_State *L, TGState *tg,
					  uint32_t idx)
{
  TGRootAnchorBlock *block = &tg->root_anchor;
  uint32_t blockidx = idx / TG_ROOT_ANCHOR_SLOTS;
  while (blockidx-- != 0) {
    TGRootAnchorBlock *next = lj_tg_root_anchor_next_acq(block);
    if (!next) {
      next = lj_mem_newt(L, sizeof(TGRootAnchorBlock), TGRootAnchorBlock);
      tg_root_anchor_block_init(next);
      lj_tg_root_anchor_next_rel(block, next);
    }
    block = next;
  }
  return &block->slot[idx % TG_ROOT_ANCHOR_SLOTS];
}

int lj_tg_root_anchor_reserve_nothrow(lua_State *L, TGState *tg)
{
  TGRootAnchorBlock *block;
  uint32_t blockidx, idx;
  if (!L || !tg)
    return 0;
  idx = lj_tg_root_anchor_top_acq(tg);
  if (idx >= LJ_ROOT_SCAN_LIMIT)
    return 0;
  block = &tg->root_anchor;
  blockidx = idx / TG_ROOT_ANCHOR_SLOTS;
  while (blockidx-- != 0) {
    TGRootAnchorBlock *next = lj_tg_root_anchor_next_acq(block);
    if (!next) {
      if (tg_root_test_fail_reserve_take())
	return 0;
      next = (TGRootAnchorBlock *)
	lj_mem_new_nothrow(L, sizeof(TGRootAnchorBlock));
      if (!next)
	return 0;
      tg_root_anchor_block_init(next);
      lj_tg_root_anchor_next_rel(block, next);
    }
    block = next;
  }
  return 1;
}

TValue *lj_tg_root_anchor_slot_acq(TGState *tg, uint32_t idx)
{
  TGRootAnchorBlock *block;
  uint32_t blockidx;
  if (!tg)
    return NULL;
  block = &tg->root_anchor;
  blockidx = idx / TG_ROOT_ANCHOR_SLOTS;
  while (blockidx-- != 0) {
    block = lj_tg_root_anchor_next_acq(block);
    if (!block)
      return NULL;
  }
  return &block->slot[idx % TG_ROOT_ANCHOR_SLOTS];
}

TValue *lj_tg_root_anchor_push(lua_State *L, TGState *tg, cTValue *tv,
			       uint32_t *idxp)
{
  uint32_t idx;
  TValue *slot;
  if (!tg)
    return NULL;
  idx = lj_tg_root_anchor_top_acq(tg);
  if (LJ_UNLIKELY(idx >= LJ_ROOT_SCAN_LIMIT))
    lj_err_mem(L);
  slot = tg_root_anchor_slot_create(L, tg, idx);
  copyTVrel(L, slot, tv);
  lj_tg_root_anchor_top_rel(tg, idx + 1);
  if (idxp)
    *idxp = idx;
  tg_root_test_push(L, tg, idx, slot);
  return slot;
}

void lj_tg_root_anchor_pop(TGState *tg, uint32_t idx)
{
  TValue *slot = lj_tg_root_anchor_slot_acq(tg, idx);
  uint32_t top;
  if (!slot)
    return;
  /* GC2 scans anchor slots with an acquire TValue load. Release-publish the
  ** complete nil word so pop cannot race that scan through a plain store. */
  tv_rawstore_rel(slot, ~(uint64_t)0);
  top = lj_tg_root_anchor_top_acq(tg);
  if (top == idx + 1)
    lj_tg_root_anchor_top_rel(tg, idx);
}

void lj_tg_root_anchor_rollback(TGState *tg, uint32_t saved_top)
{
  uint32_t top;
  if (!tg)
    abort();
  top = lj_tg_root_anchor_top_acq(tg);
  if (top < saved_top)
    abort();
  while (top > saved_top) {
    uint32_t next;
    lj_tg_root_anchor_pop(tg, top - 1u);
    next = lj_tg_root_anchor_top_acq(tg);
    /* The owner-private LIFO pop must make exact progress. A missing anchor
    ** block or mismatched top is corruption, not a retry condition. */
    if (next != top - 1u)
      abort();
    top = next;
  }
}

#if LJ_HASJIT
uint32_t lj_tg_root_anchor_top_forjit(lua_State *L)
{
  TGState *tg = L ? G2TG(G(L)) : NULL;
#if defined(LJ_TG_ROOT_TEST_HELPERS)
  (void)la_add32_rlx(&tg_root_test_forjit_guard_calls, 1u);
#endif
  return tg ? lj_tg_root_anchor_top_acq(tg) : 0;
}
#endif

static void tg_root_anchor_fini(global_State *g, TGState *tg)
{
  TGRootAnchorBlock *block, *next;
  if (!tg)
    return;
  block = lj_tg_root_anchor_next_acq(&tg->root_anchor);
  lj_tg_root_anchor_next_rel(&tg->root_anchor, NULL);
  while (block) {
    next = lj_tg_root_anchor_next_acq(block);
    lj_mem_freet(g, block);
    block = next;
  }
  lj_tg_root_anchor_top_rel(tg, 0);
}

static void tg_init_ssb(TGState *tg)
{
  la_store32_rlx(&tg->ssb_refs, 0);
  tg->ssb_node[0].pad = 0;
  lj_gc2_ssb_owner_rel(&tg->ssb_node[0], tg);
  lj_gc2_ssb_next_rel(&tg->ssb_node[0], NULL);
  lj_gc2_ssb_count_rel(&tg->ssb_node[0], 0);
  tg->ssb_node[1].pad = 0;
  lj_gc2_ssb_owner_rel(&tg->ssb_node[1], tg);
  lj_gc2_ssb_next_rel(&tg->ssb_node[1], NULL);
  lj_gc2_ssb_count_rel(&tg->ssb_node[1], 0);
  lj_tg_ssb_active_rel(tg, &tg->ssb_node[0]);
  lj_tg_ssb_free_store_rlx(tg, &tg->ssb_node[1]);
  lj_tg_ssb_base_rel(tg, tg->ssb_node[0].slot);
  lj_tg_ssb_next_rel(tg, tg->ssb_node[0].slot);
  lj_tg_ssb_end_rel(tg, tg->ssb_node[0].slot + TG_GC2_SSB_SLOTS);
}

void lj_tg_fini_ssb(TGState *tg)
{
  GC2SSBNode *node, *next;
  if (!tg)
    return;
  lj_assertX(lj_tg_ssb_refs_acq(tg) == 0,
	     "finalizing TG with published SSB nodes");
  node = lj_tg_ssb_active_acq(tg);
  if (node && (node->pad & TG_GC2_SSB_DYNAMIC))
    free(node);
  lj_tg_ssb_active_rel(tg, NULL);
  lj_tg_ssb_base_rel(tg, NULL);
  lj_tg_ssb_next_rel(tg, NULL);
  lj_tg_ssb_end_rel(tg, NULL);
  node = lj_tg_ssb_free_acq(tg);
  lj_tg_ssb_free_store_rlx(tg, NULL);
  while (node) {
    next = lj_gc2_ssb_next_acq(node);
    if (node->pad & TG_GC2_SSB_DYNAMIC)
      free(node);
    node = next;
  }
}

static void tg_init_common(global_State *g, TGState *tg, lua_State *L)
{
  tg->gl = g;
  la_storeptr_rlx((void **)&tg->vmevent_regkey, NULL);
#if LJ_HASJIT
  /* Tail-only callback ownership is private until this TG is published. */
  memset(&tg->jit_event_callback_owner, 0,
	 sizeof(tg->jit_event_callback_owner));
  la_storeptr_rlx((void **)&tg->jit_trace_flush_reason, NULL);
  lj_tg_hotcount_reset_word_store_rlx(tg, 0);
  la_store64_rlx(&tg->hotcount_applied_word, 0);
#endif
  lj_tg_store_cur_L(tg, L);
  lj_tg_lexstate_rel(tg, NULL);
  lj_tg_store_thread_L(tg, L);
  tg->ffi_xsave_root = NULL;
  tg->ffi_xsave_baseslot = 0;
  tg->ffi_xsave_nslots = 0;
  tg->vmstate = ~LJ_VMST_INTERP;
  lj_tg_profile_request_store_rlx(tg, 0);
  tg->profile_vmstate = 'N';
  tg->prng = g->prng;
  tg->strtab_active_hdr = NULL;
  tg->strtab_active_depth = 0;
  tg->strtab_active_epoch = 0;
  tg->strq_active_hdr = NULL;
  tg->strq_active_depth = 0;
  tg->strq_active_epoch = 0;
  tg->tab_read_depth = 0;
  tg->tab_read_epoch = 0;
  tg->strid_next = 0;
  tg->strid_end = 0;
  tg->strnum_credit = 0;
  (void)lj_gc2_rootdesc_init_unpublished(
    &tg->root_desc, 0, &g->gc2.activation);
  tg->registry_key.slot = NULL;
  tg->registry_key.incarnation = LJ_TGSLOT_INCARNATION_NONE;
  lj_tg_registry_shadow_missed_rel(tg, 0);
  lj_tg_fini_state_store_rlx(tg, TG_FINI_LIVE);
  lj_tg_worker_retire_next_rel(tg, NULL);
  setnilV(&tg->tmptv);
  setnilV(&tg->tmptv2);
  setnilV(&tg->tmptv3);
  tg_root_anchor_block_init(&tg->root_anchor);
  lj_tg_root_anchor_top_rel(tg, 0);
  lj_tg_gcroot_pending_store_rlx(tg, NULL);
  lj_tg_gcroot_pending_after_main_store_rlx(tg, NULL);
  la_store32_rlx(&tg->gcroot_pending_owner,
		 (uint32_t)LJ_TG_ROOT_PENDING_IDLE);
  la_store64_rlx(&tg->dead_tg_epoch, 0);
  tg->dead_tg_unlinked_epoch = 0;
  tg->dead_tg_head = tg->dead_tg_tail = NULL;
  la_store32_rlx(&tg->dead_tg_debt, 0);
  tg->profile_dump = NULL;
  tg_init_ssb(tg);
  la_storeptr_rlx((void **)&tg->fnew_cert_pt, NULL);
  la_storeptr_rlx((void **)&tg->fnew_cert_env, NULL);
  lj_tg_fnew_cert_reset_rel(tg);
  lj_buf_init(NULL, &tg->tmpbuf);
#if LJ_HASJIT
  lj_jit_event_sessions_init(tg);
  /* Secondary TGs start from the current immutable reset generation, not a
  ** mutable GG mirror. The main TG sees the initial zero generation here and
  ** receives generation one when luaopen_jit enables hot dispatch. */
  (void)lj_dispatch_hotcount_apply_tg(g, tg);
#endif
  lj_tg_sync_dispatch_tg(g, tg);
}

int lj_tg_init(GG_State *GG, int alloc_ready, uint32_t tid)
{
  TGState *tg = &GG->main_tg;
  global_State *g = &GG->g;
  lua_State *L = &GG->L;
  lj_assertG(lj_thr_id_is_owner(tid),
	     "invalid main TG owner id");
  /* An arena-backed state needs exact extents before it can publish a root
  ** or become the current thread's allocator. */
  if (alloc_ready && !lj_arena_hugetab_init(&tg->huge, TG_HUGETAB_BITS))
    return 0;
#if LJ_HASFFI
  /* Initialize remote-visible frame storage before publishing any path to
  ** this embedded TG through global state, the Lua carrier, or TLS. */
  lj_ffi_native_frame_init(tg);
#endif
  g->main_tg = tg;
  if (!lj_thr_tg_bind_current(tg))
    abort();
  lj_tg_tid_rel(tg, tid);
  L->tg_hint = tg;
  lj_state_owner_word_rel(L,
    lj_state_owner_pack(tid, lj_thr_actor_current()));
  lj_thr_main_task_bind(g);
  if (!lj_thr_get_tg())
    lj_thr_set_tg(tg);  /* 03 section 3.2: bootstrap main OS-thread TLS. */
  if (!alloc_ready)
    lj_arena_alloc_init(&tg->alloc);
  else {
    lj_tg_flags_or_rlx(tg, TGF_ARENA_INTERNAL);
  }
  lj_arena_allocd_init(&tg->allocd, &tg->alloc, &tg->prng, 0);
  lj_arena_alloc_owner_tg_rel(&tg->alloc, tg);
  if (alloc_ready) {
    lj_tg_flags_or_rlx(tg, TGF_HUGETAB);
    lj_arena_allocd_sethugetab(&tg->allocd, &tg->huge);
  }
  tg_init_common(g, tg, L);
  return 1;
}

void lj_tg_fini(global_State *g)
{
  if (g->main_tg) {
#if LJ_HASJIT
    if (!lj_jit_event_sessions_fini(g, g->main_tg))
      abort();
#endif
#if LJ_HASFFI
    lj_ffi_native_frame_fini(g->main_tg);
#endif
    lj_str_flush_num_credit(g, g->main_tg);
    tg_root_anchor_fini(g, g->main_tg);
    lj_tg_fini_ssb(g->main_tg);
    lj_profile_drop_dump(g, g->main_tg);
    lj_buf_free(g, &g->main_tg->tmpbuf);
    if (lj_tg_flags_test_acq(g->main_tg, TGF_HUGETAB) &&
	!lj_arena_hugetab_fini_try(&g->main_tg->huge))
      abort();
    if (!lj_arena_alloc_fini_try(&g->main_tg->alloc))
      abort();
  }
}

int lj_tg_init_thread(global_State *g, TGState *tg, lua_State *L,
		      int arena_internal)
{
  memset(tg, 0, sizeof(*tg));
  if (arena_internal && !lj_arena_hugetab_init(&tg->huge, TG_HUGETAB_BITS))
    return 0;
#if LJ_HASFFI
  /* L->tg_hint is the first external path to this heap TG. */
  lj_ffi_native_frame_init(tg);
#endif
  lj_assertG(!L || G(L) == g, "thread belongs to a different global state");
  lj_arena_alloc_init(&tg->alloc);
  if (arena_internal) {
    lj_tg_flags_or_rlx(tg, TGF_ARENA_INTERNAL);
#if LJ_HAS_ARENA_HOST_ALLOC
    tg->alloc.host_alloc = &G2GG(g)->arena_host_alloc;
#endif
    lj_arena_alloc_set_registry(&tg->alloc,
      (HugeTab *)gc2_small_arena_tab_acq(g));
  }
  lj_arena_allocd_init(&tg->allocd, &tg->alloc, &tg->prng, 0);
  lj_arena_alloc_owner_tg_rel(&tg->alloc, tg);
  if (arena_internal) {
    /* Secondary TG creation runs after GC2 global initialization. Bind before
    ** TGF_HUGETAB or attach can expose this directory to a physical pass. */
    lj_arena_hugetab_bind_table_topology(
      &tg->huge, &g->gc2.table_token_topology);
    lj_tg_flags_or_rlx(tg, TGF_HUGETAB);
    lj_arena_allocd_sethugetab(&tg->allocd, &tg->huge);
  }
  tg_init_common(g, tg, L);
  if (L)
    L->tg_hint = tg;
  return 1;
}

void lj_tg_derive_prng(global_State *g, TGState *tg, uint32_t tid)
{
  TGState *parent = lj_thr_get_tg();
  const PRNGState *parent_prng =
    parent && parent != tg && parent->gl == g ? &parent->prng : &g->prng;
  if (tid != 0)
    lj_prng_derive(&tg->prng, parent_prng, tid);
}

static int tg_fini_thread(global_State *g, TGState *tg, int terminal)
{
  uint8_t expect;
  if (!tg)
    return 1;
  /* LIVE/RETRY->BUSY is one physical-finalization attempt. RETRY keeps the
  ** enclosing TG authoritative when an inner HugeTab/arena certificate
  ** refuses teardown; DONE release-publishes every pointer clear and unmap.
  ** Valid reclaimers are serialized, so observing BUSY is still an ownership
  ** violation rather than a reason to wait. */
  for (;;) {
    expect = lj_tg_fini_state_acq(tg);
    if (expect == TG_FINI_DONE)
      return 1;
    if (expect == TG_FINI_BUSY ||
	(expect != TG_FINI_LIVE && expect != TG_FINI_RETRY))
      abort();
    if (lj_tg_fini_state_cas(tg, &expect, TG_FINI_BUSY))
      break;
  }
#if LJ_HASJIT
  /* BUSY is the first destructive arbiter for the whole TG. In particular,
  ** two reclaim paths must never race the CLOSED->FREE event-slot transition.
  ** A retained CLOSED reader is a retryable refusal, while ACTIVE/BUILDING is
  ** fail-stop corruption inside sessions_fini(). */
  if (!lj_jit_event_sessions_fini(g, tg)) {
    lj_tg_fini_state_rel(tg, TG_FINI_RETRY);
    return 0;
  }
#endif
#if LJ_HASFFI
  /* Physical teardown has no recovery path for a generated return PC or its
  ** published roots. Detach should have proved this already; terminal orphan
  ** cleanup repeats the fail-stop invariant before freeing any TG storage. */
  lj_ffi_native_frame_fini(tg);
#endif
  /* PRE is non-destructive except for exact count-zero C|P reconciliation.
  ** It keeps a blocked attempt retryable before owner-private roots/buffers
  ** are discarded. Joined-world callers exclude a new lawful publisher after
  ** this certificate pass. */
  if (terminal && lj_tg_flags_test_acq(tg, TGF_HUGETAB) &&
      !lj_arena_hugetab_terminal_ready(&tg->huge)) {
    lj_tg_fini_state_rel(tg, TG_FINI_RETRY);
    return 0;
  }
  if (lj_tg_flags_test_acq(tg, TGF_ARENA_INTERNAL) &&
      !lj_arena_alloc_terminal_ready(&tg->alloc)) {
    lj_tg_fini_state_rel(tg, TG_FINI_RETRY);
    return 0;
  }
  lj_profile_drop_dump(g, tg);
  if (lj_tg_flags_test_acq(tg, TGF_HUGETAB)) {
    int done;
    if (terminal) {
      uint32_t unmapped;
      done = lj_arena_hugetab_fini_all_try(&tg->huge, &unmapped);
      UNUSED(unmapped);
    } else {
      done = lj_arena_hugetab_fini_try(&tg->huge);
    }
    if (!done) {
      lj_tg_fini_state_rel(tg, TG_FINI_RETRY);
      return 0;
    }
    lj_tg_flags_and_rlx(tg, (uint8_t)~TGF_HUGETAB);
    lj_arena_allocd_sethugetab(&tg->allocd, NULL);
  }
  lj_str_flush_num_credit(g, tg);
  tg_root_anchor_fini(g, tg);
  lj_tg_fini_ssb(tg);
  lj_buf_free(g, &tg->tmpbuf);
  lj_buf_init(NULL, &tg->tmpbuf);
  if (!lj_arena_alloc_fini_try(&tg->alloc)) {
    lj_tg_fini_state_rel(tg, TG_FINI_RETRY);
    return 0;
  }
  lj_tg_fini_state_rel(tg, TG_FINI_DONE);
  return 1;
}

int lj_tg_fini_thread(global_State *g, TGState *tg)
{
  return tg_fini_thread(g, tg, 0);
}

static void tg_adopt_gc2_phase(global_State *g, TGState *tg)
{
  uint32_t phase = gc2_phase_acq(g);
  if (phase == LJ_GC2_MARK || phase == LJ_GC2_WEAK) {
    lj_tg_mark_active_rel(tg, 1);
    lj_tg_alloc_black_rel(tg, 1);
  } else if (phase == LJ_GC2_SWEEP) {
    lj_tg_mark_active_rel(tg, 0);
    lj_tg_alloc_black_rel(tg, (uint8_t)(gc2_cycle_sweep_minor_acq(g) == 0));
  } else {
    lj_tg_mark_active_rel(tg, gc2_generational_acq(g) != 0);
    lj_tg_alloc_black_rel(tg, 0);
  }
}

static int tg_attach_trace_boundary_live(global_State *g)
{
  return gc2_hs_leader_acq(g) != 0 &&
	 (gc2_hs_actions_acq(g) &
	  (LJ_GC2_HS_EXIT_TRACES|LJ_GC2_HS_FLUSHJ)) != 0;
}

static void tg_attach_wait_trace_boundary(global_State *g, TGState *tg)
{
  uint32_t leader;
  while (tg_attach_trace_boundary_live(g) &&
	 (leader = gc2_hs_leader_acq(g)) != 0) {
    if (lj_tg_reqmask_acq(tg) != 0 || lj_tg_poll_acq(tg) != 0) {
      /* Attach is a lifecycle boundary, not proof that this thread owns the
      ** published lua_State yet. TG-only acknowledgement covers the same
      ** private roots without reading or restoring an unclaimed stack. */
      (void)lj_safepoint_poll_tg(tg);
      continue;
    }
    if (leader == LJ_SAFEPOINT_RESUMABLE_LEADER &&
	lj_gc2_resumable_epoch_continue(g))
      continue;
    gc2_hs_leader_futex_wait(g, leader, 1000000);
  }
}

static void tg_attach_catchup(global_State *g, TGState *tg)
{
  uint64_t epoch = gc2_hs_epoch_acq(g);
  uint32_t pending = gc2_hs_pending_acq(g);
  uint32_t actions = pending ? gc2_hs_actions_acq(g) : 0;
  lj_tg_hs_epoch_ack_store_rlx(tg, epoch);
  if (actions) {
    lj_safepoint_apply_tg(g, tg, actions);
    lj_tg_reqmask_rel(tg, 0);
    lj_tg_poll_rel(tg, 0);
    lj_tg_hs_epoch_ack_rel(tg, epoch);  /* 09 section 9.3 self-ack. */
    if (actions & (LJ_GC2_HS_EXIT_TRACES|LJ_GC2_HS_FLUSHJ))
      tg_attach_wait_trace_boundary(g, tg);
  }
}

/* A pinned authority permanently vetoes scanner acknowledgement but must not
** turn stable-registry publication or teardown into a progress lock. */
static LJ_AINLINE void tg_table_topology_changed(global_State *g)
{
  if (g)
    (void)lj_gc2_table_topology_changed(&g->gc2.table_token_topology);
}

static int tg_registry_link_attaching(global_State *g, TGState *tg)
{
  LJTGRegistrySlot *head;
  LJTGRegistrySlot *slot = NULL;
  LJTGRegistryKey key;
  LJTGSlotSnap snap;
  int reused = 0;
#if defined(LJ_GC2_TEST_HELPERS)
  if (gc2_tg_registry_test_fail_alloc_xchg(g, 0) == 0)
#endif
  {
    for (slot = gc2_tg_registry_head_acq(g); slot;
	 slot = lj_tgregistry_slot_next_all(slot)) {
      snap = lj_tgslot_snapshot(&slot->token);
      if (snap.state == LJ_TGSLOT_EMPTY && snap.incarnation != UINT64_MAX &&
	  lj_tgregistry_try_claim(slot, &key, &snap) == LJ_TGSLOT_OK) {
	reused = 1;
	break;
      }
    }
    if (!slot)
      slot = (LJTGRegistrySlot *)malloc(sizeof(*slot));
  }
  if (!slot) {
    (void)gc2_tg_registry_alloc_failures_add(g, 1);
    gc2_tg_registry_incomplete_rel(g, 1);
    lj_tg_registry_shadow_missed_rel(tg, 1);
    return 0;
  }
  if (!reused && (!lj_tgregistry_slot_init_unpublished(slot, 0, NULL) ||
      lj_tgregistry_try_claim(slot, &key, &snap) != LJ_TGSLOT_OK))
    abort();  /* An unpublished slot cannot contend. */
  /* EMPTY is published only after all old arena wake routes have moved or
  ** disappeared. The claimed incarnation now owns this wake word. */
  la_store32_rlx(&slot->plain_free_pending, 0);
  /* A reused slot is already visible. Initialize the reverse key and wake
  ** routes before its release CAS makes the replacement body borrowable. */
  tg->registry_key = key;
  if (lj_tg_flags_test_acq(tg, TGF_ARENA_INTERNAL))
    lj_arena_alloc_bind_plain_free_wake(&tg->alloc);
  /* A legacy-only missed attach may retry idempotently. Clear its per-body
  ** exception before publishing the replacement body. */
  lj_tg_registry_shadow_missed_rel(tg, 0);
  if (lj_tgregistry_try_publish_body(&key, tg, &snap) != LJ_TGSLOT_OK)
    abort();
  if (reused) {
    tg_table_topology_changed(g);
    return 1;
  }
  for (;;) {
    head = gc2_tg_registry_head_acq(g);
    /* The slot is still private after a failed head CAS, so next_all may be
    ** refreshed. The successful release CAS is its one immutable-link LP. */
    slot->next_all = head;
    if (gc2_tg_registry_head_cas(g, &head, slot)) {
      tg_table_topology_changed(g);
      break;
    }
  }
  (void)gc2_tg_registry_nodes_add(g, 1);
  return 1;
}

static int tg_registry_publish_live(TGState *tg)
{
  for (;;) {
    LJTGSlotSnap snap;
    LJTGSlotResult result;
    if (!lj_tgregistry_key_valid(&tg->registry_key))
      return 0;
    result = lj_tgregistry_try_publish(&tg->registry_key, &snap);
    if (result == LJ_TGSLOT_OK)
      return 1;
    if (result == LJ_TGSLOT_LOST)
      continue;
    return 0;
  }
}

void lj_tg_attach(global_State *g, TGState *tg)
{
  TGState *head;
  int new_slot;
  if (!g || !tg)
    return;
  if (lj_tg_flags_test_acq(tg, TGF_DEAD))
    abort();  /* A completed detach/RETIRE is terminal for this TG body. */
  if (!lj_thr_tg_bind_current(tg))
    abort();  /* Lifecycle publication is owned by this physical actor. */
  new_slot = !lj_tgregistry_key_valid(&tg->registry_key);
  if (new_slot) {
    if (lj_gc2_rootdesc_snapshot(&tg->root_desc, NULL) !=
	LJ_GC2_ROOTDESC_SNAPSHOT_IDLE)
      abort();  /* Attach publication requires an empty root descriptor. */
    /* Stable enumeration is intentionally disabled in this shadow slice.
    ** Preserve the legacy attach/root behavior until exact descriptors and a
    ** borrow-carrying scanner can make ATTACHING an authoritative root state. */
    if (!tg_registry_link_attaching(g, tg))
      new_slot = 0;  /* Shadow OOM preserves the unchanged legacy attach. */
  } else {
    LJTGSlotSnap snap;
    if (lj_tgregistry_key_snapshot(&tg->registry_key, &snap) !=
	LJ_TGSLOT_OK || (snap.state != LJ_TGSLOT_ATTACHING &&
			 snap.state != LJ_TGSLOT_LIVE))
      abort();  /* Reattaching a retired TG body is not a valid lifecycle. */
  }
  lj_tg_poll_store_rlx(tg, 0);
  lj_tg_profile_request_store_rlx(tg, 0);
  lj_tg_reqmask_store_rlx(tg, 0);
  tg_adopt_gc2_phase(g, tg);  /* Join the collection already in progress. */
  tg_attach_catchup(g, tg);
  tg_hotcount_test_pause_after_catchup();
  lj_tg_flags_and_rlx(tg, (uint8_t)~TGF_DEAD);
  do {
    TGState *cur;
    head = gc2_tg_list_acq(g);  /* 05 section 5.4.1. */
    for (cur = head; cur != NULL;) {
      TGState *next = lj_tg_next_acq(cur);
      if (cur == tg) {
	if (next == tg)
	  lj_tg_next_rel(tg, NULL);
	if (lj_tgregistry_key_valid(&tg->registry_key) &&
	    !tg_registry_publish_live(tg))
	  abort();
#if LJ_HASJIT
	(void)lj_dispatch_hotcount_apply_tg(g, tg);
#endif
	return;
      }
      if (next == cur)
	break;
      cur = next;
    }
    lj_tg_next_rel(tg, head);
  } while (!gc2_tg_list_cas(g, &head, tg));  /* 05 section 5.4.1 CAS-prepend. */
  gc2_n_threads_add_rlx(g, 1);  /* Live TG count; list keeps dead nodes. */
#if LJ_HASJIT
  /* A reset generation can be published after pre-list catch-up while the
  ** handshake's final legacy-list scan still misses this TG. Rechecking only
  ** after the successful list CAS closes that window in both directions. The
  ** SC fence pairs with the publisher's post-generation fence: either a
  ** pre-fence publication is consumed here or its handshake sees this list
  ** insertion and signals the TG. */
  la_fence_seq();
  (void)lj_dispatch_hotcount_apply_tg(g, tg);
#endif
  tg_attach_wait_trace_boundary(g, tg);
  (void)lj_gc_flush_root_pending(g);
  if (lj_tgregistry_key_valid(&tg->registry_key) &&
      !tg_registry_publish_live(tg))
    abort();
}

int lj_tg_registry_detach_begin(global_State *g, TGState *tg)
{
  if (!tg)
    return 0;
#if LJ_HASJIT
  if (!g || tg->gl != g)
    return 0;
  {
    LJJitOwnerWord word = jit_owner_word_acq(g);
    uint32_t tid = lj_tg_tid_acq(tg);
    if ((tid != 0 && (jit_owner_token(word) == tid ||
		      jit_owner_lifecycle(word) == tid)) ||
	!lj_jit_event_sessions_logical_detach_ready(tg))
      return 0;
  }
#else
  UNUSED(g);
#endif
  if (lj_tg_registry_shadow_missed_acq(tg))
    return 1;  /* Shadow lifecycle is unavailable; legacy gates stay exact. */
  if (!lj_tgregistry_key_valid(&tg->registry_key))
    return 0;
  for (;;) {
    LJTGSlotSnap snap;
    LJTGSlotResult result =
      lj_tgregistry_key_snapshot(&tg->registry_key, &snap);
    if (result != LJ_TGSLOT_OK)
      return 0;
    if (snap.state == LJ_TGSLOT_DETACHING ||
	snap.state == LJ_TGSLOT_RETIRED)
      return 1;
    if (snap.state != LJ_TGSLOT_LIVE)
      return 0;
    result = lj_tgregistry_try_detach(&tg->registry_key, &snap);
    if (result == LJ_TGSLOT_OK)
      return 1;
    if (result != LJ_TGSLOT_LOST)
      return 0;
  }
}

static int tg_registry_retire(TGState *tg)
{
  if (!tg || !lj_tgregistry_key_valid(&tg->registry_key))
    return 0;
  for (;;) {
    LJTGSlotSnap snap;
    LJTGSlotResult result =
      lj_tgregistry_key_snapshot(&tg->registry_key, &snap);
    if (result != LJ_TGSLOT_OK)
      return 0;
    if (snap.state == LJ_TGSLOT_RETIRED)
      return 1;
    if (snap.state != LJ_TGSLOT_DETACHING)
      return 0;
    result = lj_tgregistry_try_retire(&tg->registry_key, &snap);
    if (result == LJ_TGSLOT_OK)
      return 1;
    if (result != LJ_TGSLOT_LOST)
      return 0;
  }
}

void lj_tg_detach(global_State *g, TGState *tg)
{
  uint8_t oldflags;
  lua_State *cur_L, *thread_L;
  if (!g || !tg)
    return;
  if (lj_tg_flags_test_acq(tg, TGF_DEAD))
    return;  /* Completed detach already published terminal actor state. */
  if (lj_thr_actor_current() == 0 ||
      lj_tg_actor_acq(tg) != lj_thr_actor_current())
    abort();  /* Detach is an owner-thread operation, never remote teardown. */
#if LJ_HASJIT
  /* This is the first subsystem teardown check. The exact target tid may be in
  ** neither owner-word half and no slot may still be BUILDING/ACTIVE. CLOSED
  ** readers retain GC2 SMR, so logical detach may publish DEAD while physical
  ** finalization keeps retrying until strict fini() succeeds. */
  {
    LJJitOwnerWord word = jit_owner_word_acq(g);
    uint32_t tid = lj_tg_tid_acq(tg);
    if ((tid != 0 && (jit_owner_token(word) == tid ||
		      jit_owner_lifecycle(word) == tid)) ||
	!lj_jit_event_sessions_logical_detach_ready(tg))
      abort();
  }
#endif
#if LJ_HASFFI
  lj_ffi_native_frame_fini(tg);
#endif
  /* A table-vector pin names raw generation storage. Detaching its TG would
  ** make the owner-written publication disappear from reclamation scans while
  ** a C frame could still dereference that storage. This is an internal scope
  ** leak and cannot be recovered by publishing DEAD. */
  if (lj_tg_tab_read_depth_acq(tg) != 0 || lj_tg_lexstate_acq(tg) != NULL ||
      lj_tg_strtab_active_depth_acq(tg) != 0 ||
      lj_tg_strq_active_depth_acq(tg) != 0 ||
      la_loadptr_acq((void *const *)&tg->str_source_pin) != NULL)
    abort();
  /* DETACHING closes lifecycle publication before the first descriptor root
  ** or raw TLS-facing hint is cleared. It remains borrowable until RETIRED. */
  if (!lj_tg_registry_detach_begin(g, tg))
    return;  /* Fail closed: never publish DEAD past a malformed slot. */
  if (lj_gc2_rootdesc_snapshot(&tg->root_desc, NULL) !=
      LJ_GC2_ROOTDESC_SNAPSHOT_IDLE)
    abort();  /* The owner must finish its descriptor before final detach. */
  thread_L = lj_tg_load_thread_L(tg);
  cur_L = lj_tg_load_cur_L(tg);
  if (lj_tg_reqmask_acq(tg) != 0 || lj_tg_poll_acq(tg) != 0)
    /* Callers may release state ownership and clear tg_hint before detach.
    ** Service the exact leaving TG without rediscovering it through L2TG. */
    (void)lj_safepoint_poll_tg(tg);
  (void)lj_gc_flush_root_pending(g);
  (void)lj_gc2_flush_ssb_detach(g, tg);  /* Terminal, allocation-free flush. */
  (void)lj_gc2_flush_alloc(g, tg);  /* 04 section 4.8 detach accounting. */
  lj_str_flush_num_credit(g, tg);
  /* tmpbuf is owner-private transient storage. Detach is its final owner
  ** boundary, so release it while this TG is still a live registry lookup;
  ** global root scans no longer need a dead-storage exception and later
  ** allocator transfer/finalization sees an idempotently empty buffer. */
  lj_profile_drop_dump(g, tg);
  lj_buf_free(g, &tg->tmpbuf);
  lj_buf_init(NULL, &tg->tmpbuf);
  /* Clear every remotely sampled owner publication before DEAD becomes
  ** visible. Subsequent foreign state-release cleanup remains protected by
  ** mt_live, which prevents physical registry reclamation until that lookup
  ** and every other VM access is complete. */
  /* Detach can run after the carrier was released for a new actor. Only the
  ** current paired owner can inspect or clear the carrier's private hint. */
  if (lj_tg_owns_state_acq(tg, cur_L) && cur_L->tg_hint == tg)
    cur_L->tg_hint = NULL;
  if (thread_L != cur_L && lj_tg_owns_state_acq(tg, thread_L) &&
      thread_L->tg_hint == tg)
    thread_L->tg_hint = NULL;
  lj_tg_store_cur_L(tg, NULL);
  lj_tg_store_thread_L(tg, NULL);
  lj_tg_store_thread_ud(tg, NULL);
  la_storeptr_rel((void **)&tg->ffi_xsave_root, NULL);
  la_store32_rel(&tg->ffi_xsave_baseslot, 0);
  la_store32_rel(&tg->ffi_xsave_nslots, 0);
  lj_tg_in_native_store_rlx(tg, 0);
#if LJ_HASJIT
  lj_tg_store_jit_base(tg, NULL);
#endif
#if LJ_HASFFI
  lj_tg_ffi_call_func_rel(tg, NULL);
  /* Callback leave/unwind normally clears this transient carrier root. Detach
  ** is the final publication boundary, so enforce the invariant before DEAD in
  ** case an error path reached teardown between prepare and frame setup. */
  if (ccallback_depth_acq(&tg->cb) != 0)
    abort();
  ccallback_L_rel(&tg->cb, NULL);
  ccallback_slot_rel(&tg->cb, 0);
  ccallback_auto_detach_rel(&tg->cb, 0);
  ccallback_native_had_stopreq_rel(&tg->cb, 0);
#endif
  /* POSIX profiling samples the current TLS TG from a signal handler. Since
  ** delivery is same-thread, clearing TLS before the registry retirement LP
  ** guarantees that a handler either finishes against the still-live TG or
  ** observes NULL; it can never retain a post-decrement raw pointer. */
  if (lj_thr_get_tg() == tg)
    lj_thr_set_tg(NULL);
  /* RETIRED is only a registry admission close. Legacy list/SMR/raw-holder
  ** predicates remain mandatory before any TG body can be reclaimed. A
  ** shadow-missed TG never acquired a stable registry key and is the sole
  ** documented exception. Once a valid-key detach reached DETACHING, failure
  ** to publish RETIRED is an internal lifecycle split: fail-stop while this
  ** physical actor still owns the TG instead of publishing transferable zero. */
  if (!lj_tg_registry_shadow_missed_acq(tg) && !tg_registry_retire(tg))
    abort();
  /* Every owner-private publication is now closed and raw/signal discovery was
  ** cleared above. Permanently leave the zero/handoff CAS domain before DEAD:
  ** a binder which sampled the old live flag can observe only the old actor or
  ** this terminal sentinel, never a resurrectable zero. */
  if (!lj_thr_tg_retire_current(tg))
    abort();
  la_fence_rel();
  oldflags = lj_tg_flags_or_rlx(tg, TGF_DEAD);  /* 05 section 5.4.1. */
  (void)lj_safepoint_retire_dead_tg(g, tg);
  if (!(oldflags & TGF_DEAD))
    (void)gc2_n_threads_sub_acqrel(g, 1);
}

/* Called only by the legacy TG-list writer after all of its existing global,
** SMR, worker, allocator and raw-holder predicates succeeded. The stable token
** is an additional negative veto for already-admitted registry borrows; it is
** never sufficient positive authority to reclaim a TG body. */
static int tg_registry_reclaim_begin(TGState *tg, LJTGRegistryKey *keyp)
{
  LJTGRegistryBodySnap body;
  LJTGSlotSnap snap;
  LJTGSlotResult result;
  void *reclaim_body = NULL;
  if (!tg || !keyp)
    return 0;
  if (lj_tg_registry_shadow_missed_acq(tg)) {
    keyp->slot = NULL;
    keyp->incarnation = LJ_TGSLOT_INCARNATION_NONE;
    return 1;
  }
  if (!lj_tgregistry_key_valid(&tg->registry_key))
    return 0;
  *keyp = tg->registry_key;
  result = lj_tgregistry_key_snapshot(keyp, &snap);
  if (result != LJ_TGSLOT_OK)
    return 0;
  if (snap.state == LJ_TGSLOT_RECLAIMING && snap.lease_count == 0) {
    body = lj_tgregistry_slot_body_snapshot(keyp->slot);
    return body.body == tg && body.incarnation == keyp->incarnation;
  }
  if (snap.state != LJ_TGSLOT_RETIRED)
    return 0;
  result = lj_tgregistry_try_reclaim(keyp, &reclaim_body, &snap);
  return result == LJ_TGSLOT_OK && reclaim_body == tg;
}

static void tg_registry_reclaim_finish(global_State *g,
				       const LJTGRegistryKey *key)
{
  for (;;) {
    LJTGSlotSnap snap;
    LJTGSlotResult result = lj_tgregistry_try_clear(key, &snap);
    if (result == LJ_TGSLOT_OK) {
      /* The helper may report an idempotent EMPTY observation. A conservative
      ** extra epoch step is harmless and keeps the hidden body-clear CAS
      ** fail-closed without changing the generic registry primitive. */
      tg_table_topology_changed(g);
      return;
    }
    if (result != LJ_TGSLOT_LOST)
      abort();  /* RECLAIMING rejects all borrowers; mismatch is corruption. */
  }
}

static int tg_transfer_dead_alloc(global_State *g, TGState *tg)
{
  TGState *main_tg = g ? g->main_tg : NULL;
  if (!lj_tg_flags_test_acq(tg, TGF_ARENA_INTERNAL))
    return 1;
  if (!main_tg || !lj_tg_flags_test_acq(main_tg, TGF_ARENA_INTERNAL))
    return 0;
  if (lj_tg_flags_test_acq(tg, TGF_HUGETAB)) {
    if (!lj_tg_flags_test_acq(main_tg, TGF_HUGETAB) ||
	!lj_arena_hugetab_transfer(&main_tg->huge, &tg->huge,
				   lj_arena_alloc_owner_acq(&main_tg->alloc)))
      return 0;
    if (!lj_arena_hugetab_fini_try(&tg->huge))
      return 0;
    lj_tg_flags_and_rlx(tg, (uint8_t)~TGF_HUGETAB);
    lj_arena_allocd_sethugetab(&tg->allocd, NULL);
  }
  (void)lj_arena_alloc_transfer(&main_tg->alloc, &tg->alloc);
  tg->dead_plain_prev = NULL;
  lj_arena_allocd_init(&tg->allocd, &tg->alloc, &tg->prng, 0);
  lj_tg_flags_and_rlx(tg, (uint8_t)~TGF_ARENA_INTERNAL);
  return 1;
}

static int tg_reclaim_dead_admissible(global_State *g, int terminal)
{
  if (!g || gc2_n_threads_acq(g) != 1 ||
      gc2_hs_pending_acq(g) != 0 || gc2_hs_leader_acq(g) != 0 ||
      mt_live_acq(g) != 0 ||
      mt_entering_acq(g) != 0 || gc2_n_workers_acq(g) != 0 ||
      gc2_worker_active_acq(g) != 0)
    return 0;
  if (terminal)
    return mt_shutdown_acq(g) != 0;
  return g->main_tg && G2TG(g) == g->main_tg;
}

static int tg_reclaim_writer_try(global_State *g, int terminal)
{
  uint32_t expect = LJ_GC2_SMR_OPEN;
  if (!tg_reclaim_dead_admissible(g, terminal) ||
      !gc2_smr_reclaiming_cas(g, &expect, LJ_GC2_SMR_TG_EXCLUSIVE))
    return 0;
  /* Publish the shared metadata-reclaim gate before testing readers. A reader
  ** already inside keeps its counted lease and makes this pass abandon; a new
  ** reader observes the gate and backs out. GC workers use the inverse
  ** worker_active/reclaiming protocol, so this writer never waits for either. */
  if (gc2_smr_readers_acq(g) != 0 ||
      !tg_reclaim_dead_admissible(g, terminal)) {
    gc2_smr_reclaiming_rel(g, LJ_GC2_SMR_OPEN);
    return 0;
  }
  expect = 0;
  if (!gc2_tg_reclaiming_cas(g, &expect, 1)) {
    gc2_smr_reclaiming_rel(g, LJ_GC2_SMR_OPEN);
    return 0;
  }
  /* The TG gate excludes attach/list writers; the second full recheck closes
  ** both admission races before any next_tg link or TG body can be removed. */
  if (gc2_smr_readers_acq(g) != 0 ||
      !tg_reclaim_dead_admissible(g, terminal)) {
    gc2_tg_reclaiming_rel(g, 0);
    gc2_smr_reclaiming_rel(g, LJ_GC2_SMR_OPEN);
    return 0;
  }
  return 1;
}

static void tg_reclaim_writer_leave(global_State *g)
{
  lj_assertG(gc2_smr_reclaiming_acq(g) == LJ_GC2_SMR_TG_EXCLUSIVE,
	     "TG reclaimer lost exclusive registry mode");
  gc2_tg_reclaiming_rel(g, 0);
  gc2_smr_reclaiming_rel(g, LJ_GC2_SMR_OPEN);
}

static int tg_terminal_pending_roots_empty(global_State *g)
{
  TGState *tg;
  if (lj_gcroot_pending_hint_acq(g) != 0)
    return 0;
  for (tg = gc2_tg_list_acq(g); tg != NULL; tg = lj_tg_next_acq(tg))
    if (lj_tg_gcroot_pending_owner_acq(tg) !=
	  (uint32_t)LJ_TG_ROOT_PENDING_IDLE ||
	lj_tg_gcroot_pending_acq(tg) != NULL ||
	lj_tg_gcroot_pending_after_main_acq(tg) != NULL)
      return 0;
  return 1;
}

static int tg_lua_storage_owner_follows(TGState *tg, uint32_t owner_tid)
{
  TGState *cur;
  uint32_t n = 0;
  if (!tg || owner_tid == 0 || owner_tid == lj_tg_tid_acq(tg))
    return 0;
  for (cur = lj_tg_next_acq(tg); cur != NULL; cur = lj_tg_next_acq(cur)) {
    if (lj_tg_tid_acq(cur) == owner_tid)
      return 1;
    if (cur == lj_tg_next_acq(cur) || ++n >= 1000000u)
      return 0;
  }
  return 0;
}

static int tg_worker_retired_contains(global_State *g, TGState *target)
{
  TGState *tg;
  uint32_t n = 0;
  for (tg = (TGState *)gc2_worker_tg_retired_acq(g);
       tg != NULL; tg = lj_tg_worker_retire_next_acq(tg)) {
    if (tg == target)
      return 1;
    if (tg == lj_tg_worker_retire_next_acq(tg) || ++n >= 1000000u)
      return 0;
  }
  return 0;
}

void lj_tg_reclaim_empty_wake(global_State *g)
{
  TGState *main_tg = g->main_tg;
  if (main_tg && la_load32_acq(&main_tg->dead_tg_debt) &&
      gc2_phase_acq(g) == LJ_GC2_IDLE && !mt_shutdown_acq(g) &&
      lj_gc_auto_running(g))
    lj_tg_checkpoint_request(main_tg, LJ_VM_TG_REAP);
}

void lj_tg_reclaim_empty_defer(global_State *g, TGState *tg)
{
  /* The handle has released its raw ownership before DEFER_FREE becomes
  ** visible to another actor. Don't access the TG after this publication. */
  (void)la_or8_acqrel(&tg->tg_flags, TGF_DEFER_FREE);
  la_store32_rel(&g->main_tg->dead_tg_debt, 1);
  lj_tg_reclaim_empty_wake(g);
}

void lj_tg_dead_read_checkpoint(TGState *tg)
{
  TGState *main_tg = tg && tg->gl ? tg->gl->main_tg : NULL;
  uint64_t epoch;
  if (!main_tg || tg == main_tg)
    return;
  epoch = la_load64_acq(&main_tg->dead_tg_epoch);
  if (epoch != la_load64_acq(&tg->dead_tg_epoch)) {
    la_store64_rel(&tg->dead_tg_epoch, epoch);
    lj_tg_reclaim_empty_wake(tg->gl);
  }
}

/* Only a detached empty allocator needs no ownership transfer. The GC worker
** claim excludes sweep relocation between the private allocator lists. The
** HugeTab remains mapped until the registry-reader grace period finishes. */
static int tg_detached_storage_empty(TGState *tg)
{
  uint32_t k;
  if (!lj_tg_flags_all_acq(tg, TGF_DEAD|TGF_LUA_ALLOC|TGF_DEFER_FREE) ||
      !lj_tgregistry_key_valid(&tg->registry_key) ||
      lj_tg_actor_acq(tg) != LJ_THR_ACTOR_RETIRED ||
      lj_tg_ssb_refs_acq(tg) || lj_tg_root_anchor_top_acq(tg) ||
      lj_tg_gcroot_pending_owner_acq(tg) != LJ_TG_ROOT_PENDING_IDLE ||
      lj_tg_gcroot_pending_acq(tg) || lj_tg_gcroot_pending_after_main_acq(tg))
    return 0;
  for (k = 0; k < LJ_ARENA_NKINDS; k++) {
    if (tg->alloc.owned[k] || tg->alloc.needsweep[k] || tg->alloc.quarantine[k] ||
	lj_arena_alloc_reclaimed_head(&tg->alloc, k))
      return 0;
  }
  return !lj_arena_alloc_empty_reclaimed_head(&tg->alloc) &&
    lj_arena_hugetab_is_empty(&tg->huge);
}

enum { TG_REAP_BATCH = 8 };

static int tg_unlink_empty_dead(global_State *g, TGState *main_tg)
{
  TGState *tg, *prev = NULL;
  uint64_t epoch = la_load64_acq(&main_tg->dead_tg_epoch);
  uint32_t unlinked = 0;
  int remaining = 0;
  if (epoch == UINT64_MAX || gc2_tg_registry_incomplete_acq(g))
    return 0;
  if (!lj_gc2_tg_unlink_try(g))
    return 1;
  epoch++;
  for (tg = gc2_tg_list_acq(g); tg && unlinked < TG_REAP_BATCH;) {
    TGState *next = lj_tg_next_acq(tg);
    LJTGRegistryKey key;
    if (next == tg)
      break;
    if (lj_tg_flags_test_acq(tg, TGF_DEFER_FREE))
      remaining = 1;
    if (tg_detached_storage_empty(tg) && tg_registry_reclaim_begin(tg, &key)) {
      if (prev) {
	lj_tg_next_rel(prev, next);
      } else {
	TGState *expected = tg;
	if (!gc2_tg_list_cas(g, &expected, next))
	  break;  /* A concurrent attach prepended a new head. */
      }
      /* Old readers can finish through this TG's original next_tg link.
      ** Subsequent readers of the published unlink epoch see the new list. */
      tg->dead_tg_unlinked_epoch = epoch;
      lj_tg_worker_retire_next_rel(tg, NULL);
      if (main_tg->dead_tg_tail)
	lj_tg_worker_retire_next_rel(main_tg->dead_tg_tail, tg);
      else
	main_tg->dead_tg_head = tg;
      main_tg->dead_tg_tail = tg;
      unlinked++;
    } else {
      prev = tg;
    }
    tg = next;
  }
  if (unlinked) {
    /* A peer can acknowledge as soon as it reads the new epoch. Keep the
    ** durable wake request published before exposing that acknowledgment. */
    la_store32_rel(&main_tg->dead_tg_debt, 1);
    la_store64_rel(&main_tg->dead_tg_epoch, epoch);
    /* An executing peer may have no string or GC work to bring it back to
    ** a rooted checkpoint. Request a dispatch turn, never a synchronous
    ** handshake. Only the peer can certify that its C cursors are gone. */
    for (tg = gc2_tg_list_acq(g); tg; tg = lj_tg_next_acq(tg)) {
      uint8_t flags = lj_tg_flags_acq(tg);
      if (tg != main_tg && !(flags & TGF_DEAD) &&
          (flags & (TGF_LUA_ALLOC|TGF_HEAP)))
        lj_tg_grace_request(tg);
    }
  }
  lj_gc2_tg_unlink_end(g, unlinked != 0);
  if (unlinked && gc2_n_threads_acq(g) == 1)
    lj_tg_reclaim_empty_wake(g);
  return remaining;
}

static int tg_dead_grace_done(global_State *g, TGState *main_tg, uint64_t epoch)
{
  TGState *tg;
  uint32_t active = 0, mutators = 0, workers = gc2_n_workers_acq(g);
  if (mt_entering_acq(g) ||
      (workers && (gc2_worker_started_acq(g) != workers ||
		   gc2_worker_exited_acq(g) != 0)))
    return 0;
  for (tg = gc2_tg_list_acq(g); tg; tg = lj_tg_next_acq(tg)) {
    uint8_t flags = lj_tg_flags_acq(tg);
    if (flags & TGF_DEAD)
      continue;
    active++;
    if (tg == main_tg)
      continue;
    if (flags & (TGF_LUA_ALLOC|TGF_HEAP))
      mutators++;
    if (la_load64_acq(&tg->dead_tg_epoch) < epoch)
      return 0;
  }
  /* An entrant may have sampled the old list before CAS-prepending itself.
  ** Count the published cohort. The final census holds pool control. */
  return active == gc2_n_threads_acq(g) && mutators == mt_live_acq(g) &&
    !mt_entering_acq(g);
}

static void tg_worker_control_leave(global_State *g)
{
  gc2_worker_control_rel(g, 0);
  gc2_worker_control_futex_wake(g, 0x7fffffff);
}

static uint32_t tg_finish_empty_dead(global_State *g, int terminal)
{
  TGState *main_tg = g->main_tg, *tg = main_tg->dead_tg_head;
  TGState *batch[TG_REAP_BATCH];
  uint32_t expect = 0, n = 0, i;
  if (!tg || (!terminal && !tg_dead_grace_done(g, main_tg,
					tg->dead_tg_unlinked_epoch)) ||
      !gc2_worker_control_cas(g, &expect, 1))
    return 0;
  /* A controller with no Lua TG may walk the raw registry during pool stop.
  ** Reserve its existing control gate without waiting, through withdrawal. */
  expect = LJ_GC2_SMR_OPEN;
  if (!gc2_smr_reclaiming_cas(g, &expect, LJ_GC2_SMR_TG_EXCLUSIVE))
    goto held;
  expect = 0;
  if (!gc2_tg_reclaiming_cas(g, &expect, 1)) {
    gc2_smr_reclaiming_rel(g, LJ_GC2_SMR_OPEN);
    goto held;
  }
  /* New attach/pool entrants cannot start an old raw walk between the
  ** grace census and withdrawal. Existing readers either acknowledge the
  ** unlink epoch or remain counted by SMR. */
  la_fence_seq();
  if (gc2_smr_readers_acq(g) || gc2_worker_active_acq(g) ||
      (!terminal && !tg_dead_grace_done(g, main_tg,
				      tg->dead_tg_unlinked_epoch))) {
    tg_reclaim_writer_leave(g);
    goto held;
  }
  /* All slots unlinked together have the same grace certificate. Withdraw
  ** one bounded batch under this admission, with no destructor or allocator
  ** work inside the gates. Never extend the certificate to a later epoch. */
  do {
    LJTGRegistryKey key = tg->registry_key;
    LJTGRegistryBodySnap body = lj_tgregistry_slot_body_snapshot(key.slot);
    if (!lj_tgregistry_body_snap_is(&body, tg, key.incarnation) ||
        !lj_tgregistry_body_cas(key.slot, &body, NULL, key.incarnation))
      abort();
    batch[n++] = tg;
    tg = lj_tg_worker_retire_next_acq(tg);
  } while (tg && n < TG_REAP_BATCH &&
           tg->dead_tg_unlinked_epoch == batch[0]->dead_tg_unlinked_epoch);
  main_tg->dead_tg_head = tg;
  if (!main_tg->dead_tg_head)
    main_tg->dead_tg_tail = NULL;
  tg_reclaim_writer_leave(g);
  tg_worker_control_leave(g);
  /* Both discovery paths are gone. No reader from the old list or the stable
  ** slot can still acquire the body, and its allocators contain no mappings. */
  for (i = 0; i < n; i++) {
    LJTGRegistryKey key = batch[i]->registry_key;
    if (!lj_tg_fini_thread(g, batch[i]))
      abort();
    lj_mem_freet(g, batch[i]);
    tg_registry_reclaim_finish(g, &key);
  }
  return n;
held:
  tg_worker_control_leave(g);
  return 0;
}

static uint32_t tg_reclaim_dead(global_State *g, int terminal, int orphan)
{
  TGState *prev, *tg;
  uint32_t reclaimed = 0;
  /* Flush before publishing the SMR writer gate. Root validation may itself
  ** take a registry read lease; doing it as the writer would self-deny. The
  ** late orphan path runs after the Lua stack and all objects are gone, so it
  ** must never try to repair/flush roots: close_state has already proved and
  ** published empty pending stacks at its earlier post-freeall boundary. */
  if (!tg_reclaim_dead_admissible(g, terminal))
    return 0;
  if (!orphan)
    (void)lj_gc_flush_root_pending(g);
  if (!tg_reclaim_writer_try(g, terminal))
    return 0;
  if (orphan && !tg_terminal_pending_roots_empty(g)) {
    tg_reclaim_writer_leave(g);
    return 0;
  }
restart:
  prev = NULL;
  tg = gc2_tg_list_acq(g);
  while (tg != NULL) {
    TGState *next = lj_tg_next_acq(tg);
    if (lj_tg_flags_test_acq(tg, TGF_DEAD)) {
      LJTGRegistryKey registry_key;
      uint8_t flags = lj_tg_flags_acq(tg);
      uint8_t heap_tg = (uint8_t)(flags & TGF_HEAP);
      uint8_t lua_tg = (uint8_t)(flags & TGF_LUA_ALLOC);
      uint8_t deferred_lua_tg = (uint8_t)
	((flags & (TGF_LUA_ALLOC|TGF_DEFER_FREE)) ==
	 (TGF_LUA_ALLOC|TGF_DEFER_FREE));
      if (lj_tg_actor_acq(tg) != LJ_THR_ACTOR_RETIRED)
	abort();  /* DEAD is published only after terminal actor retirement. */
      if ((heap_tg && lua_tg) ||
	  ((flags & TGF_DEFER_FREE) && !lua_tg))
	abort();
      if (lj_tg_ssb_refs_acq(tg) != 0) {
	lj_assertG(!orphan, "published SSB pin survived terminal freeall");
	prev = tg;  /* Published embedded nodes still name this TG storage. */
	tg = next;
	continue;
      }
	if (orphan && lua_tg) {
	  uint32_t storage_owner;
	  /* threading.spawn allocates the TG from its already-linked parent,
	  ** then the child CAS-prepends on attach. A retained TG's userdata
	  ** finalizer publishes DEFER_FREE; runtime parent reclamation instead
	  ** rewrites the storage header owner to the still-last main TG. Thus the
	  ** Lua TG body owner must occur strictly later in this newest-first list. */
	  if (!deferred_lua_tg || g->allocf != lj_arena_allocf)
	    abort();
	  storage_owner = lj_arena_owner_acq(lj_arena_of(tg));
	  if (!tg_lua_storage_owner_follows(tg, storage_owner))
	    abort();
	}
	if (orphan && !heap_tg && !lua_tg &&
	    !tg_worker_retired_contains(g, tg))
	  abort();  /* Only the embedded retire list may own unflagged storage. */
	/* Runtime reclamation preserves every allocation by moving ownership to
	** the main TG. After all GC/runtime destructors have run, the terminal
	** orphan pass instead destroys the now-dead allocator in place; this path
	** never depends on destination hugetab capacity. */
	/* RETIRED already closed new stable borrows. Consume the owner lease only
	** after the legacy writer gates hold and before mutating allocator state;
	** an admitted borrower makes this opportunistic pass retain the raw node. */
	if (!tg_registry_reclaim_begin(tg, &registry_key)) {
	  prev = tg;
	  tg = next;
	  continue;
	}
      if (!orphan && !tg_transfer_dead_alloc(g, tg)) {
	/* RECLAIMING is a safe closed-admission retry state. Keep raw-list
	** ownership until a later legacy writer can complete the transfer. */
	prev = tg;
	tg = next;
	continue;
      }
	if (orphan && !tg_fini_thread(g, tg, 1)) {
	  /* RECLAIMING is already closed to new stable borrowers. Keep both the
	  ** legacy-list link and raw storage owner for a later terminal retry; the
	  ** next reclaim_begin explicitly accepts this exact zero-lease state. */
	  prev = tg;
	  tg = next;
	  continue;
	}
      if (prev) {
	lj_tg_next_rel(prev, next);
      } else {
	TGState *expect = tg;
	if (!gc2_tg_list_cas(g, &expect, next))
	  goto restart;
      }
      lj_tg_next_rel(tg, NULL);
      tg->registry_key.slot = NULL;
      tg->registry_key.incarnation = LJ_TGSLOT_INCARNATION_NONE;
      lj_tg_registry_shadow_missed_rel(tg, 0);
      reclaimed++;
      if (heap_tg) {
	if (!orphan && !lj_tg_fini_thread(g, tg))
	  abort();
	free(tg);
	} else if (orphan && lua_tg) {
	/* freeall has destroyed the threading.thread userdata, so terminal
	** registry ownership supersedes its ordinary DEFER_FREE handoff. */
	lj_mem_freet(g, tg);
	} else if (deferred_lua_tg) {
	/* The threading.thread userdata relinquished this still-registered TG
	** while an embedded SSB publication pinned it. Its final reference has
	** now drained, so finish through the allocator which created the TG. */
	if (!lj_tg_fini_thread(g, tg))
	  abort();
	lj_mem_freet(g, tg);
      }
      /* The tagged body remains named only in non-borrowable RECLAIMING while
      ** this writer performs any finalization/free it owns. Unflagged workers
      ** and ordinary Lua-owned TGs instead retain a separate raw storage owner
      ** after unlink; zero stable borrows is established before their slot is
      ** cleared. The stable slot stays linked and can claim a new incarnation. */
      if (lj_tgregistry_key_valid(&registry_key))
	tg_registry_reclaim_finish(g, &registry_key);
      tg = next;
      continue;
    }
    prev = tg;
    tg = next;
  }
  tg_reclaim_writer_leave(g);
  return reclaimed;
}

uint32_t lj_tg_reclaim_dead(global_State *g)
{
  return tg_reclaim_dead(g, 0, 0);
}

uint32_t lj_tg_reclaim_empty_dead(global_State *g)
{
  uint32_t n = 0;
  TGState *main_tg;
  if (g && (main_tg = g->main_tg) != NULL && G2TG(g) == main_tg &&
      !mt_shutdown_acq(g) && gc2_phase_acq(g) == LJ_GC2_IDLE) {
    n = tg_finish_empty_dead(g, 0);
    if (!main_tg->dead_tg_head) {
      /* Consume prior debt before scanning. A concurrent handle finalizer
      ** can publish fresh debt behind this observation. A retained grace
      ** queue keeps its wake live until the old readers have answered. */
      (void)la_xchg32_acqrel(&main_tg->dead_tg_debt, 0);
      if (tg_unlink_empty_dead(g, main_tg))
	la_store32_rel(&main_tg->dead_tg_debt, 1);
    }
  }
  return n;
}

uint32_t lj_tg_reclaim_dead_terminal(global_State *g)
{
  uint32_t n = 0;
  /* A closing Lua universe may share its OS thread with another universe, so
  ** raw TLS legitimately need not name this GG's embedded main TG. Shutdown
  ** has already closed attach admission and joined every mutator/GC worker;
  ** the counter checks and writer CAS above are the terminal ownership proof.
  ** Keep the ordinary runtime path main-TLS-only. */
  if (tg_reclaim_dead_admissible(g, 1) && g->main_tg) {
    uint32_t batch;
    while ((batch = tg_finish_empty_dead(g, 1)) != 0)
      n += batch;
  }
  return n + tg_reclaim_dead(g, 1, 0);
}

uint32_t lj_tg_reclaim_dead_terminal_orphans(global_State *g)
{
  /* This is valid only after freeall and every subsystem/raw destructor.
  ** Shutdown admission, the SMR/TG writer gates, and zero publishers prove
  ** that allocator mappings can be destroyed instead of transferred. */
  return tg_reclaim_dead(g, 1, 1);
}

int lj_tg_registry_main_close_begin(global_State *g)
{
  LJTGRegistryKey key;
  LJTGSlotSnap snap;
  TGState *tg;
  if (!g || !(tg = g->main_tg))
    return 1;
  if (lj_tg_registry_shadow_missed_acq(tg))
    return 1;  /* No slot was published; legacy authority is unchanged. */
  if (!lj_tgregistry_key_valid(&tg->registry_key))
    return 0;  /* Completed GC2 init requires an exact key or missed marker. */
  if (lj_tgregistry_key_snapshot(&tg->registry_key, &snap) == LJ_TGSLOT_OK &&
      snap.state == LJ_TGSLOT_RECLAIMING && snap.lease_count == 0)
    return tg_registry_reclaim_begin(tg, &key);
  if (!lj_tg_registry_detach_begin(g, tg) || !tg_registry_retire(tg) ||
      !tg_registry_reclaim_begin(tg, &key))
    return 0;  /* Never destroy subordinate storage under an admitted borrow. */
  return 1;
}

void lj_tg_registry_fini(global_State *g)
{
  LJTGRegistrySlot *slot, *next;
  uint32_t freed = 0, expected;
  if (!g)
    return;
  /* The main TG is never removed from the legacy list. Universe shutdown has
  ** already joined every possible borrower, so mirror its terminal lifecycle
  ** and clear the tagged body before releasing stable slot storage. */
  if (g->main_tg &&
      lj_tgregistry_key_valid(&g->main_tg->registry_key)) {
    LJTGRegistryKey key;
    if (!tg_registry_reclaim_begin(g->main_tg, &key))
      abort();
    g->main_tg->registry_key.slot = NULL;
    g->main_tg->registry_key.incarnation = LJ_TGSLOT_INCARNATION_NONE;
    tg_registry_reclaim_finish(g, &key);
  }
  expected = gc2_tg_registry_nodes_acq(g);
  slot = gc2_tg_registry_head_xchg_acqrel(g, NULL);
  if (slot)
    tg_table_topology_changed(g);
  while (slot) {
    LJTGRegistryBodySnap body = lj_tgregistry_slot_body_snapshot(slot);
    LJTGSlotSnap snap = lj_tgslot_snapshot(&slot->token);
    next = lj_tgregistry_slot_next_all(slot);
    /* Every secondary body must have passed the legacy writer and the main
    ** body was closed above. Never turn a leaked lease/pinned body into a
    ** dangling pointer by freeing its stable node. */
    if (snap.state != LJ_TGSLOT_EMPTY || snap.lease_count != 0 ||
	body.body != NULL || body.incarnation != snap.incarnation)
      abort();
    free(slot);
    slot = next;
    freed++;
  }
  if (freed != expected)
    abort();
  gc2_tg_registry_nodes_store_rlx(g, 0);
}

TGState *lj_tg_find_owner(global_State *g, uint32_t owner_tid)
{
  TGState *tg;
  if (!g || !lj_thr_id_is_owner(owner_tid))
    return NULL;
  for (tg = gc2_tg_list_acq(g);
       tg != NULL;
       tg = lj_tg_next_acq(tg)) {
    if (lj_tg_tid_acq(tg) == owner_tid)
      return tg;
  }
  return g->main_tg && lj_tg_tid_acq(g->main_tg) == owner_tid ?
	 g->main_tg : NULL;
}

TGState *lj_tg_thread_active(global_State *g, lua_State *L)
{
  LJStateOwner owner_word;
  uint32_t owner;
  TGState *tg = NULL;
  /*
  ** Resolve the live TG that currently owns L before a collector or safepoint
  ** treats its stack as owner-current. Claimed GC scans and dead TGs are not
  ** current mutators, and the TG must still publish L as cur_L.
  */
  if (!g || !L)
    return NULL;
  owner_word = lj_state_owner_word_acq(L);
  owner = lj_state_owner_tid(owner_word);
  if (lj_thr_id_is_owner(owner))
    tg = lj_tg_find_owner(g, owner);
  else if (L == lj_tg_cur_L(g))
    tg = G2TG(g);
  if (!tg || !lj_tg_owns_state_acq(tg, L) ||
      lj_tg_flags_test_acq(tg, TGF_DEAD) ||
      lj_tg_load_cur_L(tg) != L)
    return NULL;
  return tg;
}

static int tg_registry_visit_live(global_State *g, LJTGRegistrySlot *slot,
				  LJTGVisit visit, void *ud)
{
  unsigned attempt;
  for (attempt = 0; attempt < 4; attempt++) {
    LJTGSlotSnap snap = lj_tgslot_snapshot(&slot->token);
    LJTGRegistryKey key;
    LJTGRegistryBorrow borrow;
    LJTGSlotResult status;
    int result;
    if (snap.state == LJ_TGSLOT_PINNED)
      return -1;
    if (!lj_tgslot_borrow_state(snap.state))
      return 0;
    key.slot = slot;
    key.incarnation = snap.incarnation;
    lj_tgregistry_borrow_init(&borrow);
    status = lj_tgregistry_try_borrow(&key, &borrow, NULL);
    if (status == LJ_TGSLOT_BUSY && snap.state == LJ_TGSLOT_ATTACHING)
      return 0;  /* The incarnation has no published body yet. */
    if (status != LJ_TGSLOT_OK)
      continue;
    result = visit(g, (TGState *)borrow.body, ud);
    if (lj_tgregistry_release_to_completion(&borrow, NULL) != LJ_TGSLOT_OK)
      abort();
    return result;
  }
  return -1;
}

int lj_tg_visit_live(global_State *g, LJTGVisit visit, void *ud)
{
  LJTGRegistrySlot *slot;
  TGState *tg;
  if (!g)
    return 0;
  slot = gc2_tg_registry_head_acq(g);
  if (slot && !gc2_tg_registry_incomplete_acq(g)) {
    for (; slot; slot = lj_tgregistry_slot_next_all(slot)) {
      int result = tg_registry_visit_live(g, slot, visit, ud);
      if (result)
	return result;
    }
    if (!gc2_tg_registry_incomplete_acq(g))
      return 0;
  }
  /* A legacy-only attach may not have had storage for a stable slot. */
  for (tg = gc2_tg_list_acq(g); tg != NULL; tg = lj_tg_next_acq(tg)) {
    if (!lj_tg_flags_test_acq(tg, TGF_DEAD)) {
      int result = visit(g, tg, ud);
      if (result)
	return result;
    }
  }
  return 0;
}

#if LJ_HASJIT
static int tg_jit_active_visit(global_State *g, TGState *tg, void *ud)
{
  UNUSED(g); UNUSED(ud);
  return lj_tg_jit_active_acq(tg);
}
#endif

int lj_tg_any_jit_active(global_State *g)
{
#if LJ_HASJIT
  TGState *main;
  if (!g)
    return 0;
  /* Native roots can live in remote machine registers. A collector claiming
  ** quiescence must count either a sampled active frame or an uncertain slot. */
  main = g->main_tg;
  if (main && !lj_tg_flags_test_acq(main, TGF_DEAD) &&
      lj_tg_jit_active_acq(main))
    return 1;
  if (gc2_tg_list_acq(g) || gc2_tg_registry_head_acq(g))
    return lj_tg_visit_live(g, tg_jit_active_visit, NULL) != 0;
  /* The universe mirror is authority only before TG-local dispatch starts. */
  return !main &&
    (mref_acq(g->jit_base, TValue) != NULL || vmstate_load_acq(g) > 0);
#else
  UNUSED(g);
  return 0;
#endif
}

#if LJ_PROFILE_TGLOCAL && !LJ_DISPATCH_TG_ONLY
static void tg_profile_overlay(TGState *tg)
{
  if (lj_tg_hookmask_load(tg) & HOOK_PROFILE) {
    uint32_t i;
    for (i = 0; i < BC_FUNCF; i++)
      tg->dispatch[i] = lj_vm_profhook;
    for (i = BC_CNEW; i <= BC_CSET; i++)
      tg->dispatch[i] = lj_vm_profhook;
  }
}
#endif

void lj_tg_sync_dispatch_tg(global_State *g, TGState *tg)
{
  if (g && tg) {
    memcpy(tg->dispatch, G2GG(g)->dispatch, sizeof(tg->dispatch));
#if LJ_DISPATCH_TG_ONLY
    lj_dispatch_apply_tg(g, tg);
#elif LJ_PROFILE_TGLOCAL
    tg_profile_overlay(tg);
#endif
  }
}

void lj_tg_sync_dispatch(global_State *g)
{
  lj_tg_sync_dispatch_tg(g, G2TG(g));
}
