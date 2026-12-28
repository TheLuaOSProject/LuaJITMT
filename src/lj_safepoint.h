/*
** Safepoints and cooperative handshakes.
** Copyright (C) 2005-2026 Mike Pall. See Copyright Notice in luajit.h
*/

#ifndef _LJ_SAFEPOINT_H
#define _LJ_SAFEPOINT_H

#include "lj_obj.h"
#include "lj_gc2.h"
#include "lj_tg.h"

LJ_FUNCA uint32_t lj_safepoint_ack(lua_State *L);
LJ_FUNCA void lj_safepoint_ack_return(lua_State *L, ptrdiff_t ftsz);
LJ_FUNCA void lj_safepoint_ack_unwind(lua_State *L);
LJ_FUNC int lj_safepoint_restore_finalizer_stop(TGState *tg, uint8_t entry_flags);
LJ_FUNCA uint32_t lj_safepoint_ack_check(lua_State *L);
LJ_FUNCA uint32_t lj_safepoint_poll(lua_State *L);
LJ_FUNC uint32_t lj_safepoint_poll_tg(TGState *tg);
LJ_FUNCA void lj_safepoint_checkstop(lua_State *L, uint32_t actions);
LJ_FUNCA void lj_safepoint_vm_checkpoint(lua_State *L, int trace_exit);
LJ_FUNC void lj_safepoint_string_join_checkpoint(lua_State *L);
LJ_FUNC uint32_t lj_safepoint_handshake(global_State *g, uint32_t actions);
LJ_FUNC void lj_safepoint_idle_policy(global_State *g);
struct LJTraceFlushRequest;
#if LJ_HASJIT
LJ_FUNC void lj_safepoint_flush_scope(global_State *g,
                                      struct LJTraceFlushRequest *request);
#endif

static LJ_AINLINE uint32_t lj_safepoint_idle_policy_actions(global_State *g)
{
  return LJ_GC2_HS_ALLOC_WHITE | (gc2_generational_acq(g) ?
    LJ_GC2_HS_ENABLE_BARRIER : LJ_GC2_HS_DISABLE_BARRIER);
}

/* Reserved outside the range of real safepoint leader thread IDs. */
#define LJ_SAFEPOINT_RESUMABLE_LEADER UINT32_MAX
#define LJ_SAFEPOINT_FULL_FLUSH (LJ_GC2_HS_EXIT_TRACES | LJ_GC2_HS_FLUSHJ)
#define LJ_SAFEPOINT_SCOPED_FLUSH (LJ_GC2_HS_EXIT_TRACES | LJ_GC2_HS_FLUSH_SCOPE)
static LJ_AINLINE int lj_safepoint_is_trace_flush(uint32_t actions)
{
  return actions == LJ_SAFEPOINT_FULL_FLUSH || actions == LJ_SAFEPOINT_SCOPED_FLUSH;
}
#define LJ_SAFEPOINT_SWEEP_START (LJ_GC2_HS_DISABLE_BARRIER | LJ_GC2_HS_FLUSH_SSB)
#define LJ_SAFEPOINT_MARK_START_ACTIONS (LJ_GC2_HS_ENABLE_BARRIER | \
  LJ_GC2_HS_ALLOC_BLACK | LJ_GC2_HS_EXIT_TRACES | LJ_GC2_HS_REDISPATCH | \
  LJ_GC2_HS_FLUSH_SSB)
LJ_FUNC int lj_safepoint_resumable_epoch_reserve(global_State *g);
LJ_FUNC void lj_safepoint_resumable_epoch_cancel(global_State *g);
LJ_FUNC int lj_safepoint_resumable_epoch_try(global_State *g, uint32_t actions, int start);
LJ_FUNC void lj_safepoint_apply_tg(global_State *g, TGState *tg,
				   uint32_t actions);
LJ_FUNC uint32_t lj_safepoint_retire_dead_tg(global_State *g, TGState *tg);

#if defined(LJ_GC2_TEST_HELPERS)
enum {
  LJ_SAFEPOINT_COMPLETION_TEST_BEFORE_CLEAR = 1,
  LJ_SAFEPOINT_COMPLETION_TEST_CLEARED = 2,
  LJ_SAFEPOINT_COMPLETION_TEST_CONSUMED = 3,
  LJ_SAFEPOINT_COMPLETION_TEST_COUNTED = 4,
  LJ_SAFEPOINT_COMPLETION_TEST_BEFORE_WAIT = 5,
  LJ_SAFEPOINT_COMPLETION_TEST_SIGNALED = 6
};
typedef void (*LJSafepointCompletionTestHook)(global_State *g, TGState *tg,
					    uint64_t epoch, uint32_t point);
LJ_FUNC void lj_safepoint_test_completion_hook(
  LJSafepointCompletionTestHook hook);
#endif
typedef struct LJNativeFrame {
  ptrdiff_t base;
  ptrdiff_t top;
  uint8_t active;
} LJNativeFrame;
LJ_FUNCA void lj_native_enter(TGState *tg);
/* The owner or a consumed native-park handshake holds the frame stable. */
LJ_FUNC int lj_safepoint_outer_lua_frame(lua_State *L, TGState *tg);
/* Immediately precedes channel native entry. Revoke str_vm_channel_park
** before leaving the futex wait and delivering any pending interrupt. */
LJ_FUNC void lj_safepoint_channel_park_checkpoint(lua_State *L, TGState *tg);
LJ_FUNC void lj_safepoint_reap_checkpoint(lua_State *L);
LJ_FUNCA uint32_t lj_native_leave(lua_State *L);
LJ_FUNC uint32_t lj_native_leave_tg(TGState *tg);
LJ_FUNCA void lj_native_enter_l(lua_State *L, LJNativeFrame *frame);
LJ_FUNCA uint32_t lj_native_leave_l(lua_State *L, LJNativeFrame *frame);
#ifdef LJ_TRACE_TEST_HELPERS
LJ_FUNC void lj_safepoint_test_signal_pause_reset(void);
LJ_FUNC void lj_safepoint_test_signal_pause_arm(TGState *tg);
LJ_FUNC void lj_safepoint_test_signal_pause_arm_after_poll(TGState *tg);
LJ_FUNC uint32_t lj_safepoint_test_signal_paused(void);
LJ_FUNC void lj_safepoint_test_signal_pause_release(void);
LJ_FUNC uint32_t lj_safepoint_test_signal_resumed_poll_stores(void);
LJ_FUNC uint32_t lj_safepoint_test_signal_consumed_clears(void);
LJ_FUNC uint32_t lj_safepoint_test_signal_clean_before_leaves(void);
#endif

/* Owner-side VM/C admission must treat the counted request, its dispatch
** signal and the independent SIGPROF publication as three distinct words.
** reqmask remains authoritative if a consumed-poll race temporarily clears
** poll; profile_request deliberately has no handshake count at all. */
static LJ_AINLINE int lj_safepoint_owner_poll_pending(lua_State *L)
{
  TGState *tg = L ? L2TG(L) : NULL;
  return tg && (lj_tg_poll_acq(tg) != 0 ||
		lj_tg_reqmask_acq(tg) != 0 ||
		lj_tg_profile_request_acq(tg) != 0 ||
                lj_tg_dispatch_events_pending(tg));
}

/* A counted publisher stores reqmask before its later poll signal. An owner
** which observes that intermediate state while leaving native/JIT execution
** must make the dispatch signal inevitable before deferring service to the VM
** landing. The serialized live leader performs the original later poll store
** before its final consumed-poll cleanup, so an owner which acknowledges this
** synthetic edge cannot leave an orphan signal behind. Profile-only requests
** already occupy the adjacent TGPOLL word themselves. */
static LJ_AINLINE void lj_safepoint_owner_rearm_counted_poll(lua_State *L)
{
  TGState *tg = L ? L2TG(L) : NULL;
  if (tg && lj_tg_reqmask_acq(tg) != 0)
    lj_tg_poll_rel(tg, 1);
}

static LJ_AINLINE int lj_safepoint_pending_stopreq(lua_State *L)
{
  TGState *tg = L ? L2TG(L) : NULL;
  if (!tg)
    return 0;
  if (lj_tg_reqmask_acq(tg) & LJ_GC2_HS_STOPREQ)
    return 1;
  return lj_tg_poll_acq(tg) != 0 &&
    (gc2_hs_actions_acq(G(L)) & LJ_GC2_HS_STOPREQ);
}

static LJ_AINLINE int lj_safepoint_had_stopreq(lua_State *L)
{
  TGState *tg = L ? L2TG(L) : NULL;
  return tg && lj_tg_flags_test_acq(tg, TGF_STOPREQ);
}

static LJ_AINLINE uint32_t lj_safepoint_poll_pending_stopreq(lua_State *L,
							     uint32_t actions)
{
  if (!(actions & LJ_GC2_HS_STOPREQ) && lj_safepoint_pending_stopreq(L))
    actions |= lj_safepoint_poll(L);
  return actions;
}

static LJ_AINLINE int lj_safepoint_fresh_stopreq(lua_State *L,
						 uint32_t actions,
						 int had_stopreq)
{
  TGState *tg = L ? L2TG(L) : NULL;
  actions = lj_safepoint_poll_pending_stopreq(L, actions);
  return (actions & LJ_GC2_HS_STOPREQ) ||
    (tg && lj_tg_flags_all_acq(tg, TGF_STOPREQ|TGF_STOPREQ_FRESH)) ||
    (!had_stopreq && tg && lj_tg_flags_test_acq(tg, TGF_STOPREQ));
}

static LJ_AINLINE void lj_safepoint_checkstop_fresh(lua_State *L,
						    uint32_t actions,
						    int had_stopreq)
{
  if (lj_safepoint_fresh_stopreq(L, actions, had_stopreq))
    lj_safepoint_checkstop(L, actions | LJ_GC2_HS_STOPREQ);
}

#endif
