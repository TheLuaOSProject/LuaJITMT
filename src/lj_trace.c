/*
** Trace management.
** Copyright (C) 2005-2026 Mike Pall. See Copyright Notice in luajit.h
*/

#define lj_trace_c
#define LUA_CORE

#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#include "lj_obj.h"

#if LJ_HASJIT

#include "luajit.h"
#include "lj_atomic.h"
#include "lj_arena.h"
#include "lj_buf.h"
#include "lj_gc.h"
#include "lj_gc2.h"
#include "lj_err.h"
#include "lj_oserr.h"
#include "lj_debug.h"
#if LJ_TARGET_ARM64
#include "lj_ff.h"
#endif
#include "lj_str.h"
#include "lj_frame.h"
#include "lj_state.h"
#include "lj_bc.h"
#include "lj_ir.h"
#include "lj_jit.h"
#include "lj_iropt.h"
#include "lj_mcode.h"
#include "lj_trace.h"
#include <stdio.h>
#include "lj_snap.h"
#include "lj_gdbjit.h"
#include "lj_record.h"
#include "lj_asm.h"
#include "lj_safepoint.h"
#include "lj_dispatch.h"
#include "lj_thr.h"
#include "lj_tg.h"
#if LJ_HASFFI && LJ_HASJIT
#include "lj_ccall.h"
#endif
#if LJ_HASPROFILE
#include "lj_profile.h"
#endif
#include "lj_vm.h"
#include "lj_vmevent.h"
#include "lj_target.h"
#include "lj_prng.h"

/* Trace bodies/prototypes are semantically ordinary GC2 objects, but the
** compatibility total includes the much larger fixed GC2 runtime state. A
** short burst can therefore fill public trace slots without reaching the
** allocation trigger that stock reaches. Periodically publish ordinary GC
** pressure; the recorder still never performs collection or liveness work. */
#define TRACE_GC_PRESSURE_BATCH	64u

#if LJ_TARGET_WINDOWS && defined(_MSC_VER)
#define LJ_TRACE_TLS __declspec(thread)
#elif LJ_TARGET_WINDOWS
#define LJ_TRACE_TLS __thread
#else
#define LJ_TRACE_TLS LJ_TLS
#endif

/* lj_err_throw() ordinarily turns every recorder error into an asynchronous
** abort by clearing ACTIVE. MCODELM is a synchronous, owner-local exception
** which must retain ACTIVE so trace_abort() can retry in the new area. This
** TLS marker suppresses only the throwing owner's own lj_trace_abort() call;
** an abort from any peer thread has independent TLS and still clears ACTIVE. */
static LJ_TRACE_TLS jit_State *trace_sync_mcode_retry_owner;

/* This observer frame lives in lj_trace_ins across its protected call. It
** never escapes the physical recorder owner. A callback may park and give up
** the unpublished recorder; its C continuations must then avoid shared J. */
typedef struct TraceEventPark {
  lua_State *owner;
  int active;
  int detached;
} TraceEventPark;

static LJ_TRACE_TLS TraceEventPark *trace_event_park;
#undef LJ_TRACE_TLS

#ifndef LUAJIT_DISABLE_VMEVENT
#define TRACE_EVENT_PARK_SUPPORTED 1
#else
#define TRACE_EVENT_PARK_SUPPORTED 0
#endif

#ifndef LUAJIT_DISABLE_VMEVENT
static LJ_AINLINE void trace_event_park_begin(lua_State *L)
{
  if (TRACE_EVENT_PARK_SUPPORTED && trace_event_park &&
      trace_event_park->owner == L)
    trace_event_park->active = 1;
}

static LJ_AINLINE int trace_event_park_end(void)
{
  TraceEventPark *park = trace_event_park;
  if (park) {
    park->active = 0;
    return park->detached;
  }
  return 0;
}
#endif

#ifdef LJ_TRACE_TEST_HELPERS
static uint32_t trace_test_call_unroll_aborts;
static uint32_t trace_test_call_unroll_linked;
static uint32_t trace_test_flush_unlink_calls;
static uint32_t trace_test_flush_unlink_returns;
static uint32_t trace_test_abort_selflinks;
static uint32_t trace_test_slot_release_calls;
static uint32_t trace_test_slot_release_clears;
static uint32_t trace_test_findfree_calls;
static uint32_t trace_test_findfree_reuses;
static uint32_t trace_test_findfree_grows;
static uint32_t trace_test_last_unlinked;
static uint32_t trace_test_last_findfree;
static uint32_t trace_test_last_released;
static uint32_t trace_test_admission_stage;
static uint32_t trace_test_admission_request;
static uint32_t trace_test_admission_actions;
static uint32_t trace_test_admission_hit_count;
static uint32_t trace_test_admission_clean_release_count;
static uint32_t trace_test_admission_protected_poll_count;
static uint32_t trace_test_admission_side_gate_block_count;
static uint32_t trace_test_admission_side_clean_release_count;
static uint32_t trace_test_admission_observer_waiting_flag;
static uint32_t trace_test_admission_hotcount_slot;
static uint32_t trace_test_admission_hotcount_value;
static uint32_t trace_test_admission_side_parent;
static uint32_t trace_test_admission_side_exitno;
static uint32_t trace_test_admission_side_snapshot_value;
static uint32_t trace_test_admission_cleanup_errno_clobber;
static uint32_t trace_test_exittab_alloc_count;
static uint32_t trace_test_exittab_free_count;
static uint32_t trace_test_exittab_last_alloc_nslots;
static uint32_t trace_test_exittab_last_free_nslots;
static uint32_t trace_test_mcode_retry_count;
static uint32_t trace_test_abort_count;
static uint32_t trace_test_last_abort_error_code;
#if LJ_TARGET_ARM64
static uint32_t trace_test_arm64_child_return_captures;
static LJArm64ChildReturnCert trace_test_arm64_child_return_last;
#endif
#if LJ_TARGET_ARM64 && defined(LUAJIT_USE_GDBJIT)
static uint32_t trace_test_arm64_gdbjit_post_prepare_rollback;
static uint32_t trace_test_arm64_gdbjit_post_prepare_traceno;

enum {
  TRACE_TEST_ARM64_GDBJIT_ROLLBACK_NONE,
  TRACE_TEST_ARM64_GDBJIT_ROLLBACK_RECORDER,
  TRACE_TEST_ARM64_GDBJIT_ROLLBACK_EXTERNAL
};

void lj_trace_test_arm64_gdbjit_force_post_prepare_rollback(void)
{
  la_store32_rel(&trace_test_arm64_gdbjit_post_prepare_traceno, 0);
  la_store32_rel(&trace_test_arm64_gdbjit_post_prepare_rollback,
	TRACE_TEST_ARM64_GDBJIT_ROLLBACK_RECORDER);
}

void lj_trace_test_arm64_gdbjit_force_post_prepare_external_error(void)
{
  la_store32_rel(&trace_test_arm64_gdbjit_post_prepare_traceno, 0);
  la_store32_rel(&trace_test_arm64_gdbjit_post_prepare_rollback,
	TRACE_TEST_ARM64_GDBJIT_ROLLBACK_EXTERNAL);
}

TraceNo lj_trace_test_arm64_gdbjit_post_prepare_traceno(void)
{
  return (TraceNo)la_load32_acq(
    &trace_test_arm64_gdbjit_post_prepare_traceno);
}

static uint32_t trace_test_arm64_gdbjit_take_post_prepare_rollback(void)
{
  return la_xchg32_acqrel(
    &trace_test_arm64_gdbjit_post_prepare_rollback,
    TRACE_TEST_ARM64_GDBJIT_ROLLBACK_NONE);
}
#endif

void lj_trace_test_reset_exittab_stats(void)
{
  la_store32_rel(&trace_test_exittab_alloc_count, 0);
  la_store32_rel(&trace_test_exittab_free_count, 0);
  la_store32_rel(&trace_test_exittab_last_alloc_nslots, 0);
  la_store32_rel(&trace_test_exittab_last_free_nslots, 0);
  la_store32_rel(&trace_test_mcode_retry_count, 0);
  la_store32_rel(&trace_test_abort_count, 0);
  la_store32_rel(&trace_test_last_abort_error_code, 0);
}

void lj_trace_test_note_exittab_alloc(MSize nslots)
{
  la_store32_rel(&trace_test_exittab_last_alloc_nslots, (uint32_t)nslots);
  (void)la_add32_acqrel(&trace_test_exittab_alloc_count, 1);
}

void lj_trace_test_note_exittab_free(MSize nslots)
{
  la_store32_rel(&trace_test_exittab_last_free_nslots, (uint32_t)nslots);
  (void)la_add32_acqrel(&trace_test_exittab_free_count, 1);
}

uint32_t lj_trace_test_exittab_allocs(void)
{
  return la_load32_acq(&trace_test_exittab_alloc_count);
}

uint32_t lj_trace_test_exittab_frees(void)
{
  return la_load32_acq(&trace_test_exittab_free_count);
}

MSize lj_trace_test_exittab_last_alloc_slots(void)
{
  return (MSize)la_load32_acq(&trace_test_exittab_last_alloc_nslots);
}

MSize lj_trace_test_exittab_last_free_slots(void)
{
  return (MSize)la_load32_acq(&trace_test_exittab_last_free_nslots);
}

uint32_t lj_trace_test_mcode_retries(void)
{
  return la_load32_acq(&trace_test_mcode_retry_count);
}

uint32_t lj_trace_test_abort_count(void)
{
  return la_load32_acq(&trace_test_abort_count);
}

TraceError lj_trace_test_last_abort_error(void)
{
  return (TraceError)la_load32_acq(&trace_test_last_abort_error_code);
}

#if LJ_TARGET_ARM64
void lj_trace_test_arm64_child_return_reset(void)
{
  memset(&trace_test_arm64_child_return_last, 0,
         sizeof(trace_test_arm64_child_return_last));
  la_store32_rel(&trace_test_arm64_child_return_captures, 0);
}

void lj_trace_test_arm64_child_return_note(
    const LJArm64ChildReturnCert *cert)
{
  if (cert == NULL || !cert->valid) return;
  memcpy(&trace_test_arm64_child_return_last, cert,
         sizeof(trace_test_arm64_child_return_last));
  (void)la_add32_acqrel(&trace_test_arm64_child_return_captures, 1);
}

uint32_t lj_trace_test_arm64_child_return_count(void)
{
  return la_load32_acq(&trace_test_arm64_child_return_captures);
}

int lj_trace_test_arm64_child_return_read(LJArm64ChildReturnCert *cert)
{
  if (cert == NULL ||
      la_load32_acq(&trace_test_arm64_child_return_captures) == 0)
    return 0;
  memcpy(cert, &trace_test_arm64_child_return_last, sizeof(*cert));
  return 1;
}
#endif

#define trace_test_note_abort_error(e) \
  (la_store32_rel(&trace_test_last_abort_error_code, (uint32_t)(e)), \
   (void)la_add32_acqrel(&trace_test_abort_count, 1))

#define trace_test_note_mcode_retry() \
  ((void)la_add32_acqrel(&trace_test_mcode_retry_count, 1))

void lj_trace_test_admission_reset(void)
{
  la_store32_rel(&trace_test_admission_stage, 0);
  la_store32_rel(&trace_test_admission_request, 0);
  la_store32_rel(&trace_test_admission_actions, 0);
  la_store32_rel(&trace_test_admission_hit_count, 0);
  la_store32_rel(&trace_test_admission_clean_release_count, 0);
  la_store32_rel(&trace_test_admission_protected_poll_count, 0);
  la_store32_rel(&trace_test_admission_side_gate_block_count, 0);
  la_store32_rel(&trace_test_admission_side_clean_release_count, 0);
  la_store32_rel(&trace_test_admission_observer_waiting_flag, 0);
  la_store32_rel(&trace_test_admission_hotcount_slot, 0);
  la_store32_rel(&trace_test_admission_hotcount_value, 0);
  la_store32_rel(&trace_test_admission_side_parent, 0);
  la_store32_rel(&trace_test_admission_side_exitno, 0);
  la_store32_rel(&trace_test_admission_side_snapshot_value, 0);
  la_store32_rel(&trace_test_admission_cleanup_errno_clobber, 0);
}

void lj_trace_test_admission_arm(uint32_t stage, uint32_t request,
				 uint32_t actions)
{
  if (stage < LJ_TRACE_TEST_ADMISSION_ENTRY ||
      stage > LJ_TRACE_TEST_ADMISSION_SIDE_AFTER_TOKEN ||
      (request != LJ_TRACE_TEST_REQUEST_COUNTED &&
       request != LJ_TRACE_TEST_REQUEST_PROFILE &&
       request != LJ_TRACE_TEST_REQUEST_OBSERVE) ||
      (request == LJ_TRACE_TEST_REQUEST_COUNTED && actions == 0) ||
      (request != LJ_TRACE_TEST_REQUEST_COUNTED && actions != 0))
    abort();
  la_store32_rel(&trace_test_admission_request, request);
  la_store32_rel(&trace_test_admission_actions, actions);
  la_store32_rel(&trace_test_admission_stage, stage);
}

void lj_trace_test_admission_clobber_cleanup_errno(uint32_t errnum)
{
  if (errnum == 0)
    abort();
  la_store32_rel(&trace_test_admission_cleanup_errno_clobber, errnum);
}

uint32_t lj_trace_test_admission_hits(void)
{
  return la_load32_acq(&trace_test_admission_hit_count);
}

uint32_t lj_trace_test_admission_clean_releases(void)
{
  return la_load32_acq(&trace_test_admission_clean_release_count);
}

uint32_t lj_trace_test_admission_protected_polls(void)
{
  return la_load32_acq(&trace_test_admission_protected_poll_count);
}

uint32_t lj_trace_test_admission_side_gate_blocks(void)
{
  return la_load32_acq(&trace_test_admission_side_gate_block_count);
}

uint32_t lj_trace_test_admission_side_clean_releases(void)
{
  return la_load32_acq(&trace_test_admission_side_clean_release_count);
}

uint32_t lj_trace_test_admission_observer_waiting(void)
{
  return la_load32_acq(&trace_test_admission_observer_waiting_flag);
}

uint32_t lj_trace_test_admission_armed(void)
{
  return la_load32_acq(&trace_test_admission_stage);
}

uint32_t lj_trace_test_admission_hotcount_index(void)
{
  return la_load32_acq(&trace_test_admission_hotcount_slot);
}

uint32_t lj_trace_test_admission_hotcount_before(void)
{
  return la_load32_acq(&trace_test_admission_hotcount_value);
}

TraceNo lj_trace_test_admission_side_parent(void)
{
  return (TraceNo)la_load32_acq(&trace_test_admission_side_parent);
}

ExitNo lj_trace_test_admission_side_exitno(void)
{
  return (ExitNo)la_load32_acq(&trace_test_admission_side_exitno);
}

uint32_t lj_trace_test_admission_side_snapshot_before(void)
{
  return la_load32_acq(&trace_test_admission_side_snapshot_value);
}

static void trace_test_admission_publish(lua_State *L, jit_State *J,
					 const BCIns *pc, uint32_t stage,
					 TraceNo parent, ExitNo exitno,
					 SnapShot *snap)
{
  global_State *g;
  TGState *tg;
  uint32_t armed = stage;
  uint32_t request, actions;
  if (!la_cas32(&trace_test_admission_stage, &armed, 0,
		LA_ACQ_REL, LA_ACQ))
    return;
  if (!L || !J || G(L) != J2G(J) || !(tg = L2TG(L)))
    abort();
  g = G(L);
  request = la_load32_acq(&trace_test_admission_request);
  actions = la_load32_acq(&trace_test_admission_actions);
  if (pc) {
    uint32_t slot = (u32ptr(pc) >> 2) & (HOTCOUNT_SIZE-1u);
    la_store32_rel(&trace_test_admission_hotcount_slot, slot);
    la_store32_rel(&trace_test_admission_hotcount_value,
			   (uint32_t)tg->hotcount[slot]);
  }
  if (snap) {
    if (parent == 0)
      abort();
    la_store32_rel(&trace_test_admission_side_parent, (uint32_t)parent);
    la_store32_rel(&trace_test_admission_side_exitno, (uint32_t)exitno);
    la_store32_rel(&trace_test_admission_side_snapshot_value,
		   (uint32_t)snap_count_acq(snap));
  }
  if (request == LJ_TRACE_TEST_REQUEST_COUNTED) {
    uint64_t epoch;
    if (actions == 0 || gc2_hs_pending_acq(g) != 0 ||
	lj_tg_reqmask_acq(tg) != 0 || lj_tg_poll_acq(tg) != 0)
      abort();
    epoch = gc2_hs_epoch_rlx(g) + 1u;
    gc2_hs_actions_rel(g, actions);
    gc2_hs_pending_rel(g, 1);
    gc2_hs_epoch_rel(g, epoch);
    lj_tg_reqmask_rel(tg, actions);
    lj_tg_poll_rel(tg, 1);
  } else if (request == LJ_TRACE_TEST_REQUEST_PROFILE) {
    if (actions != 0 || lj_tg_profile_request_acq(tg) != 0)
      abort();
    lj_tg_profile_request_rel(tg, 1);
  } else if (request == LJ_TRACE_TEST_REQUEST_OBSERVE) {
    /* Expose the exact real-metadata observation point to a publisher thread,
    ** then wait until its serialized leader is paused after reqmask. This hook
    ** does not manufacture or acknowledge any request itself. */
    la_store32_rel(&trace_test_admission_observer_waiting_flag, 1);
    while (!lj_safepoint_test_signal_paused())
      la_cpu_pause();
    la_store32_rel(&trace_test_admission_observer_waiting_flag, 0);
  } else {
    abort();
  }
  (void)la_add32_acqrel(&trace_test_admission_hit_count, 1);
}

static void trace_test_admission_inject(lua_State *L, jit_State *J,
					const BCIns *pc, uint32_t stage)
{
  trace_test_admission_publish(L, J, pc, stage, 0, 0, NULL);
}

static void trace_test_side_admission_inject_held(lua_State *L, jit_State *J,
						   TraceNo parent,
						   ExitNo exitno,
						   SnapShot *snap,
						   uint32_t stage)
{
  trace_test_admission_publish(L, J, NULL, stage, parent, exitno, snap);
}

static void trace_test_side_admission_inject(lua_State *L, jit_State *J,
					      TraceNo parent, ExitNo exitno,
					      uint32_t stage)
{
  global_State *g;
  GCtrace *T;
  SnapShot *snap;
  if (la_load32_acq(&trace_test_admission_stage) != stage)
    return;
  if (!L || !J || G(L) != J2G(J))
    abort();
  g = G(L);
  if (!lj_gc2_smr_read_try(g))
    abort();
  T = traceref_safe(J, parent);
  if (!trace_runnable_acq(T, parent) || exitno >= trace_nsnap_acq(T)) {
    lj_gc2_smr_read_leave(g);
    abort();
  }
  snap = &trace_snap_acq(T)[exitno];
  trace_test_side_admission_inject_held(L, J, parent, exitno, snap, stage);
  lj_gc2_smr_read_leave(g);
}

static void trace_test_admission_note_clean_release(lua_State *L,
					     jit_State *J)
{
  if (L && J && lj_trace_state_load(J) == LJ_TRACE_IDLE &&
      jit_token_acq(J2G(J)) == 0 && jit_owner_l_acq(J) == NULL)
    (void)la_add32_acqrel(&trace_test_admission_clean_release_count, 1);
}

static void trace_test_admission_note_protected_poll(void)
{
  (void)la_add32_acqrel(&trace_test_admission_protected_poll_count, 1);
}

static void trace_test_admission_note_side_gate_block(void)
{
  (void)la_add32_acqrel(&trace_test_admission_side_gate_block_count, 1);
}

static void trace_test_admission_note_side_clean_release(lua_State *L,
						  jit_State *J)
{
  global_State *g = J ? J2G(J) : NULL;
  if (L && J && lj_trace_state_load(J) == LJ_TRACE_IDLE &&
      jit_token_acq(g) == 0 && jit_owner_l_acq(J) == NULL &&
      gc2_smr_readers_acq(g) == 0)
    (void)la_add32_acqrel(&trace_test_admission_side_clean_release_count, 1);
}

static void trace_test_admission_maybe_clobber_cleanup_oserr(void)
{
  uint32_t errnum = la_load32_acq(&trace_test_admission_cleanup_errno_clobber);
  if (errnum != 0) {
    LJOSerrState oserr;
    la_store32_rel(&trace_test_admission_cleanup_errno_clobber, 0);
    oserr.errnum = (int)errnum;
    oserr.winerr = errnum;
    lj_oserr_restore(&oserr);
  }
}
#if LJ_TARGET_ARM64
static uint32_t trace_test_root_entry_pause_stage;
static uint32_t trace_test_root_entry_pause_trace;
static uint32_t trace_test_root_entry_pause_waiting;
static uint32_t trace_test_root_entry_pause_release;
static uint32_t trace_test_root_entry_publish_count;
static uint32_t trace_test_root_entry_success_count;
static uint32_t trace_test_root_entry_cleanup_count;
static uint32_t trace_test_root_entry_startins_call_count;
static BCIns *trace_test_root_entry_retry_restore_pc;
static BCIns trace_test_root_entry_retry_restore_ins;

void lj_trace_test_root_entry_reset(void)
{
  la_store32_rel(&trace_test_root_entry_pause_stage, 0);
  la_store32_rel(&trace_test_root_entry_pause_trace, 0);
  la_store32_rel(&trace_test_root_entry_pause_waiting, 0);
  la_store32_rel(&trace_test_root_entry_pause_release, 0);
  la_store32_rel(&trace_test_root_entry_publish_count, 0);
  la_store32_rel(&trace_test_root_entry_success_count, 0);
  la_store32_rel(&trace_test_root_entry_cleanup_count, 0);
  la_store32_rel(&trace_test_root_entry_startins_call_count, 0);
  trace_test_root_entry_retry_restore_pc = NULL;
  trace_test_root_entry_retry_restore_ins = 0;
}

void lj_trace_test_root_entry_pause(uint32_t stage)
{
  lj_trace_test_root_entry_pause_trace(stage, 0);
}

void lj_trace_test_root_entry_pause_trace(uint32_t stage, TraceNo traceno)
{
  la_store32_rel(&trace_test_root_entry_pause_waiting, 0);
  la_store32_rel(&trace_test_root_entry_pause_release, 0);
  la_store32_rel(&trace_test_root_entry_pause_trace, traceno);
  la_store32_rel(&trace_test_root_entry_pause_stage, stage);
}

uint32_t lj_trace_test_root_entry_paused(void)
{
  return la_load32_acq(&trace_test_root_entry_pause_waiting);
}

void lj_trace_test_root_entry_release(void)
{
  la_store32_rel(&trace_test_root_entry_pause_release, 1);
}

uint32_t lj_trace_test_root_entry_publishes(void)
{
  return la_load32_acq(&trace_test_root_entry_publish_count);
}

uint32_t lj_trace_test_root_entry_successes(void)
{
  return la_load32_acq(&trace_test_root_entry_success_count);
}

uint32_t lj_trace_test_root_entry_cleanups(void)
{
  return la_load32_acq(&trace_test_root_entry_cleanup_count);
}

void lj_trace_test_root_entry_retry_restore(BCIns *pc, BCIns ins)
{
  trace_test_root_entry_retry_restore_ins = ins;
  trace_test_root_entry_retry_restore_pc = pc;
}

uint32_t lj_trace_test_root_entry_startins_calls(void)
{
  return la_load32_acq(&trace_test_root_entry_startins_call_count);
}

static void trace_test_root_entry_startins_called(void)
{
  (void)la_add32_acqrel(&trace_test_root_entry_startins_call_count, 1);
}

static void trace_test_root_entry_restore_at_retry(void)
{
  BCIns *pc = trace_test_root_entry_retry_restore_pc;
  if (pc != NULL) {
    BCIns ins = trace_test_root_entry_retry_restore_ins;
    trace_test_root_entry_retry_restore_pc = NULL;
    trace_test_root_entry_retry_restore_ins = 0;
    bc_publish(pc, ins);
  }
}

static void trace_test_root_entry_maybe_pause(uint32_t stage, TraceNo traceno)
{
  uint32_t selected;
  if (la_load32_acq(&trace_test_root_entry_pause_stage) != stage)
    return;
  selected = la_load32_acq(&trace_test_root_entry_pause_trace);
  if (selected != 0 && selected != traceno) return;
  la_store32_rel(&trace_test_root_entry_pause_waiting, stage);
  while (la_load32_acq(&trace_test_root_entry_pause_release) == 0)
    la_cpu_pause();
  la_store32_rel(&trace_test_root_entry_pause_stage, 0);
  la_store32_rel(&trace_test_root_entry_pause_waiting, 0);
}

#define trace_test_root_entry_pause_at(stage) \
  trace_test_root_entry_maybe_pause((stage), 0)
#define trace_test_root_entry_pause_for(stage, traceno) \
  trace_test_root_entry_maybe_pause((stage), (traceno))
#define trace_test_root_entry_published() \
  ((void)la_add32_acqrel(&trace_test_root_entry_publish_count, 1))
#define trace_test_root_entry_succeeded() \
  ((void)la_add32_acqrel(&trace_test_root_entry_success_count, 1))
#define trace_test_root_entry_cleaned() \
  ((void)la_add32_acqrel(&trace_test_root_entry_cleanup_count, 1))
#define trace_test_root_entry_startins_note() \
  trace_test_root_entry_startins_called()
#define trace_test_root_entry_retry_restore_now() \
  trace_test_root_entry_restore_at_retry()
#endif

#define TRACE_TEST_COUNTER(name) \
uint32_t lj_trace_test_##name(void) \
{ \
  return la_load32_acq(&trace_test_##name); \
}

void lj_trace_test_reset_retention_stats(void)
{
  la_store32_rel(&trace_test_call_unroll_aborts, 0);
  la_store32_rel(&trace_test_call_unroll_linked, 0);
  la_store32_rel(&trace_test_flush_unlink_calls, 0);
  la_store32_rel(&trace_test_flush_unlink_returns, 0);
  la_store32_rel(&trace_test_abort_selflinks, 0);
  la_store32_rel(&trace_test_slot_release_calls, 0);
  la_store32_rel(&trace_test_slot_release_clears, 0);
  la_store32_rel(&trace_test_findfree_calls, 0);
  la_store32_rel(&trace_test_findfree_reuses, 0);
  la_store32_rel(&trace_test_findfree_grows, 0);
  la_store32_rel(&trace_test_last_unlinked, 0);
  la_store32_rel(&trace_test_last_findfree, 0);
  la_store32_rel(&trace_test_last_released, 0);
}

void lj_trace_test_note_call_unroll_abort(TraceNo lnk)
{
  (void)la_add32_acqrel(&trace_test_call_unroll_aborts, 1);
  if (lnk)
    (void)la_add32_acqrel(&trace_test_call_unroll_linked, 1);
}

TRACE_TEST_COUNTER(call_unroll_aborts)
TRACE_TEST_COUNTER(call_unroll_linked)
TRACE_TEST_COUNTER(flush_unlink_calls)
TRACE_TEST_COUNTER(flush_unlink_returns)
TRACE_TEST_COUNTER(abort_selflinks)
TRACE_TEST_COUNTER(slot_release_calls)
TRACE_TEST_COUNTER(slot_release_clears)
TRACE_TEST_COUNTER(findfree_calls)
TRACE_TEST_COUNTER(findfree_reuses)
TRACE_TEST_COUNTER(findfree_grows)
TRACE_TEST_COUNTER(last_unlinked)
TRACE_TEST_COUNTER(last_findfree)
TRACE_TEST_COUNTER(last_released)

static LJ_AINLINE void trace_test_note_flush_unlink(GCtrace *T,
						    TraceNo traceno)
{
  (void)la_add32_acqrel(&trace_test_flush_unlink_calls, 1);
  if (trace_linktype_acq(T) == LJ_TRLINK_RETURN)
    (void)la_add32_acqrel(&trace_test_flush_unlink_returns, 1);
  la_store32_rel(&trace_test_last_unlinked, (uint32_t)traceno);
}

static LJ_AINLINE void trace_test_note_abort_selflink(TraceNo traceno)
{
  (void)la_add32_acqrel(&trace_test_abort_selflinks, 1);
  la_store32_rel(&trace_test_last_released, (uint32_t)traceno);
}

static LJ_AINLINE void trace_test_note_slot_release(TraceNo traceno,
						   int cleared)
{
  (void)la_add32_acqrel(&trace_test_slot_release_calls, 1);
  if (cleared)
    (void)la_add32_acqrel(&trace_test_slot_release_clears, 1);
  la_store32_rel(&trace_test_last_released, (uint32_t)traceno);
}

static LJ_AINLINE void trace_test_note_findfree_reuse(TraceNo traceno)
{
  (void)la_add32_acqrel(&trace_test_findfree_reuses, 1);
  la_store32_rel(&trace_test_last_findfree, (uint32_t)traceno);
}

static LJ_AINLINE void trace_test_note_findfree_grow(TraceNo traceno)
{
  (void)la_add32_acqrel(&trace_test_findfree_grows, 1);
  la_store32_rel(&trace_test_last_findfree, (uint32_t)traceno);
}
#else
#define trace_test_admission_inject(L, J, pc, stage) \
  ((void)(L), (void)(J), (void)(pc))
#define trace_test_side_admission_inject(L, J, parent, exitno, stage) \
  ((void)(L), (void)(J), (void)(parent), (void)(exitno))
#define trace_test_side_admission_inject_held(L, J, parent, exitno, snap, \
	stage) \
  ((void)(L), (void)(J), (void)(parent), (void)(exitno), (void)(snap))
#define trace_test_admission_note_clean_release(L, J) \
  ((void)(L), (void)(J))
#define trace_test_admission_note_protected_poll() ((void)0)
#define trace_test_admission_note_side_gate_block() ((void)0)
#define trace_test_admission_note_side_clean_release(L, J) \
  ((void)(L), (void)(J))
#define trace_test_admission_maybe_clobber_cleanup_oserr() ((void)0)
#define trace_test_note_flush_unlink(T, traceno) \
  ((void)(T), (void)(traceno))
#define trace_test_note_abort_selflink(traceno)		((void)(traceno))
#define trace_test_note_slot_release(traceno, cleared) \
  ((void)(traceno), (void)(cleared))
#define trace_test_note_findfree_reuse(traceno)		((void)(traceno))
#define trace_test_note_findfree_grow(traceno)		((void)(traceno))
#define trace_test_note_mcode_retry()			((void)0)
#define trace_test_note_abort_error(e)			((void)(e))
#endif

#if defined(LJ_TRACE_TEST_HELPERS) || defined(LJ_GC2_TEST_HELPERS)
static uint32_t trace_test_retire_publish_calls;
static uint32_t trace_test_force_startins_retries;
static uint32_t trace_test_exit_calls;
static uint32_t trace_test_first_exit_parent;
static uint32_t trace_test_first_exitno;
static uint32_t trace_test_last_exit_parent;
static uint32_t trace_test_last_exitno;
static uint32_t trace_test_force_event_handoff_failures;
static void (*trace_test_stop_hook)(jit_State *J, uint32_t stage);
static void (*trace_test_idle_flush_hook)(global_State *g, GCtrace *T);

void lj_trace_test_set_idle_flush_hook(void (*hook)(global_State *, GCtrace *))
{
  trace_test_idle_flush_hook = hook;
}

static void trace_test_idle_flush_published(global_State *g, GCtrace *T)
{
  if (trace_test_idle_flush_hook) trace_test_idle_flush_hook(g, T);
}

/* Test-only scheduler edges. The fixture declares this private hook locally. */
LJ_FUNC void lj_trace_test_set_stop_hook(
  void (*hook)(jit_State *J, uint32_t stage));

void lj_trace_test_set_stop_hook(void (*hook)(jit_State *J, uint32_t stage))
{
  trace_test_stop_hook = hook;
}

static void trace_test_stop_checkpoint(jit_State *J, uint32_t stage)
{
  if (trace_test_stop_hook)
    trace_test_stop_hook(J, stage);
}

void lj_trace_test_force_startins_retry(uint32_t count)
{
  la_store32_rel(&trace_test_force_startins_retries, count);
}

void lj_trace_test_force_event_handoff_failure(uint32_t count)
{
  la_store32_rel(&trace_test_force_event_handoff_failures, count);
}

static int trace_test_take_event_handoff_failure(void)
{
  uint32_t old = la_load32_acq(&trace_test_force_event_handoff_failures);
  while (old != 0) {
    uint32_t expect = old;
    if (la_cas32(&trace_test_force_event_handoff_failures, &expect, old - 1u,
		 LA_ACQ_REL, LA_ACQ))
      return 1;
    old = expect;
  }
  return 0;
}

static int trace_test_take_startins_retry(void)
{
  uint32_t old = la_load32_acq(&trace_test_force_startins_retries);
  while (old != 0) {
    uint32_t expect = old;
    if (la_cas32(&trace_test_force_startins_retries, &expect, old - 1u,
		 LA_ACQ_REL, LA_ACQ))
      return 1;
    old = expect;
  }
  return 0;
}

void lj_trace_test_reset_retire_publish_calls(void)
{
  la_store32_rel(&trace_test_retire_publish_calls, 0);
}

uint32_t lj_trace_test_retire_publish_calls(void)
{
  return la_load32_acq(&trace_test_retire_publish_calls);
}

void lj_trace_test_reset_exit_stats(void)
{
  la_store32_rel(&trace_test_exit_calls, 0);
  la_store32_rel(&trace_test_first_exit_parent, 0);
  la_store32_rel(&trace_test_first_exitno, 0);
  la_store32_rel(&trace_test_last_exit_parent, 0);
  la_store32_rel(&trace_test_last_exitno, 0);
}

uint32_t lj_trace_test_exit_calls(void)
{
  return la_load32_acq(&trace_test_exit_calls);
}

TraceNo lj_trace_test_first_exit_parent(void)
{
  return (TraceNo)la_load32_acq(&trace_test_first_exit_parent);
}

ExitNo lj_trace_test_first_exitno(void)
{
  return (ExitNo)la_load32_acq(&trace_test_first_exitno);
}

TraceNo lj_trace_test_last_exit_parent(void)
{
  return (TraceNo)la_load32_acq(&trace_test_last_exit_parent);
}

ExitNo lj_trace_test_last_exitno(void)
{
  return (ExitNo)la_load32_acq(&trace_test_last_exitno);
}

static void trace_test_note_exit(TraceNo parent, ExitNo exitno)
{
  uint32_t call = la_add32_acqrel(&trace_test_exit_calls, 1);
  if (call == 0) {
    la_store32_rel(&trace_test_first_exit_parent, (uint32_t)parent);
    la_store32_rel(&trace_test_first_exitno, (uint32_t)exitno);
  }
  la_store32_rel(&trace_test_last_exit_parent, (uint32_t)parent);
  la_store32_rel(&trace_test_last_exitno, (uint32_t)exitno);
}
#else
#define trace_test_take_startins_retry() 0
#define trace_test_take_event_handoff_failure() 0
#define trace_test_note_exit(parent, exitno) \
  ((void)(parent), (void)(exitno))
#define trace_test_stop_checkpoint(J, stage) ((void)(J), (void)(stage))
#define trace_test_idle_flush_published(g, T) ((void)(g), (void)(T))
#endif

static int trace_scope_mark_pending(GCtrace *T)
{
  uint8_t flags = la_load8_acq(&T->unused1);
  while ((flags & TRACE_SCOPE_FLUSH_PENDING) == 0) {
    uint8_t next = (uint8_t)(flags | TRACE_SCOPE_FLUSH_PENDING);
    if (la_cas8(&T->unused1, &flags, next, LA_ACQ_REL, LA_ACQ))
      return 1;
  }
  return 0;
}

/* Gate an optimized-next root without claiming a scoped-flush transaction.
** The VM may set this bit without the recorder token. A later token owner must
** still set TRACE_SCOPE_FLUSH_PENDING, close dependencies, and cross the
** EXIT_TRACES boundary before graph teardown. */
static int trace_entry_mark_invalidated(GCtrace *T)
{
  uint8_t flags = la_load8_acq(&T->unused1);
  while ((flags & TRACE_ENTRY_INVALIDATED) == 0) {
    uint8_t next = (uint8_t)(flags | TRACE_ENTRY_INVALIDATED);
    if (la_cas8(&T->unused1, &flags, next, LA_ACQ_REL, LA_ACQ))
      return 1;
  }
  return 0;
}

/* Defined with the trace-graph mutation helpers below. Generic retirement
** publishes the body before disconnecting semantic entry edges. The admitted
** ARM64 first child is stricter: its authenticated parent edge is removed
** first, retirement is published second and its exact topology is collapsed
** last while the same recorder-token/SMR owner protects both generations. */
#define TRACE_ARM64_FIRST_SIDE_RETIRE_OTHER 0
#define TRACE_ARM64_FIRST_SIDE_RETIRE_EXACT 1
#define TRACE_ARM64_FIRST_SIDE_RETIRE_RETRY (-1)
static int trace_arm64_first_side_retire_candidate(const GCtrace *T);
static int trace_arm64_first_side_retire_edge(jit_State *J, GCtrace *T,
					      int allow_pending_descendants);
static int trace_arm64_first_side_retire_topology(jit_State *J, GCtrace *T);
static void trace_retire_disconnect(jit_State *J, GCtrace *T, int retained);
static void trace_scope_clear_slot(jit_State *J, TraceNo traceno, GCtrace *T,
				  uint64_t epoch, int idle);

/* -- Error handling ------------------------------------------------------ */

TGState *lj_jit_owner_tg_l(lua_State *L, jit_State *J)
{
  global_State *g = J2G(J);
  TGState *tg;
  uint32_t owner;
  if (!L || G(L) != g)
    return NULL;
  /*
  ** Recorder ownership is tied to the lua_State that started recording. Do not
  ** fall back through ambient TLS here: a different thread can observe J->L and
  ** otherwise mistake its own TG for the active recorder owner.
  */
  owner = lj_state_owner_acq(L);
  if (!lj_thr_id_is_owner(owner))
    return NULL;
  tg = L->tg_hint;
  if (tg && tg->gl == g && lj_tg_tid_acq(tg) == owner &&
      lj_tg_owns_state_acq(tg, L))
    return tg;
  tg = lj_tg_find_owner(g, owner);
  return tg && lj_tg_owns_state_acq(tg, L) ? tg : NULL;
}

static LJ_AINLINE uint32_t jit_token_tid_l(lua_State *L, jit_State *J)
{
  TGState *tg = lj_jit_owner_tg_l(L, J);
  return tg ? lj_tg_tid_acq(tg) : 0;
}

int lj_jit_token_try(jit_State *J)
{
  global_State *g = J2G(J);
  TGState *tg;
  uint32_t tid;
  uint32_t expect = 0;
  /* Retain shared ownership of this cache line while a compiler or its
  ** callback reservation is busy. Only zero authorizes the ownership CAS. */
  if (jit_owner_word_acq(g) != 0)
    return 0;
  tg = J2TG(J);
  tid = tg ? lj_tg_tid_acq(tg) : 0;
  if (tid == 0)
    return 0;
  return jit_token_cas(g, &expect, tid);
}

int lj_jit_token_try_l(lua_State *L, jit_State *J)
{
  global_State *g = J2G(J);
  uint32_t tid;
  uint32_t expect = 0;
  if (jit_owner_word_acq(g) != 0)
    return 0;
  tid = jit_token_tid_l(L, J);
  return tid != 0 && jit_token_cas(g, &expect, tid);
}

int lj_jit_token_held(jit_State *J)
{
  global_State *g = J2G(J);
  TGState *tg = J2TG(J);
  uint32_t tid = tg ? lj_tg_tid_acq(tg) : 0;
  return tid != 0 && jit_token_acq(g) == tid;
}

int lj_jit_token_held_l(lua_State *L, jit_State *J)
{
  uint32_t tid = jit_token_tid_l(L, J);
  return tid != 0 && jit_token_acq(J2G(J)) == tid;
}

void lj_jit_token_release(jit_State *J)
{
  global_State *g = J2G(J);
  TGState *tg = J2TG(J);
  uint32_t tid = tg ? lj_tg_tid_acq(tg) : 0;
  if (tid != 0 && jit_token_acq(g) == tid) {
    if (lj_trace_state_load(J) == LJ_TRACE_IDLE)
      jit_owner_l_rel(J, NULL);  /* Never publish an idle detachable state. */
    if (!jit_token_release_exact(g, tid)) {
      lj_assertJ(0, "recorder-token release lost exact owner word");
      abort();
    }
  }
}

void lj_jit_token_release_l(lua_State *L, jit_State *J)
{
  global_State *g = J2G(J);
  uint32_t tid = jit_token_tid_l(L, J);
  if (tid != 0 && jit_token_acq(g) == tid) {
    if (lj_trace_state_load(J) == LJ_TRACE_IDLE)
      jit_owner_l_rel(J, NULL);  /* The explicit L is valid for this release. */
    if (!jit_token_release_exact(g, tid)) {
      lj_assertJ(0, "recorder-token release lost exact owner word");
      abort();
    }
  }
}

/* Atomically make recorder scratch immutable across a future token-free VM
** event. IDLE is intentionally valid here for token-free flush callbacks.
** These primitives are deliberately not wired into callbacks until every
** waiting control caller recognizes lifecycle ownership and defers. */
int lj_jit_lifecycle_yield_l(lua_State *L, jit_State *J)
{
  global_State *g = J2G(J);
  uint32_t tid = jit_token_tid_l(L, J);
  LJJitOwnerWord old;
  if (tid == 0 || jit_owner_l_acq(J) != L)
    return 0;
  old = jit_owner_pack(tid, 0);
  return jit_owner_word_cas(g, &old, jit_owner_pack(0, tid));
}

int lj_jit_lifecycle_resume_l(lua_State *L, jit_State *J)
{
  global_State *g = J2G(J);
  uint32_t tid = jit_token_tid_l(L, J);
  LJJitOwnerWord old;
  if (tid == 0 || jit_owner_l_acq(J) != L)
    return 0;
  old = jit_owner_pack(0, tid);
  return jit_owner_word_cas(g, &old, jit_owner_pack(tid, 0));
}

int lj_jit_lifecycle_held_l(lua_State *L, jit_State *J)
{
  uint32_t tid = jit_token_tid_l(L, J);
  return tid != 0 && jit_owner_l_acq(J) == L &&
    jit_owner_word_acq(J2G(J)) == jit_owner_pack(0, tid);
}

/* -- Rooted immutable JIT event sessions ------------------------------- */

static int jit_event_span_valid(uintptr_t base, uint32_t size,
				const LJJitEventFrozenSpan *span,
				uint32_t stride, uint32_t alignment)
{
  uintptr_t address, bytes;
  uint32_t available;
  if (span->stride != stride || span->offset > size ||
      (alignment != 0 && span->offset % alignment) != 0)
    return 0;
  if ((uintptr_t)span->offset > ~(uintptr_t)0 - base)
    return 0;
  address = base + (uintptr_t)span->offset;
  if (alignment != 0 && address % alignment != 0)
    return 0;
  if (span->count == 0)
    return 1;
  available = size - span->offset;
  if (span->count > available / span->stride)
    return 0;
  bytes = (uintptr_t)span->count * (uintptr_t)span->stride;
  return bytes <= ~(uintptr_t)0 - address;
}

static int jit_event_view_geometry_valid(
  const void *data, uint32_t size, uint32_t format, uint32_t flags,
  const LJJitEventFrozenTraceHeader *trace,
  const LJJitEventFrozenSpan *ir, const LJJitEventFrozenSpan *snap,
  const LJJitEventFrozenSpan *snapmap)
{
  uintptr_t base = (uintptr_t)data;
  uint64_t irend, snapend, snapmapend;
  if (!data || size == 0 || (uintptr_t)size > ~(uintptr_t)0 - base ||
      format != LJ_JIT_EVENT_VIEW_FORMAT_TRACE_V1 || flags != 0 ||
      trace->version != LJ_JIT_EVENT_FROZEN_TRACE_VERSION ||
      trace->flags != 0 || trace->traceno == 0 || trace->nins < trace->nk ||
      trace->nk > REF_BASE || trace->nins < REF_BASE ||
      trace->linktype > LJ_TRLINK_STITCH ||
      trace->ir_ref_first != trace->nk ||
      trace->ir_ref_count != trace->nins - trace->nk ||
      trace->ir_ref_count != ir->count || trace->nsnap != snap->count ||
      trace->nsnapmap != snapmap->count || trace->nexits != trace->nsnap ||
      trace->mcloop > trace->szmcode ||
      ((trace->mcode_addr == 0) != (trace->szmcode == 0)) ||
      (trace->mcode_addr == 0 &&
       (trace->mcloop != 0 || trace->exitstub_addr != 0)) ||
      !jit_event_span_valid(base, size, ir, sizeof(IRIns),
			    __alignof__(IRIns)) ||
      !jit_event_span_valid(base, size, snap, sizeof(SnapShot),
			    __alignof__(SnapShot)) ||
      !jit_event_span_valid(base, size, snapmap, sizeof(SnapEntry),
			    __alignof__(SnapEntry)))
    return 0;
  irend = (uint64_t)ir->offset + (uint64_t)ir->count * ir->stride;
  snapend = (uint64_t)snap->offset + (uint64_t)snap->count * snap->stride;
  snapmapend = (uint64_t)snapmap->offset +
    (uint64_t)snapmap->count * snapmap->stride;
  return irend <= snap->offset && snapend <= snapmap->offset &&
    snapmapend <= size;
}

void lj_jit_event_snapshot_copy_canonical(SnapShot *dst,
					  const SnapShot *src)
{
  uint32_t mapofs;
  uint16_t ref, mcofs;
  uint8_t nslots, topslot, nent, count;
  if (LJ_UNLIKELY(!dst || !src || dst == src))
    abort();
  /* Read every live field independently. In particular, count is changed by
  ** native exits and must never participate in a plain structure load. */
  mapofs = (uint32_t)snap_mapofs_acq(src);
  ref = (uint16_t)snap_ref_acq(src);
  mcofs = (uint16_t)snap_mcofs_acq(src);
  nslots = (uint8_t)snap_nslots_acq(src);
  topslot = (uint8_t)snap_topslot_acq(src);
  nent = (uint8_t)snap_nent_acq(src);
  count = (uint8_t)snap_count_acq(src);
  /* The destination is private frozen backing. Zeroing first canonicalizes any
  ** present or future padding; release stores then prevent a compiler from
  ** coalescing the live-count access with adjacent fields. */
  memset(dst, 0, sizeof(*dst));
  la_store32_rel(&dst->mapofs, mapofs);
  la_store16_rel(&dst->ref, ref);
  la_store16_rel(&dst->mcofs, mcofs);
  la_store8_rel(&dst->nslots, nslots);
  la_store8_rel(&dst->topslot, topslot);
  la_store8_rel(&dst->nent, nent);
  snap_count_rel(dst, count);
}

int lj_jit_event_snapshot_matches_live(const SnapShot *frozen,
					const SnapShot *live)
{
  return frozen && live &&
    snap_mapofs_acq(frozen) == snap_mapofs_acq(live) &&
    snap_ref_acq(frozen) == snap_ref_acq(live) &&
    snap_mcofs_acq(frozen) == snap_mcofs_acq(live) &&
    snap_nslots_acq(frozen) == snap_nslots_acq(live) &&
    snap_topslot_acq(frozen) == snap_topslot_acq(live) &&
    snap_nent_acq(frozen) == snap_nent_acq(live);
}

int lj_jit_event_frozen_view_valid(const LJJitEventFrozenView *view)
{
  return view && view->data && view->size <= view->capacity &&
    jit_event_view_geometry_valid(view->data, view->size, view->format,
				  view->flags,
				  &view->trace, &view->ir, &view->snap,
				  &view->snapmap);
}

int lj_jit_event_session_contract_valid(uint32_t event, uint32_t owner_mode,
					uint32_t edge_proof, int has_view,
					int has_source,
					uint32_t root_count,
					uint32_t attachment_state,
					uint64_t attachment_generation,
					uint32_t callback_root_count)
{
  if (!lj_vmevent_attachment_identity_valid(attachment_state,
						    attachment_generation) ||
      callback_root_count > 1u)
    return 0;
  if (owner_mode == LJ_JIT_EVENT_OWNER_CONTINUATION_LIFECYCLE) {
    return (event == LJ_JIT_EVENT_TRACE_START ||
	    event == LJ_JIT_EVENT_RECORD) &&
      edge_proof == LJ_JIT_EVENT_EDGE_EXACT_ROOTS && has_view &&
      !has_source && root_count != 0;
  }
  if (owner_mode != LJ_JIT_EVENT_OWNER_DETACHED_IMMUTABLE)
    return 0;
  switch (event) {
  case LJ_JIT_EVENT_TRACE_STOP:
    return edge_proof == LJ_JIT_EVENT_EDGE_PINNED_SOURCE && has_view &&
      has_source && root_count == 0;
  case LJ_JIT_EVENT_TRACE_ABORT:
    return has_view &&
      ((edge_proof == LJ_JIT_EVENT_EDGE_PINNED_SOURCE && has_source &&
	root_count == 0) ||
       (edge_proof == LJ_JIT_EVENT_EDGE_EXACT_ROOTS && !has_source &&
	root_count != 0));
  case LJ_JIT_EVENT_TRACE_FLUSH:
    return edge_proof == LJ_JIT_EVENT_EDGE_NONE && !has_view &&
      !has_source && root_count == 0;
  default:
    return 0;
  }
}

static int jit_event_view_spec_valid(const LJJitEventFrozenViewSpec *view)
{
  return !view || (view->data &&
    jit_event_view_geometry_valid(view->data, view->size, view->format,
				  view->flags,
				  &view->trace, &view->ir, &view->snap,
				  &view->snapmap));
}

static TGState *jit_event_owner_tg(lua_State *L)
{
  TGState *tg;
  global_State *g;
  uint32_t actor;
  if (!L || !(g = G(L)) || !(tg = L->tg_hint) || tg->gl != g ||
      lj_tg_flags_test_acq(tg, TGF_DEAD) ||
      lj_tg_load_cur_L(tg) != L || !lj_tg_owns_state_acq(tg, L))
    return NULL;
  actor = lj_thr_actor_current();
  return actor != 0 && lj_tg_actor_acq(tg) == actor ? tg : NULL;
}

static int jit_event_root_need(uint32_t proof_count, uint32_t *need)
{
  if (!need || proof_count > LJ_ROOT_SCAN_LIMIT ||
      proof_count == ~(uint32_t)0)
    return 0;
  *need = proof_count + 1u;  /* Dedicated callback-root sentinel lane. */
  return *need > proof_count;
}

static int jit_event_size_mul(uint32_t count, size_t width, size_t *bytes)
{
  if (!bytes || width == 0 || (size_t)count > ~(size_t)0 / width)
    return 0;
  *bytes = (size_t)count * width;
  return 1;
}

static int jit_event_slot_root_geometry(const LJJitEventSessionSlot *slot,
					GCRef **rootsp, uint32_t *nrootsp,
					uint32_t *capacityp)
{
  GCRef *roots;
  uint32_t nroots, capacity;
  if (!slot)
    return 0;
  roots = (GCRef *)la_loadptr_acq((void *const *)&slot->root_data);
  nroots = la_load32_acq(&slot->root_count);
  capacity = la_load32_acq(&slot->root_capacity);
  if (!roots || ((uintptr_t)roots & (__alignof__(GCRef) - 1u)) != 0 ||
      capacity < LJ_JIT_EVENT_SESSION_ROOTS || nroots >= capacity ||
      nroots > LJ_ROOT_SCAN_LIMIT ||
      ((roots == slot->root_inline) !=
	(capacity == LJ_JIT_EVENT_SESSION_ROOTS)))
    return 0;
  if (rootsp) *rootsp = roots;
  if (nrootsp) *nrootsp = nroots;
  if (capacityp) *capacityp = capacity;
  return 1;
}

static GCfunc *jit_event_callback_handler_acq(GCRef *roots, uint32_t nroots)
{
  return (GCfunc *)(void *)gcref_acq(roots[nroots]);
}

static int jit_event_callback_handler_type(global_State *g, GCfunc *handler)
{
  LJGC2Lease lease;
  int status;
  if (!handler)
    return 1;
  status = lj_gc2_obj_lease_acquire(g, obj2gco(handler),
				    (uint32_t)~LJ_TFUNC, NULL, &lease);
  if (status < 0)
    return 0;
  lj_gc2_lease_release(&lease);
  return 1;
}

static void jit_event_slot_reset_fields(LJJitEventSessionSlot *slot)
{
  GCRef *roots;
  uint32_t nroots;
  uint32_t i;
  /* CLEANING owns the slot, but corrupt geometry still must fail-stop before
  ** the first sentinel/proof-vector write. */
  if (LJ_UNLIKELY(!jit_event_slot_root_geometry(
	  slot, &roots, &nroots, NULL)))
    abort();
  la_store64_rel(&slot->generation, 0);
  la_store32_rel(&slot->flags, 0);
  la_store32_rel(&slot->event, 0);
  la_store32_rel(&slot->owner_mode, 0);
  la_store32_rel(&slot->edge_proof, 0);
  la_store64_rel(&slot->attachment_generation, 0);
  la_store32_rel(&slot->attachment_state, LJ_VMEVENT_ATTACHMENT_INVALID);
  la_store32_rel(&slot->callback_root_count, 0);
  la_store32_rel(&slot->control_borrow_state, 0);
  la_store64_rel(&slot->control_borrow_generation, 0);
  la_storeptr_rel((void **)&slot->saved_jit_owner_L, NULL);
  la_store32_rel(&slot->owner_tid, 0);
  la_store32_rel(&slot->owner_actor, 0);
  la_storeptr_rel((void **)&slot->owner_L, NULL);
  setgcrefrel(slot->owner_root, NULL);
  la_storeptr_rel((void **)&slot->source, NULL);
  la_store32_rel(&slot->source_traceno, 0);
  /* Clear the callback lane independently: it is not one of nroots frozen
  ** proof edges and must not survive CLOSED-to-FREE reuse. */
  setgcrefrel(roots[nroots], NULL);
  for (i = 0; i < nroots; i++)
    setgcrefrel(roots[i], NULL);
  la_store32_rel(&slot->root_count, 0);
  slot->view.size = 0;
  slot->view.format = LJ_JIT_EVENT_VIEW_FORMAT_NONE;
  slot->view.flags = 0;
  memset(&slot->view.trace, 0, sizeof(slot->view.trace));
  memset(&slot->view.ir, 0, sizeof(slot->view.ir));
  memset(&slot->view.snap, 0, sizeof(slot->view.snap));
  memset(&slot->view.snapmap, 0, sizeof(slot->view.snapmap));
}

static int jit_event_slot_cleanup(global_State *g,
				  LJJitEventSessionSlot *slot,
				  uint32_t expected_state)
{
  uint32_t state = expected_state;
  uint32_t flags;
  GCtrace *source;
  if (la_load32_acq(&slot->readers) != 0 ||
      !la_cas32(&slot->state, &state, LJ_JIT_EVENT_SLOT_CLEANING,
		LA_ACQ_REL, LA_ACQ))
    return 0;
  /* No admitted reader can name the immutable fields after CLEANING wins.
  ** A late pre-close reader may transiently increment readers, but its global
  ** sequence recheck fails before the first field dereference. */
  flags = la_load32_acq(&slot->flags);
  source = (GCtrace *)la_loadptr_acq((void *const *)&slot->source);
  if ((flags & LJ_JIT_EVENT_SLOT_F_SOURCE_PIN) != 0) {
    if (LJ_UNLIKELY(!source))
      abort();
    lj_trace_native_unpin(g, source);
  }
  jit_event_slot_reset_fields(slot);
  la_store32_rel(&slot->state, LJ_JIT_EVENT_SLOT_FREE);
  return 1;
}

static void jit_event_slot_reader_drop(TGState *tg,
				       LJJitEventSessionSlot *slot)
{
  uint32_t old = la_sub32_acqrel(&slot->readers, 1);
  if (LJ_UNLIKELY(old == 0))
    abort();
  if (old == 1 && la_load32_acq(&slot->state) == LJ_JIT_EVENT_SLOT_CLOSED)
    (void)jit_event_slot_cleanup(tg->gl, slot, LJ_JIT_EVENT_SLOT_CLOSED);
}

static int jit_event_slot_claim(global_State *g, LJJitEventSessions *sessions,
				uint32_t *slot_index)
{
  uint32_t i;
  for (i = 0; i < LJ_JIT_EVENT_SESSION_SLOTS; i++) {
    LJJitEventSessionSlot *slot = &sessions->slot[i];
    uint32_t state = la_load32_acq(&slot->state);
    if (state == LJ_JIT_EVENT_SLOT_CLOSED &&
	la_load32_acq(&slot->readers) == 0) {
      (void)jit_event_slot_cleanup(g, slot, LJ_JIT_EVENT_SLOT_CLOSED);
      state = la_load32_acq(&slot->state);
    }
    if (state == LJ_JIT_EVENT_SLOT_FREE) {
      uint32_t expect = LJ_JIT_EVENT_SLOT_FREE;
      if (la_cas32(&slot->state, &expect, LJ_JIT_EVENT_SLOT_BUILDING,
		   LA_ACQ_REL, LA_ACQ)) {
	/* A stale reader is allowed to arrive after cleanup, but cannot pass its
	** publication recheck.  Do not overwrite its slot until it leaves. */
	if (la_load32_acq(&slot->readers) == 0) {
	  *slot_index = i;
	  return 1;
	}
	la_store32_rel(&slot->state, LJ_JIT_EVENT_SLOT_FREE);
      }
    }
  }
  return 0;
}

static int jit_event_view_matches_source(const LJJitEventFrozenViewSpec *view,
					 GCtrace *source, TraceNo traceno)
{
  const LJJitEventFrozenTraceHeader *h;
  const unsigned char *data;
  const IRIns *source_ir;
  const SnapShot *source_snap;
  const SnapEntry *source_snapmap;
  GCproto *pt;
  const BCIns *pc, *bc;
  uintptr_t pca, bca, bce;
  uint32_t pcpos, i;
  if (!view)
    return 1;
  h = &view->trace;
  data = (const unsigned char *)view->data;
  pt = trace_startpt_acq(source);
  pc = trace_startpc_acq(source);
  if (!pt || !pc)
    return 0;
  bc = proto_bc(pt);
  pca = (uintptr_t)pc;
  bca = (uintptr_t)bc;
  bce = bca + (uintptr_t)pt->sizebc * sizeof(BCIns);
  if (bce < bca || pca < bca || pca >= bce ||
      (pca - bca) % sizeof(BCIns) != 0)
    return 0;
  pcpos = (uint32_t)((pca - bca) / sizeof(BCIns));
  /* Prove every live allocation bound before using frozen counts to index the
  ** source arrays. Geometry alone constrains only the copied byte buffer. */
  if (h->traceno != traceno || h->root != trace_root_acq(source) ||
      h->link != trace_link_acq(source) ||
      h->linktype != (uint32_t)trace_linktype_acq(source) ||
      h->nins != (uint32_t)trace_nins_acq(source) ||
      h->nk != (uint32_t)trace_nk_acq(source) ||
      h->nsnap != (uint32_t)trace_nsnap_acq(source) ||
      h->nsnapmap != (uint32_t)trace_nsnapmap_acq(source) ||
      h->startpc_pos != pcpos || h->startins != trace_startins_acq(source) ||
      h->mcode_addr != (uint64_t)(uintptr_t)trace_mcode_acq(source) ||
      h->szmcode != (uint32_t)trace_szmcode_acq(source) ||
      h->mcloop != (uint32_t)trace_mcloop_acq(source) ||
      h->exitstub_addr !=
	(uint64_t)(uintptr_t)trace_exitstub_acq(source) ||
      h->nexits != (uint32_t)trace_nsnap_acq(source))
    return 0;
  source_ir = trace_ir_acq(source);
  source_snap = trace_snap_acq(source);
  source_snapmap = trace_snapmap_acq(source);
  if ((view->ir.count != 0 && !source_ir) ||
      (view->snap.count != 0 && !source_snap) ||
      (view->snapmap.count != 0 && !source_snapmap))
    return 0;
  for (i = 0; i < view->snap.count; i++) {
    const SnapShot *frozen =
      (const SnapShot *)(const void *)(data + view->snap.offset) + i;
    if (!lj_jit_event_snapshot_matches_live(frozen, source_snap + i))
      return 0;
  }
  return (view->ir.count == 0 ||
     memcmp(data + view->ir.offset, source_ir + h->nk,
	    (size_t)view->ir.count * sizeof(IRIns)) == 0) &&
    (view->snapmap.count == 0 ||
     memcmp(data + view->snapmap.offset, source_snapmap,
	    (size_t)view->snapmap.count * sizeof(SnapEntry)) == 0);
}

static int jit_event_source_pin(global_State *g, GCtrace *source,
				TraceNo traceno,
				const LJJitEventFrozenViewSpec *view)
{
  jit_State *J = G2J(g);
  GCtrace *published;
  int pinned = 0;
  if (!source || traceno == 0 || !lj_gc2_smr_read_try(g))
    return 0;
  published = traceref_safe(J, traceno);
  if (published == source && lj_trace_native_pin(source)) {
    published = traceref_safe(J, traceno);
	if (published == source && jit_event_view_matches_source(view, source,
							traceno) &&
	lj_trace_native_mark_pinned(g, source, traceno))
      pinned = 1;
    if (!pinned)
      lj_trace_native_unpin(g, source);
  }
  lj_gc2_smr_read_leave(g);
  return pinned;
}

void lj_jit_event_sessions_init(TGState *tg)
{
  LJJitEventSessions *sessions;
  uint32_t i, j;
  if (LJ_UNLIKELY(!tg))
    abort();
  sessions = &tg->jit_event_sessions;
  memset(sessions, 0, sizeof(*sessions));
  /* Only g->main_tg's copy is the universe descriptor. Initializing every
  ** append-only TG copy here keeps secondary allocation/bootstrap symmetric
  ** without ever publishing those unused copies. */
  memset(&tg->jit_trace_stream, 0, sizeof(tg->jit_trace_stream));
  /* As with the stream, only the main-TG attachment-clock array is an
  ** authority.  Production jit.attach() does not publish it yet. */
  memset(tg->jit_event_attachment, 0, sizeof(tg->jit_event_attachment));
  la_store32_rlx(&sessions->active_slot, LJ_JIT_EVENT_SESSION_SLOTS);
  for (i = 0; i < LJ_JIT_EVENT_SESSION_SLOTS; i++) {
    LJJitEventSessionSlot *slot = &sessions->slot[i];
    for (j = 0; j < LJ_JIT_EVENT_SESSION_ROOTS; j++)
      setgcrefrel(slot->root_inline[j], NULL);
    la_storeptr_rlx((void **)&slot->root_data, slot->root_inline);
    la_store32_rlx(&slot->root_capacity, LJ_JIT_EVENT_SESSION_ROOTS);
    la_store32_rlx(&slot->callback_root_count, 0);
    la_store32_rlx(&slot->attachment_state,
		   LJ_VMEVENT_ATTACHMENT_INVALID);
    setgcrefrel(slot->owner_root, NULL);
    la_store32_rlx(&slot->state, LJ_JIT_EVENT_SLOT_FREE);
  }
}

int lj_jit_event_sessions_quiescent(TGState *tg)
{
  LJJitEventSessions *sessions;
  uint64_t sequence;
  uint32_t i;
  if (!tg ||
      !lj_jit_event_callback_idle(tg) ||
      (tg->gl && tg == tg->gl->main_tg &&
       !lj_jit_trace_stream_idle(tg->gl)) ||
      lj_jit_trace_stream_names_tg(tg->gl, tg))
    return 0;
  sessions = &tg->jit_event_sessions;
  sequence = la_load64_acq(&sessions->sequence);
  if ((sequence & 1u) != 0 ||
      la_load32_acq(&sessions->state) != LJ_JIT_EVENT_PUBLICATION_IDLE ||
      la_load32_acq(&sessions->active_slot) != LJ_JIT_EVENT_SESSION_SLOTS ||
      la_load64_acq(&sessions->active_generation) != 0)
    return 0;
  for (i = 0; i < LJ_JIT_EVENT_SESSION_SLOTS; i++) {
    LJJitEventSessionSlot *slot = &sessions->slot[i];
    uint32_t state = la_load32_acq(&slot->state);
    if (state == LJ_JIT_EVENT_SLOT_CLOSED &&
	la_load32_acq(&slot->readers) == 0) {
      (void)jit_event_slot_cleanup(tg->gl, slot, LJ_JIT_EVENT_SLOT_CLOSED);
      state = la_load32_acq(&slot->state);
    }
    if (state != LJ_JIT_EVENT_SLOT_FREE ||
	la_load32_acq(&slot->readers) != 0)
      return 0;
  }
  return !(tg->gl && tg == tg->gl->main_tg &&
	   !lj_jit_trace_stream_idle(tg->gl)) &&
    !lj_jit_trace_stream_names_tg(tg->gl, tg) &&
    la_load64_acq(&sessions->sequence) == sequence &&
    la_load32_acq(&sessions->state) == LJ_JIT_EVENT_PUBLICATION_IDLE &&
    la_load32_acq(&sessions->active_slot) == LJ_JIT_EVENT_SESSION_SLOTS &&
    la_load64_acq(&sessions->active_generation) == 0;
}

int lj_jit_event_sessions_logical_detach_ready(TGState *tg)
{
  LJJitEventSessions *sessions;
  uint64_t sequence;
  uint32_t i;
  if (!tg ||
      !lj_jit_event_callback_idle(tg) ||
      (tg->gl && tg == tg->gl->main_tg &&
       !lj_jit_trace_stream_idle(tg->gl)) ||
      lj_jit_trace_stream_names_tg(tg->gl, tg))
    return 0;
  sessions = &tg->jit_event_sessions;
  sequence = la_load64_acq(&sessions->sequence);
  if ((sequence & 1u) != 0 ||
      la_load32_acq(&sessions->state) != LJ_JIT_EVENT_PUBLICATION_IDLE ||
      la_load32_acq(&sessions->active_slot) != LJ_JIT_EVENT_SESSION_SLOTS ||
      la_load64_acq(&sessions->active_generation) != 0)
    return 0;
  for (i = 0; i < LJ_JIT_EVENT_SESSION_SLOTS; i++) {
    uint32_t state = la_load32_acq(&sessions->slot[i].state);
    /* CLEANING is either this single actor's completed-before-detach path or a
    ** last snapshot reader which still owns GC2 SMR. In the latter case TG
    ** physical reclaim cannot pass until cleanup and read-leave both finish. */
    if (state != LJ_JIT_EVENT_SLOT_FREE &&
	state != LJ_JIT_EVENT_SLOT_CLOSED &&
	state != LJ_JIT_EVENT_SLOT_CLEANING)
      return 0;
  }
  return !(tg->gl && tg == tg->gl->main_tg &&
	   !lj_jit_trace_stream_idle(tg->gl)) &&
    !lj_jit_trace_stream_names_tg(tg->gl, tg) &&
    la_load64_acq(&sessions->sequence) == sequence &&
    la_load32_acq(&sessions->state) == LJ_JIT_EVENT_PUBLICATION_IDLE &&
    la_load32_acq(&sessions->active_slot) == LJ_JIT_EVENT_SESSION_SLOTS &&
    la_load64_acq(&sessions->active_generation) == 0;
}

int lj_jit_event_sessions_detach_ready(TGState *tg)
{
  LJJitOwnerWord owner_word;
  uint32_t tid;
  if (!tg || !(tid = lj_tg_tid_acq(tg)))
    return 0;
  owner_word = jit_owner_word_acq(tg->gl);
  return jit_owner_token(owner_word) != tid &&
    jit_owner_lifecycle(owner_word) != tid &&
    lj_jit_event_sessions_quiescent(tg);
}

int lj_jit_event_sessions_fini(global_State *g, TGState *tg)
{
  LJJitEventSessions *sessions;
  uint64_t sequence;
  uint32_t i;
  if (!g || !tg || tg->gl != g || !lj_jit_event_callback_idle(tg) ||
      (tg == g->main_tg && !lj_jit_trace_stream_idle(g)) ||
      lj_jit_trace_stream_names_tg(g, tg))
    return 0;
  sessions = &tg->jit_event_sessions;
  sequence = la_load64_acq(&sessions->sequence);
  /* Physical finalization may follow a DEAD TG whose owner word was already
  ** cleared. Secondary logical detach may leave CLOSED readers under their SMR
  ** leases; physical finalization repeats strict slot quiescence so post-DEAD
  ** cleanup remains retryable and idempotent. */
  if ((sequence & 1u) != 0 ||
      la_load32_acq(&sessions->state) != LJ_JIT_EVENT_PUBLICATION_IDLE ||
      la_load32_acq(&sessions->active_slot) != LJ_JIT_EVENT_SESSION_SLOTS ||
      la_load64_acq(&sessions->active_generation) != 0)
    return 0;
  for (i = 0; i < LJ_JIT_EVENT_SESSION_SLOTS; i++) {
    LJJitEventSessionSlot *slot = &sessions->slot[i];
    uint32_t state = la_load32_acq(&slot->state);
    if (state == LJ_JIT_EVENT_SLOT_CLOSED &&
	la_load32_acq(&slot->readers) == 0) {
      (void)jit_event_slot_cleanup(g, slot, LJ_JIT_EVENT_SLOT_CLOSED);
      state = la_load32_acq(&slot->state);
    }
    if (state != LJ_JIT_EVENT_SLOT_FREE ||
	la_load32_acq(&slot->readers) != 0)
      return 0;
  }
  if (la_load64_acq(&sessions->sequence) != sequence ||
      la_load32_acq(&sessions->state) != LJ_JIT_EVENT_PUBLICATION_IDLE ||
      la_load32_acq(&sessions->active_slot) != LJ_JIT_EVENT_SESSION_SLOTS ||
      la_load64_acq(&sessions->active_generation) != 0 ||
      (tg == g->main_tg && !lj_jit_trace_stream_idle(g)) ||
      lj_jit_trace_stream_names_tg(g, tg))
    return 0;
  for (i = 0; i < LJ_JIT_EVENT_SESSION_SLOTS; i++) {
    LJJitEventFrozenView *view = &sessions->slot[i].view;
    LJJitEventSessionSlot *slot = &sessions->slot[i];
    GCRef *roots = (GCRef *)
      la_loadptr_acq((void *const *)&slot->root_data);
    free(view->data);
    view->data = NULL;
    view->capacity = 0;
    if (roots != slot->root_inline)
      free(roots);
    la_storeptr_rel((void **)&slot->root_data, slot->root_inline);
    la_store32_rel(&slot->root_capacity, LJ_JIT_EVENT_SESSION_ROOTS);
  }
  return 1;
}

static int jit_event_slot_root_reserve(LJJitEventSessionSlot *slot,
				       uint32_t need)
{
  GCRef *roots;
  uint32_t capacity;
  uint32_t next, i;
  size_t bytes;
  void *data;
  if (need == 0 ||
      !jit_event_slot_root_geometry(slot, &roots, NULL, &capacity))
    return 0;
  if (need <= capacity)
    return 1;
  next = capacity ? capacity : LJ_JIT_EVENT_SESSION_ROOTS;
  while (next < need) {
    if (next > ~(uint32_t)0 / 2u) {
      next = need;
      break;
    }
    next *= 2u;
  }
  if (!jit_event_size_mul(next, sizeof(GCRef), &bytes))
    return 0;
  if (roots == slot->root_inline) {
    data = malloc(bytes);
    if (data)
      for (i = 0; i < next; i++)
        setgcrefrel(((GCRef *)data)[i], NULL);
  } else {
    data = realloc(roots, bytes);
    if (data)
      for (i = capacity; i < next; i++)
        setgcrefrel(((GCRef *)data)[i], NULL);
  }
  if (!data)
    return 0;
  la_storeptr_rel((void **)&slot->root_data, data);
  la_store32_rel(&slot->root_capacity, next);
  return 1;
}

static int jit_event_ranges_overlap(const void *a, size_t asize,
				    const void *b, size_t bsize)
{
  uintptr_t ap = (uintptr_t)a, bp = (uintptr_t)b;
  uintptr_t ae, be;
  if (!a || !b || asize == 0 || bsize == 0)
    return 0;
  if (asize > ~(uintptr_t)0 - ap || bsize > ~(uintptr_t)0 - bp)
    return 1;
  ae = ap + asize;
  be = bp + bsize;
  return ap < be && bp < ae;
}

static int jit_event_inputs_alias_retained(
  const LJJitEventSessions *sessions, const LJJitEventSessionSpec *spec)
{
  size_t input_root_bytes;
  uint32_t i;
  if (!jit_event_size_mul(spec->root_count, sizeof(*spec->roots),
			  &input_root_bytes))
    return 1;
  for (i = 0; i < LJ_JIT_EVENT_SESSION_SLOTS; i++) {
    const LJJitEventSessionSlot *slot = &sessions->slot[i];
    GCRef *roots;
    uint32_t capacity;
    size_t root_bytes;
    if (!jit_event_slot_root_geometry(slot, &roots, NULL, &capacity) ||
	!jit_event_size_mul(capacity, sizeof(*roots), &root_bytes))
      return 1;
    if (spec->root_count != 0 &&
	(jit_event_ranges_overlap(spec->roots, input_root_bytes,
				  roots, root_bytes) ||
	 jit_event_ranges_overlap(spec->roots, input_root_bytes,
				  slot->view.data, slot->view.capacity)))
      return 1;
    if (spec->view &&
	(jit_event_ranges_overlap(spec->view->data, spec->view->size,
				  roots, root_bytes) ||
	 jit_event_ranges_overlap(spec->view->data, spec->view->size,
				  slot->view.data, slot->view.capacity)))
      return 1;
  }
  return 0;
}

static int jit_event_session_publish_l(lua_State *L, jit_State *J,
				       const LJJitEventSessionSpec *spec,
				       LJJitEventSessionHandle *handle)
{
  TGState *tg = jit_event_owner_tg(L);
  global_State *g;
  LJJitEventSessions *sessions;
  LJJitEventSessionSlot *slot;
  GCRef *slot_roots;
  LJGC2Lease callback_lease;
  uint64_t sequence, generation;
  uint32_t slot_index, i, tid, flags = 0, root_need;
  int callback_lease_held = 0;
  if (!J || !tg || G(L) != J2G(J) || !spec || !handle ||
      !jit_event_root_need(spec->root_count, &root_need) ||
      (spec->root_count != 0 && !spec->roots) ||
      spec->callback_root_count > 1u ||
      ((spec->callback_handler != NULL) !=
	(spec->callback_root_count == 1u)) ||
      (!!spec->source != (spec->source_traceno != 0)) ||
      !lj_jit_event_session_contract_valid(spec->event, spec->owner_mode,
					  spec->edge_proof,
					  spec->view != NULL,
					  spec->source != NULL,
					  spec->root_count,
					  spec->attachment_state,
					  spec->attachment_generation,
					  spec->callback_root_count) ||
      !jit_event_view_spec_valid(spec->view))
    return 0;
  if (spec->event == LJ_JIT_EVENT_TRACE_ABORT &&
      spec->owner_mode == LJ_JIT_EVENT_OWNER_DETACHED_IMMUTABLE &&
      spec->edge_proof == LJ_JIT_EVENT_EDGE_EXACT_ROOTS &&
      (spec->view->trace.mcode_addr != 0 ||
       spec->view->trace.szmcode != 0 || spec->view->trace.mcloop != 0 ||
       spec->view->trace.exitstub_addr != 0))
    return 0;  /* No native/source lease survives detached low->zero. */
  g = tg->gl;
  /* Admission precedes the first handler-body read and remains held until the
  ** sentinel, even publication and second active-cycle barrier are durable.
  ** Besides lifetime, the exact lease rejects stale, foreign and non-FUNC
  ** candidates without peeking through an unauthorised raw pointer. */
  if (spec->callback_handler) {
    if (lj_gc2_obj_lease_acquire(g, obj2gco(spec->callback_handler),
				 (uint32_t)~LJ_TFUNC, NULL,
				 &callback_lease) < 0)
      return 0;
    callback_lease_held = 1;
  }
  tid = lj_tg_tid_acq(tg);
  /* Building the immutable continuation is a recorder/control operation. The
  ** future callback cutover publishes it completely before yielding this exact
  ** low-half token into the high-half lifecycle reservation. */
  if (tid == 0 || jit_owner_word_acq(g) != jit_owner_pack(tid, 0) ||
      jit_owner_l_acq(J) != L)
    goto fail_callback_lease;
  sessions = &tg->jit_event_sessions;
  /* This must precede even the first root-element load: a CLOSED slot's last
  ** reader may concurrently zero its retained vector. */
  if (jit_event_inputs_alias_retained(sessions, spec))
    goto fail_callback_lease;
  for (i = 0; i < spec->root_count; i++)
    if (!spec->roots[i])
      goto fail_callback_lease;
  sequence = la_load64_acq(&sessions->sequence);
  /* Reserve sequence headroom for both this even->even publication and the
  ** matching close. An ACTIVE session at MAX-1 could never be unpublished. */
  if ((sequence & 1u) != 0 || sequence > ~(uint64_t)4 ||
      la_load32_acq(&sessions->state) != LJ_JIT_EVENT_PUBLICATION_IDLE ||
      la_load32_acq(&sessions->active_slot) != LJ_JIT_EVENT_SESSION_SLOTS ||
      la_load64_acq(&sessions->active_generation) != 0 ||
      !jit_event_slot_claim(g, sessions, &slot_index))
    goto fail_callback_lease;
  slot = &sessions->slot[slot_index];
  generation = la_load64_acq(&sessions->next_generation);
  if (generation == ~(uint64_t)0) {
    la_store32_rel(&slot->state, LJ_JIT_EVENT_SLOT_FREE);
    goto fail_callback_lease;
  }
  generation++;
  if (!jit_event_slot_root_reserve(slot, root_need)) {
    la_store32_rel(&slot->state, LJ_JIT_EVENT_SLOT_FREE);
    goto fail_callback_lease;
  }
  if (spec->source &&
      spec->view->trace.traceno != spec->source_traceno) {
    la_store32_rel(&slot->state, LJ_JIT_EVENT_SLOT_FREE);
    goto fail_callback_lease;
  }
  if (spec->view && spec->view->size > slot->view.capacity) {
    void *data = realloc(slot->view.data, spec->view->size);
    if (!data) {
      la_store32_rel(&slot->state, LJ_JIT_EVENT_SLOT_FREE);
      goto fail_callback_lease;
    }
    slot->view.data = data;
    slot->view.capacity = spec->view->size;
  }
  if (spec->source &&
      !jit_event_source_pin(g, spec->source, spec->source_traceno,
			    spec->view)) {
    la_store32_rel(&slot->state, LJ_JIT_EVENT_SLOT_FREE);
    goto fail_callback_lease;
  }
  if (spec->source)
    flags |= LJ_JIT_EVENT_SLOT_F_SOURCE_PIN;
  if (spec->callback_root_count != 0)
    flags |= LJ_JIT_EVENT_SLOT_F_CALLBACK_ROOT;
  if (spec->view) {
    memcpy(slot->view.data, spec->view->data, spec->view->size);
    slot->view.size = spec->view->size;
    slot->view.format = spec->view->format;
    slot->view.flags = spec->view->flags;
    slot->view.trace = spec->view->trace;
    slot->view.ir = spec->view->ir;
    slot->view.snap = spec->view->snap;
    slot->view.snapmap = spec->view->snapmap;
    flags |= LJ_JIT_EVENT_SLOT_F_VIEW;
  }
  la_store64_rel(&slot->generation, generation);
  la_store32_rel(&slot->flags, flags);
  la_store32_rel(&slot->event, spec->event);
  la_store32_rel(&slot->owner_mode, spec->owner_mode);
  la_store32_rel(&slot->edge_proof, spec->edge_proof);
  la_store64_rel(&slot->attachment_generation,
		 spec->attachment_generation);
  la_store32_rel(&slot->attachment_state, spec->attachment_state);
  la_store32_rel(&slot->control_borrow_state, 0);
  la_store64_rel(&slot->control_borrow_generation, 0);
  la_storeptr_rel((void **)&slot->saved_jit_owner_L, NULL);
  la_store32_rel(&slot->root_count, spec->root_count);
  la_store32_rel(&slot->owner_tid, tid);
  la_store32_rel(&slot->owner_actor, lj_tg_actor_acq(tg));
  la_storeptr_rel((void **)&slot->owner_L, L);
  setgcrefrel(slot->owner_root, obj2gco(L));
  la_storeptr_rel((void **)&slot->source, spec->source);
  la_store32_rel(&slot->source_traceno, spec->source_traceno);
  slot_roots = (GCRef *)la_loadptr_acq((void *const *)&slot->root_data);
  for (i = 0; i < spec->root_count; i++) {
    GCobj *root = spec->roots[i];
    setgcrefrel(slot_roots[i], root);
    if (root)
      lj_gc_pubobjroot(L, root);  /* Pre-publication active-cycle barrier. */
  }
  setgcrefrel(slot_roots[spec->root_count],
	      spec->callback_handler ? obj2gco(spec->callback_handler) : NULL);
  la_store32_rel(&slot->callback_root_count, spec->callback_root_count);
  if (spec->callback_handler)
    lj_gc_pubobjroot(L, obj2gco(spec->callback_handler));
  lj_gc_pubobjroot(L, obj2gco(L));
  if (spec->source)
    lj_gc_pubobjroot(L, obj2gco(spec->source));
  if (!la_cas64(&sessions->sequence, &sequence, sequence + 1u,
		LA_ACQ_REL, LA_ACQ)) {
    la_store32_rel(&slot->state, LJ_JIT_EVENT_SLOT_CLOSED);
    (void)jit_event_slot_cleanup(g, slot, LJ_JIT_EVENT_SLOT_CLOSED);
    goto fail_callback_lease;
  }
  if (LJ_UNLIKELY(la_load32_acq(&sessions->state) !=
		   LJ_JIT_EVENT_PUBLICATION_IDLE))
    abort();
  la_store64_rel(&sessions->next_generation, generation);
  la_store32_rel(&slot->state, LJ_JIT_EVENT_SLOT_ACTIVE);
  la_store64_rel(&sessions->active_generation, generation);
  la_store32_rel(&sessions->active_slot, slot_index);
  la_store32_rel(&sessions->state, LJ_JIT_EVENT_PUBLICATION_ACTIVE);
  la_store64_rel(&sessions->sequence, sequence + 2u);
  /* Close a MARK/WEAK/SWEEP activation edge which crossed the even publish. */
  for (i = 0; i < spec->root_count; i++)
    if (spec->roots[i])
      lj_gc_pubobjroot(L, spec->roots[i]);
  if (spec->callback_handler)
    lj_gc_pubobjroot(L, obj2gco(spec->callback_handler));
  lj_gc_pubobjroot(L, obj2gco(L));
  if (spec->source)
    lj_gc_pubobjroot(L, obj2gco(spec->source));
  handle->generation = generation;
  handle->slot = slot_index;
  handle->owner_mode = spec->owner_mode;
  if (callback_lease_held)
    lj_gc2_lease_release(&callback_lease);
  return 1;

fail_callback_lease:
  if (callback_lease_held)
    lj_gc2_lease_release(&callback_lease);
  return 0;
}

static int jit_event_session_unpublish_l(
  lua_State *L, jit_State *J, const LJJitEventSessionHandle *handle)
{
  TGState *tg = jit_event_owner_tg(L);
  LJJitEventSessions *sessions;
  LJJitEventSessionSlot *slot;
  uint64_t sequence;
  uint32_t tid;
  if (!J || !tg || G(L) != J2G(J) || !handle ||
      handle->generation == 0 || handle->slot >= LJ_JIT_EVENT_SESSION_SLOTS ||
      (handle->owner_mode != LJ_JIT_EVENT_OWNER_CONTINUATION_LIFECYCLE &&
       handle->owner_mode != LJ_JIT_EVENT_OWNER_DETACHED_IMMUTABLE))
    return 0;
  /* The callback descriptor's owner_L is comparison-only; the ACTIVE session
  ** is its sole root authority.  Exact owner teardown must therefore precede
  ** every normal, rollback, stream-close, or terminal session unpublication. */
  if (!lj_jit_event_callback_idle(tg))
    return 0;
  sessions = &tg->jit_event_sessions;
  tid = lj_tg_tid_acq(tg);
  if (tid == 0 ||
      (handle->owner_mode == LJ_JIT_EVENT_OWNER_CONTINUATION_LIFECYCLE &&
       (jit_owner_word_acq(tg->gl) != jit_owner_pack(tid, 0) ||
	jit_owner_l_acq(J) != L)))
    return 0;
  slot = &sessions->slot[handle->slot];
  sequence = la_load64_acq(&sessions->sequence);
  if ((sequence & 1u) != 0 || sequence > ~(uint64_t)2 ||
      la_load32_acq(&sessions->state) != LJ_JIT_EVENT_PUBLICATION_ACTIVE ||
      la_load32_acq(&sessions->active_slot) != handle->slot ||
      la_load64_acq(&sessions->active_generation) != handle->generation ||
      la_load64_acq(&sessions->next_generation) != handle->generation ||
      la_load32_acq(&slot->state) != LJ_JIT_EVENT_SLOT_ACTIVE ||
      la_load64_acq(&slot->generation) != handle->generation ||
      la_load32_acq(&slot->owner_mode) != handle->owner_mode ||
      !la_cas64(&sessions->sequence, &sequence, sequence + 1u,
		LA_ACQ_REL, LA_ACQ))
    return 0;
  la_store32_rel(&slot->state, LJ_JIT_EVENT_SLOT_CLOSED);
  la_store64_rel(&sessions->active_generation, 0);
  la_store32_rel(&sessions->active_slot, LJ_JIT_EVENT_SESSION_SLOTS);
  la_store32_rel(&sessions->state, LJ_JIT_EVENT_PUBLICATION_IDLE);
  la_store64_rel(&sessions->sequence, sequence + 2u);
  if (la_load32_acq(&slot->readers) == 0)
    (void)jit_event_slot_cleanup(tg->gl, slot, LJ_JIT_EVENT_SLOT_CLOSED);
  return 1;
}

static int jit_event_session_active_handle(
  TGState *tg, const LJJitEventSessionHandle *handle)
{
  LJJitEventSessions *sessions;
  LJJitEventSessionSlot *slot;
  uint64_t sequence;
  if (!tg || !handle || handle->generation == 0 ||
      handle->slot >= LJ_JIT_EVENT_SESSION_SLOTS)
    return 0;
  sessions = &tg->jit_event_sessions;
  sequence = la_load64_acq(&sessions->sequence);
  if ((sequence & 1u) != 0 ||
      la_load32_acq(&sessions->state) != LJ_JIT_EVENT_PUBLICATION_ACTIVE ||
      la_load32_acq(&sessions->active_slot) != handle->slot ||
      la_load64_acq(&sessions->active_generation) != handle->generation ||
      la_load64_acq(&sessions->next_generation) != handle->generation)
    return 0;
  slot = &sessions->slot[handle->slot];
  return la_load32_acq(&slot->state) == LJ_JIT_EVENT_SLOT_ACTIVE &&
    la_load64_acq(&slot->generation) == handle->generation &&
    la_load32_acq(&slot->owner_mode) == handle->owner_mode &&
    la_load64_acq(&sessions->sequence) == sequence;
}

int lj_jit_event_session_begin_l(lua_State *L, jit_State *J,
				 const LJJitEventSessionSpec *spec,
				 LJJitEventSessionHandle *handle)
{
  TGState *tg;
  global_State *g;
  TraceState trace_state;
  uint32_t tid;
  if (!handle)
    return 0;
  memset(handle, 0, sizeof(*handle));
  if (!L || !J || G(L) != J2G(J) || !(tg = jit_event_owner_tg(L)) ||
      tg != lj_jit_owner_tg_l(L, J) || !spec)
    return 0;
  g = tg->gl;
  tid = lj_tg_tid_acq(tg);
  trace_state = lj_trace_state_load(J);
  if (tid == 0 || jit_owner_word_acq(g) != jit_owner_pack(tid, 0) ||
      jit_owner_l_acq(J) != L ||
      (spec->owner_mode == LJ_JIT_EVENT_OWNER_CONTINUATION_LIFECYCLE &&
       ((spec->event == LJ_JIT_EVENT_TRACE_START &&
	 trace_state != LJ_TRACE_START) ||
	(spec->event == LJ_JIT_EVENT_RECORD &&
	 trace_state != LJ_TRACE_RECORD &&
	 trace_state != LJ_TRACE_RECORD_1ST))) ||
      (spec->owner_mode == LJ_JIT_EVENT_OWNER_DETACHED_IMMUTABLE &&
       trace_state != LJ_TRACE_IDLE) ||
      !jit_event_session_publish_l(L, J, spec, handle))
    return 0;

  /* Deterministic coverage of the post-publication rollback edge. Production
  ** CAS failure has the same low-owner cleanup, unless ownership corruption
  ** makes a safe rollback impossible. */
  if (trace_test_take_event_handoff_failure()) {
    if (LJ_UNLIKELY(jit_owner_word_acq(g) != jit_owner_pack(tid, 0) ||
		    jit_owner_l_acq(J) != L ||
		    !jit_event_session_unpublish_l(L, J, handle)))
      abort();
    memset(handle, 0, sizeof(*handle));
    return 0;
  }

  if (spec->owner_mode == LJ_JIT_EVENT_OWNER_CONTINUATION_LIFECYCLE) {
    if (lj_jit_lifecycle_yield_l(L, J))
      return 1;
    if (LJ_UNLIKELY(jit_owner_word_acq(g) != jit_owner_pack(tid, 0) ||
		    jit_owner_l_acq(J) != L ||
		    !jit_event_session_unpublish_l(L, J, handle)))
      abort();
    memset(handle, 0, sizeof(*handle));
    return 0;
  }

  if (LJ_UNLIKELY(spec->owner_mode !=
		  LJ_JIT_EVENT_OWNER_DETACHED_IMMUTABLE))
    abort();  /* The publication contract rejected every other mode. */
  jit_owner_l_rel(J, NULL);
  if (jit_token_release_exact(g, tid))
    return 1;
  if (jit_owner_word_acq(g) == jit_owner_pack(tid, 0)) {
    jit_owner_l_rel(J, L);
    if (LJ_UNLIKELY(!jit_event_session_unpublish_l(L, J, handle)))
      abort();
    memset(handle, 0, sizeof(*handle));
    return 0;
  }
  abort();  /* No legal peer may steal an exact low-half token. */
}

int lj_jit_event_session_end_l(lua_State *L, jit_State *J,
			       const LJJitEventSessionHandle *handle)
{
  TGState *tg;
  global_State *g;
  LJJitOwnerWord owner_word;
  uint32_t tid;
  if (!L || !J || G(L) != J2G(J) || !(tg = jit_event_owner_tg(L)) ||
      !handle || !jit_event_session_active_handle(tg, handle))
    return 0;
  g = tg->gl;
  tid = lj_tg_tid_acq(tg);
  if (handle->owner_mode ==
      LJ_JIT_EVENT_OWNER_CONTINUATION_LIFECYCLE) {
    if (tid == 0 || jit_owner_word_acq(g) != jit_owner_pack(0, tid) ||
	jit_owner_l_acq(J) != L || !lj_jit_lifecycle_resume_l(L, J))
      return 0;
    if (LJ_UNLIKELY(!jit_event_session_unpublish_l(L, J, handle)))
      abort();
    return 1;
  }
  if (handle->owner_mode != LJ_JIT_EVENT_OWNER_DETACHED_IMMUTABLE)
    return 0;
  owner_word = jit_owner_word_acq(g);
  if (jit_owner_token(owner_word) == tid ||
      jit_owner_lifecycle(owner_word) == tid)
    return 0;
  return jit_event_session_unpublish_l(L, J, handle);
}

int lj_jit_event_session_snapshot_acquire(
  global_State *g, TGState *tg, LJJitEventSessionSnapshot *snapshot)
{
  LJJitEventSessions *sessions;
  LJJitEventSessionSlot *slot;
  GCRef *roots;
  GCfunc *callback_handler;
  uint64_t sequence, generation;
  uint32_t slot_index, readers, nroots, callback_root_count, flags;
  if (!snapshot)
    return LJ_JIT_EVENT_SNAPSHOT_RETRY;
  memset(snapshot, 0, sizeof(*snapshot));
  if (!g || !tg || !lj_gc2_smr_read_try(g))
    return LJ_JIT_EVENT_SNAPSHOT_RETRY;
  if (tg->gl != g) {
    lj_gc2_smr_read_leave(g);
    return LJ_JIT_EVENT_SNAPSHOT_RETRY;
  }
  sessions = &tg->jit_event_sessions;
  sequence = la_load64_acq(&sessions->sequence);
  if ((sequence & 1u) != 0) {
    lj_gc2_smr_read_leave(g);
    return LJ_JIT_EVENT_SNAPSHOT_RETRY;
  }
  if (la_load32_acq(&sessions->state) == LJ_JIT_EVENT_PUBLICATION_IDLE) {
    int idle = la_load64_acq(&sessions->sequence) == sequence &&
      la_load32_acq(&sessions->state) == LJ_JIT_EVENT_PUBLICATION_IDLE &&
      la_load32_acq(&sessions->active_slot) == LJ_JIT_EVENT_SESSION_SLOTS &&
      la_load64_acq(&sessions->active_generation) == 0 ?
      LJ_JIT_EVENT_SNAPSHOT_IDLE : LJ_JIT_EVENT_SNAPSHOT_RETRY;
    lj_gc2_smr_read_leave(g);
    return idle;
  }
  slot_index = la_load32_acq(&sessions->active_slot);
  generation = la_load64_acq(&sessions->active_generation);
  if (slot_index >= LJ_JIT_EVENT_SESSION_SLOTS || generation == 0 ||
      la_load64_acq(&sessions->next_generation) != generation)
    goto retry_leave;
  slot = &sessions->slot[slot_index];
  readers = la_load32_acq(&slot->readers);
  for (;;) {
    if (readers == ~(uint32_t)0)
      goto retry_leave;
    if (la_cas32(&slot->readers, &readers, readers + 1u,
		 LA_ACQ_REL, LA_ACQ))
      break;
  }
  if (la_load64_acq(&sessions->sequence) != sequence ||
      la_load32_acq(&sessions->state) != LJ_JIT_EVENT_PUBLICATION_ACTIVE ||
      la_load32_acq(&sessions->active_slot) != slot_index ||
      la_load64_acq(&sessions->active_generation) != generation ||
      la_load64_acq(&sessions->next_generation) != generation ||
      la_load32_acq(&slot->state) != LJ_JIT_EVENT_SLOT_ACTIVE ||
      la_load64_acq(&slot->generation) != generation) {
    jit_event_slot_reader_drop(tg, slot);
    goto retry_leave;
  }
  snapshot->g = g;
  snapshot->tg = tg;
  snapshot->slot = slot;
  snapshot->sequence = sequence;
  snapshot->generation = generation;
  snapshot->slot_index = slot_index;
  snapshot->event = la_load32_acq(&slot->event);
  snapshot->owner_mode = la_load32_acq(&slot->owner_mode);
  snapshot->edge_proof = la_load32_acq(&slot->edge_proof);
  snapshot->attachment_generation =
    la_load64_acq(&slot->attachment_generation);
  snapshot->attachment_state = la_load32_acq(&slot->attachment_state);
  if (!lj_vmevent_attachment_identity_valid(snapshot->attachment_state,
						    snapshot->attachment_generation)) {
    jit_event_slot_reader_drop(tg, slot);
    memset(snapshot, 0, sizeof(*snapshot));
    goto retry_leave;
  }
  if (!jit_event_slot_root_geometry(slot, &roots, &nroots, NULL)) {
    jit_event_slot_reader_drop(tg, slot);
    memset(snapshot, 0, sizeof(*snapshot));
    goto retry_leave;
  }
  callback_handler = jit_event_callback_handler_acq(roots, nroots);
  callback_root_count = la_load32_acq(&slot->callback_root_count);
  flags = la_load32_acq(&slot->flags);
  if (callback_root_count > 1u ||
      ((callback_handler != NULL) != (callback_root_count == 1u)) ||
      (((flags & LJ_JIT_EVENT_SLOT_F_CALLBACK_ROOT) != 0) !=
	(callback_root_count == 1u)) ||
      !jit_event_callback_handler_type(g, callback_handler)) {
    jit_event_slot_reader_drop(tg, slot);
    memset(snapshot, 0, sizeof(*snapshot));
    goto retry_leave;
  }
  snapshot->callback_root_count = callback_root_count;
  snapshot->callback_handler = callback_handler;
  if (la_load64_acq(&sessions->sequence) != sequence ||
      la_load64_acq(&sessions->next_generation) != generation ||
      la_load32_acq(&slot->state) != LJ_JIT_EVENT_SLOT_ACTIVE ||
      la_load32_acq(&slot->attachment_state) != snapshot->attachment_state ||
      la_load32_acq(&slot->callback_root_count) != callback_root_count ||
      jit_event_callback_handler_acq(roots, nroots) != callback_handler) {
    jit_event_slot_reader_drop(tg, slot);
    memset(snapshot, 0, sizeof(*snapshot));
    lj_gc2_smr_read_leave(g);
    return LJ_JIT_EVENT_SNAPSHOT_RETRY;
  }
  return LJ_JIT_EVENT_SNAPSHOT_ACTIVE;

retry_leave:
  lj_gc2_smr_read_leave(g);
  return LJ_JIT_EVENT_SNAPSHOT_RETRY;
}

int lj_jit_event_session_snapshot_release(
  LJJitEventSessionSnapshot *snapshot)
{
  TGState *tg;
  global_State *g;
  LJJitEventSessions *sessions;
  LJJitEventSessionSlot *slot;
  GCRef *roots = NULL;
  GCfunc *callback_handler = NULL;
  uint32_t nroots = 0, callback_root_count = 0, flags = 0;
  int stable;
  if (!snapshot || !(g = snapshot->g) || !(tg = snapshot->tg) ||
      !(slot = (LJJitEventSessionSlot *)snapshot->slot))
    return 0;
  sessions = &tg->jit_event_sessions;
  if (jit_event_slot_root_geometry(slot, &roots, &nroots, NULL)) {
    callback_handler = jit_event_callback_handler_acq(roots, nroots);
    callback_root_count = la_load32_acq(&slot->callback_root_count);
    flags = la_load32_acq(&slot->flags);
  }
  stable = roots != NULL &&
    lj_vmevent_attachment_identity_valid(snapshot->attachment_state,
					 snapshot->attachment_generation) &&
    callback_root_count <= 1u &&
    ((callback_handler != NULL) == (callback_root_count == 1u)) &&
    (((flags & LJ_JIT_EVENT_SLOT_F_CALLBACK_ROOT) != 0) ==
      (callback_root_count == 1u)) &&
    la_load64_acq(&sessions->sequence) == snapshot->sequence &&
    la_load32_acq(&sessions->state) == LJ_JIT_EVENT_PUBLICATION_ACTIVE &&
    la_load32_acq(&sessions->active_slot) == snapshot->slot_index &&
    la_load64_acq(&sessions->active_generation) == snapshot->generation &&
    la_load64_acq(&sessions->next_generation) == snapshot->generation &&
    la_load32_acq(&slot->state) == LJ_JIT_EVENT_SLOT_ACTIVE &&
    la_load64_acq(&slot->generation) == snapshot->generation &&
    la_load32_acq(&slot->event) == snapshot->event &&
    la_load32_acq(&slot->owner_mode) == snapshot->owner_mode &&
    la_load32_acq(&slot->edge_proof) == snapshot->edge_proof &&
    la_load64_acq(&slot->attachment_generation) ==
      snapshot->attachment_generation &&
    la_load32_acq(&slot->attachment_state) == snapshot->attachment_state &&
    callback_root_count == snapshot->callback_root_count &&
    callback_handler == snapshot->callback_handler;
  jit_event_slot_reader_drop(tg, slot);
  memset(snapshot, 0, sizeof(*snapshot));
  lj_gc2_smr_read_leave(g);
  return stable;
}

/* -- Universe-global JIT TRACE stream ---------------------------------- */

static LJJitTraceStream *jit_trace_stream(global_State *g)
{
  return g && g->main_tg ? &g->main_tg->jit_trace_stream : NULL;
}

static LJTGRegistryKey jit_trace_stream_owner_key_acq(
  const LJJitTraceStream *stream)
{
  LJTGRegistryKey key;
  key.slot = (LJTGRegistrySlot *)
    la_loadptr_acq((void *const *)&stream->owner_key.slot);
  key.incarnation = la_load64_acq(&stream->owner_key.incarnation);
  return key;
}

static void jit_trace_stream_owner_key_rel(LJJitTraceStream *stream,
					   const LJTGRegistryKey *key)
{
  la_storeptr_rel((void **)&stream->owner_key.slot,
		  key ? key->slot : NULL);
  la_store64_rel(&stream->owner_key.incarnation,
		 key ? key->incarnation : LJ_TGSLOT_INCARNATION_NONE);
}

static int jit_trace_stream_idle_snapshot(
  const LJJitTraceStreamSnapshot *snapshot)
{
  return snapshot->phase == LJ_JIT_STREAM_IDLE &&
    snapshot->generation == 0 && snapshot->event_ordinal == 0 &&
    snapshot->owner_key.slot == NULL &&
    snapshot->owner_key.incarnation == LJ_TGSLOT_INCARNATION_NONE &&
    snapshot->owner_tid == 0 && snapshot->owner_actor == 0 &&
    snapshot->traceno == 0 && snapshot->callback_event == 0 &&
    snapshot->callback_slot == 0 &&
    snapshot->callback_session_generation == 0 &&
    snapshot->terminal_event == 0 && snapshot->terminal_slot == 0 &&
    snapshot->terminal_session_generation == 0 &&
    snapshot->terminal_reason == 0 && snapshot->flags == 0;
}

int lj_jit_trace_stream_snapshot(global_State *g,
				 LJJitTraceStreamSnapshot *snapshot)
{
  LJJitTraceStream *stream;
  LJTGSlotSnap owner_slot;
  LJTGRegistryBodySnap owner_body;
  uint64_t sequence;
  if (!snapshot)
    return LJ_JIT_STREAM_SNAPSHOT_RETRY;
  memset(snapshot, 0, sizeof(*snapshot));
  stream = jit_trace_stream(g);
  if (!stream)
    return LJ_JIT_STREAM_SNAPSHOT_RETRY;
  sequence = la_load64_acq(&stream->sequence);
  if ((sequence & 1u) != 0)
    return LJ_JIT_STREAM_SNAPSHOT_RETRY;
  snapshot->sequence = sequence;
  snapshot->next_generation = la_load64_acq(&stream->next_generation);
  snapshot->generation = la_load64_acq(&stream->generation);
  snapshot->event_ordinal = la_load64_acq(&stream->event_ordinal);
  snapshot->owner_key = jit_trace_stream_owner_key_acq(stream);
  snapshot->owner_tid = la_load32_acq(&stream->owner_tid);
  snapshot->owner_actor = la_load32_acq(&stream->owner_actor);
  snapshot->phase = la_load32_acq(&stream->phase);
  snapshot->traceno = la_load32_acq(&stream->traceno);
  snapshot->callback_event = la_load32_acq(&stream->callback_event);
  snapshot->callback_slot = la_load32_acq(&stream->callback_slot);
  snapshot->callback_session_generation =
    la_load64_acq(&stream->callback_session_generation);
  snapshot->terminal_event = la_load32_acq(&stream->terminal_event);
  snapshot->terminal_slot = la_load32_acq(&stream->terminal_slot);
  snapshot->terminal_session_generation =
    la_load64_acq(&stream->terminal_session_generation);
  snapshot->terminal_reason = la_load32_acq(&stream->terminal_reason);
  snapshot->flags = la_load32_acq(&stream->flags);
  if (la_load64_acq(&stream->sequence) != sequence)
    goto retry;
  if (snapshot->phase == LJ_JIT_STREAM_IDLE)
    return jit_trace_stream_idle_snapshot(snapshot) ?
      LJ_JIT_STREAM_SNAPSHOT_IDLE : LJ_JIT_STREAM_SNAPSHOT_RETRY;
  /* Standalone FLUSH may be structurally pending without a handler, pending
  ** with one exact rooted callback session, or already claimed for callback
  ** execution.  Every callback identity is the same detached terminal
  ** session; no half-populated or cross-session shape is authoritative. */
  if ((snapshot->phase != LJ_JIT_STREAM_DETACHED_PENDING &&
       snapshot->phase != LJ_JIT_STREAM_DETACHED_CALLBACK) ||
      snapshot->generation == 0 || snapshot->event_ordinal != 1u ||
      snapshot->next_generation != snapshot->generation ||
      !lj_tgregistry_key_valid(&snapshot->owner_key) ||
      snapshot->owner_tid == 0 || snapshot->owner_actor == 0 ||
      snapshot->owner_actor == LJ_THR_ACTOR_RETIRED ||
      snapshot->traceno != 0 ||
      snapshot->terminal_event != LJ_JIT_EVENT_TRACE_FLUSH ||
      snapshot->terminal_slot >= LJ_JIT_EVENT_SESSION_SLOTS ||
      snapshot->terminal_session_generation == 0 ||
      snapshot->terminal_reason != 0 || snapshot->flags != 0 ||
      lj_tgregistry_key_snapshot(&snapshot->owner_key, &owner_slot) !=
	LJ_TGSLOT_OK || owner_slot.state != LJ_TGSLOT_LIVE)
    goto retry;
  if (snapshot->callback_event == 0) {
    if (snapshot->phase != LJ_JIT_STREAM_DETACHED_PENDING ||
	snapshot->callback_slot != LJ_JIT_EVENT_SESSION_SLOTS ||
	snapshot->callback_session_generation != 0)
      goto retry;
  } else if (snapshot->callback_event != LJ_JIT_EVENT_TRACE_FLUSH ||
	     snapshot->callback_slot != snapshot->terminal_slot ||
	     snapshot->callback_session_generation !=
	       snapshot->terminal_session_generation) {
    goto retry;
  }
  owner_body = lj_tgregistry_slot_body_snapshot(snapshot->owner_key.slot);
  /* The stable registry node may be inspected without a body lease, but its
  ** published TG body may be reclaimed immediately after our scalar sequence
  ** recheck. Never dereference it here. Exact owner/body field validation is
  ** performed by admission/close while their session keeps the TG rooted. */
  if (!owner_body.body ||
      owner_body.incarnation != snapshot->owner_key.incarnation)
    goto retry;
  return LJ_JIT_STREAM_SNAPSHOT_ACTIVE;
retry:
  memset(snapshot, 0, sizeof(*snapshot));
  return LJ_JIT_STREAM_SNAPSHOT_RETRY;
}

int lj_jit_trace_stream_idle(global_State *g)
{
  LJJitTraceStreamSnapshot snapshot;
  return lj_jit_trace_stream_snapshot(g, &snapshot) ==
    LJ_JIT_STREAM_SNAPSHOT_IDLE;
}

int lj_jit_trace_stream_names_tg(global_State *g, TGState *tg)
{
  LJJitTraceStreamSnapshot snapshot;
  int state;
  if (!g || !tg || tg->gl != g)
    return 1;  /* An invalid query cannot authorize lifecycle progress. */
  state = lj_jit_trace_stream_snapshot(g, &snapshot);
  if (state == LJ_JIT_STREAM_SNAPSHOT_RETRY)
    return 1;  /* Odd or corrupt publication fails closed without waiting. */
  if (state == LJ_JIT_STREAM_SNAPSHOT_IDLE)
    return 0;
  /* The immutable registry incarnation alone is lifecycle naming authority.
  ** Tid/actor are additional ABA fields for exact close, but a mismatch in
  ** either can never authorize detaching the TG named by this exact key. */
  return lj_tgregistry_key_equal(&snapshot.owner_key, &tg->registry_key);
}

static int jit_trace_stream_writer_claim(LJJitTraceStream *stream,
					 uint64_t *sequence, uint64_t reserve)
{
  uint64_t value;
  if (!stream || !sequence || reserve < 2u || (reserve & 1u) != 0)
    return 0;
  value = la_load64_acq(&stream->sequence);
  /* The first publication reserves every remaining even-to-even transition
  ** in its linear lifetime.  Refuse rather than wrap a stable sequence. */
  if ((value & 1u) != 0 || value > ~(uint64_t)0 - reserve)
    return 0;
  if (!la_cas64(&stream->sequence, &value, value + 1u,
		LA_ACQ_REL, LA_ACQ))
    return 0;
  *sequence = value;
  return 1;
}

static void jit_trace_stream_writer_release(LJJitTraceStream *stream,
					    uint64_t sequence)
{
  la_store64_rel(&stream->sequence, sequence + 2u);
}

static int jit_trace_stream_live_key(TGState *tg, LJTGRegistryKey *key)
{
  LJTGSlotSnap slotsnap;
  LJTGRegistryBodySnap bodysnap;
  if (!tg || !key)
    return 0;
  key->slot = (LJTGRegistrySlot *)
    la_loadptr_acq((void *const *)&tg->registry_key.slot);
  key->incarnation = la_load64_acq(&tg->registry_key.incarnation);
  if (!lj_tgregistry_key_valid(key) ||
      lj_tgregistry_key_snapshot(key, &slotsnap) != LJ_TGSLOT_OK ||
      slotsnap.state != LJ_TGSLOT_LIVE)
    return 0;
  bodysnap = lj_tgregistry_slot_body_snapshot(key->slot);
  return bodysnap.body == tg && bodysnap.incarnation == key->incarnation;
}

static int jit_trace_bytes_zero(const void *data, size_t size)
{
  const unsigned char *p = (const unsigned char *)data;
  size_t i;
  for (i = 0; i < size; i++)
    if (p[i] != 0)
      return 0;
  return 1;
}

static int jit_trace_flush_session_exact(
  TGState *tg, lua_State *L, const LJJitTraceStreamHandle *handle)
{
  LJJitEventSessions *sessions;
  LJJitEventSessionSlot *slot;
  GCRef *roots;
  uint32_t nroots;
  uint64_t sequence;
  if (!tg || !L || !handle || handle->terminal_session.generation == 0 ||
      handle->terminal_session.slot >= LJ_JIT_EVENT_SESSION_SLOTS ||
      handle->terminal_session.owner_mode !=
	LJ_JIT_EVENT_OWNER_DETACHED_IMMUTABLE ||
      !lj_vmevent_attachment_identity_valid(handle->attachment_state,
					     handle->attachment_generation) ||
      handle->callback_root_count > 1u ||
      ((handle->callback_handler != NULL) !=
	(handle->callback_root_count == 1u)))
    return 0;
  sessions = &tg->jit_event_sessions;
  slot = &sessions->slot[handle->terminal_session.slot];
  if (!jit_event_slot_root_geometry(slot, &roots, &nroots, NULL))
    return 0;
  sequence = la_load64_acq(&sessions->sequence);
  if ((sequence & 1u) != 0 ||
      la_load32_acq(&sessions->state) != LJ_JIT_EVENT_PUBLICATION_ACTIVE ||
      la_load32_acq(&sessions->active_slot) !=
	handle->terminal_session.slot ||
      la_load64_acq(&sessions->active_generation) !=
	handle->terminal_session.generation ||
      la_load64_acq(&sessions->next_generation) !=
	handle->terminal_session.generation ||
      la_load32_acq(&slot->state) != LJ_JIT_EVENT_SLOT_ACTIVE ||
      la_load64_acq(&slot->generation) !=
	handle->terminal_session.generation ||
      la_load32_acq(&slot->event) != LJ_JIT_EVENT_TRACE_FLUSH ||
      la_load32_acq(&slot->owner_mode) !=
	LJ_JIT_EVENT_OWNER_DETACHED_IMMUTABLE ||
      la_load32_acq(&slot->edge_proof) != LJ_JIT_EVENT_EDGE_NONE ||
      la_load64_acq(&slot->attachment_generation) !=
	handle->attachment_generation ||
      la_load32_acq(&slot->attachment_state) !=
	handle->attachment_state ||
      la_load32_acq(&slot->flags) !=
	(handle->callback_root_count != 0 ?
	 LJ_JIT_EVENT_SLOT_F_CALLBACK_ROOT : 0) ||
      la_load32_acq(&slot->control_borrow_state) != 0 ||
      la_load64_acq(&slot->control_borrow_generation) != 0 ||
      la_loadptr_acq((void *const *)&slot->saved_jit_owner_L) != NULL ||
      nroots != 0 ||
      la_load32_acq(&slot->callback_root_count) !=
	handle->callback_root_count ||
      jit_event_callback_handler_acq(roots, nroots) !=
	handle->callback_handler ||
      la_load32_acq(&slot->owner_tid) != handle->owner_tid ||
      la_load32_acq(&slot->owner_actor) != handle->owner_actor ||
      la_loadptr_acq((void *const *)&slot->owner_L) != L ||
      gcref_acq(slot->owner_root) != obj2gco(L) ||
      la_loadptr_acq((void *const *)&slot->source) != NULL ||
      la_load32_acq(&slot->source_traceno) != 0 ||
      la_load32_acq(&slot->view.size) != 0 ||
      la_load32_acq(&slot->view.format) != LJ_JIT_EVENT_VIEW_FORMAT_NONE ||
      la_load32_acq(&slot->view.flags) != 0 ||
      !jit_trace_bytes_zero(&slot->view.trace, sizeof(slot->view.trace)) ||
      !jit_trace_bytes_zero(&slot->view.ir, sizeof(slot->view.ir)) ||
      !jit_trace_bytes_zero(&slot->view.snap, sizeof(slot->view.snap)) ||
      !jit_trace_bytes_zero(&slot->view.snapmap,
			    sizeof(slot->view.snapmap)))
    return 0;
  return la_load64_acq(&sessions->sequence) == sequence;
}

static int jit_trace_flush_descriptor_exact_phase(
  const LJJitTraceStream *stream, const LJJitTraceStreamHandle *handle,
  uint32_t phase)
{
  LJTGRegistryKey key = jit_trace_stream_owner_key_acq(stream);
  uint32_t callback = handle->callback_root_count;
  return la_load64_acq(&stream->next_generation) == handle->generation &&
    la_load64_acq(&stream->generation) == handle->generation &&
    la_load64_acq(&stream->event_ordinal) == 1u &&
    lj_tgregistry_key_equal(&key, &handle->owner_key) &&
    la_load32_acq(&stream->owner_tid) == handle->owner_tid &&
    la_load32_acq(&stream->owner_actor) == handle->owner_actor &&
    la_load32_acq(&stream->phase) == phase &&
    la_load32_acq(&stream->traceno) == 0 &&
    la_load32_acq(&stream->callback_event) ==
      (callback ? LJ_JIT_EVENT_TRACE_FLUSH : 0) &&
    la_load32_acq(&stream->callback_slot) ==
      (callback ? handle->terminal_session.slot :
	LJ_JIT_EVENT_SESSION_SLOTS) &&
    la_load64_acq(&stream->callback_session_generation) ==
      (callback ? handle->terminal_session.generation : 0) &&
    la_load32_acq(&stream->terminal_event) == LJ_JIT_EVENT_TRACE_FLUSH &&
    la_load32_acq(&stream->terminal_slot) ==
      handle->terminal_session.slot &&
    la_load64_acq(&stream->terminal_session_generation) ==
      handle->terminal_session.generation &&
    la_load32_acq(&stream->terminal_reason) == 0 &&
    la_load32_acq(&stream->flags) == 0;
}

static void jit_trace_stream_clear_locked(LJJitTraceStream *stream)
{
  la_store64_rel(&stream->generation, 0);
  la_store64_rel(&stream->event_ordinal, 0);
  jit_trace_stream_owner_key_rel(stream, NULL);
  la_store32_rel(&stream->owner_tid, 0);
  la_store32_rel(&stream->owner_actor, 0);
  la_store32_rel(&stream->phase, LJ_JIT_STREAM_IDLE);
  la_store32_rel(&stream->traceno, 0);
  la_store32_rel(&stream->callback_event, 0);
  la_store32_rel(&stream->callback_slot, 0);
  la_store64_rel(&stream->callback_session_generation, 0);
  la_store32_rel(&stream->terminal_event, 0);
  la_store32_rel(&stream->terminal_slot, 0);
  la_store64_rel(&stream->terminal_session_generation, 0);
  la_store32_rel(&stream->terminal_reason, 0);
  la_store32_rel(&stream->flags, 0);
}

static int jit_trace_flush_clear_exact(
  TGState *tg, lua_State *L, const LJJitTraceStreamHandle *handle,
  uint32_t phase)
{
  LJJitTraceStream *stream = jit_trace_stream(tg ? tg->gl : NULL);
  uint64_t sequence;
  if (!stream || !jit_trace_flush_session_exact(tg, L, handle) ||
      !jit_trace_flush_descriptor_exact_phase(stream, handle, phase) ||
      !jit_trace_stream_writer_claim(stream, &sequence, 2u))
    return 0;
  if (!jit_trace_flush_session_exact(tg, L, handle) ||
      !jit_trace_flush_descriptor_exact_phase(stream, handle, phase)) {
    jit_trace_stream_writer_release(stream, sequence);
    return 0;
  }
  jit_trace_stream_clear_locked(stream);
  jit_trace_stream_writer_release(stream, sequence);
  return 1;
}

/* Publish the rooted detached session and pending universe stream while the
** exact low token remains held.  The caller either binds a callback and then
** hands off, or performs the structural handoff directly. */
static int jit_trace_flush_publish_l(lua_State *L, jit_State *J,
				     uint32_t attachment_state,
				     uint64_t attachment_generation,
				     GCfunc *callback_handler,
				     uint64_t stream_reserve,
				     LJJitTraceStreamHandle *handle)
{
  LJJitEventSessionSpec spec;
  LJJitTraceStreamSnapshot before;
  LJJitTraceStream *stream;
  TGState *tg;
  global_State *g;
  LJTGRegistryKey key;
  LJTGSlotSnap slotsnap;
  uint64_t sequence, generation;
  uint32_t tid, actor;
  if (!handle)
    return 0;
  memset(handle, 0, sizeof(*handle));
  if (!L || !J ||
      !lj_vmevent_attachment_identity_valid(attachment_state,
					     attachment_generation) ||
      stream_reserve < 4u || (stream_reserve & 1u) != 0 ||
      G(L) != J2G(J) ||
      !(tg = jit_event_owner_tg(L)) || tg != lj_jit_owner_tg_l(L, J))
    return 0;
  g = tg->gl;
  stream = jit_trace_stream(g);
  tid = lj_tg_tid_acq(tg);
  actor = lj_tg_actor_acq(tg);
  if (!stream || tid == 0 || actor == 0 || actor == LJ_THR_ACTOR_RETIRED ||
      actor != lj_thr_actor_current() || !jit_trace_stream_live_key(tg, &key) ||
      !lj_jit_event_callback_idle(tg) ||
      lj_tgregistry_key_snapshot(&key, &slotsnap) != LJ_TGSLOT_OK ||
      slotsnap.state != LJ_TGSLOT_LIVE ||
      lj_trace_state_load(J) != LJ_TRACE_IDLE ||
      jit_owner_word_acq(g) != jit_owner_pack(tid, 0) ||
      jit_owner_l_acq(J) != L ||
      lj_jit_trace_stream_snapshot(g, &before) !=
	LJ_JIT_STREAM_SNAPSHOT_IDLE ||
      before.sequence > ~(uint64_t)0 - stream_reserve ||
      before.next_generation == ~(uint64_t)0 ||
      la_load64_acq(&tg->jit_event_sessions.sequence) > ~(uint64_t)4)
    return 0;

  memset(&spec, 0, sizeof(spec));
  spec.event = LJ_JIT_EVENT_TRACE_FLUSH;
  spec.owner_mode = LJ_JIT_EVENT_OWNER_DETACHED_IMMUTABLE;
  spec.edge_proof = LJ_JIT_EVENT_EDGE_NONE;
  spec.attachment_generation = attachment_generation;
  spec.attachment_state = attachment_state;
  spec.callback_root_count = callback_handler ? 1u : 0u;
  spec.callback_handler = callback_handler;
  if (!jit_event_session_publish_l(L, J, &spec, &handle->terminal_session))
    return 0;

  /* No allocator, GC action, handler lookup or Lua execution is permitted
  ** between this odd claim and its paired even release. */
  if (!jit_trace_stream_writer_claim(stream, &sequence, stream_reserve))
    goto rollback_session;
  if (la_load32_acq(&stream->phase) != LJ_JIT_STREAM_IDLE ||
      la_load64_acq(&stream->generation) != 0 ||
      la_load64_acq(&stream->next_generation) != before.next_generation ||
      jit_owner_word_acq(g) != jit_owner_pack(tid, 0) ||
      jit_owner_l_acq(J) != L || lj_tg_tid_acq(tg) != tid ||
      lj_tg_actor_acq(tg) != actor || actor != lj_thr_actor_current() ||
      !lj_tgregistry_key_equal(&key, &tg->registry_key)) {
    jit_trace_stream_writer_release(stream, sequence);
    goto rollback_session;
  }
  handle->generation = generation = before.next_generation + 1u;
  handle->attachment_generation = attachment_generation;
  handle->owner_key = key;
  handle->owner_tid = tid;
  handle->owner_actor = actor;
  handle->attachment_state = attachment_state;
  handle->callback_root_count = callback_handler ? 1u : 0u;
  handle->callback_handler = callback_handler;
  if (!jit_trace_flush_session_exact(tg, L, handle)) {
    jit_trace_stream_writer_release(stream, sequence);
    goto rollback_handle;
  }
  la_store64_rel(&stream->next_generation, generation);
  la_store64_rel(&stream->generation, generation);
  la_store64_rel(&stream->event_ordinal, 1u);
  jit_trace_stream_owner_key_rel(stream, &key);
  la_store32_rel(&stream->owner_tid, tid);
  la_store32_rel(&stream->owner_actor, actor);
  la_store32_rel(&stream->phase, LJ_JIT_STREAM_DETACHED_PENDING);
  la_store32_rel(&stream->traceno, 0);
  la_store32_rel(&stream->callback_event,
		 callback_handler ? LJ_JIT_EVENT_TRACE_FLUSH : 0);
  la_store32_rel(&stream->callback_slot,
		 callback_handler ? handle->terminal_session.slot :
		 LJ_JIT_EVENT_SESSION_SLOTS);
  la_store64_rel(&stream->callback_session_generation,
		 callback_handler ? handle->terminal_session.generation : 0);
  la_store32_rel(&stream->terminal_event, LJ_JIT_EVENT_TRACE_FLUSH);
  la_store32_rel(&stream->terminal_slot, handle->terminal_session.slot);
  la_store64_rel(&stream->terminal_session_generation,
		handle->terminal_session.generation);
  la_store32_rel(&stream->terminal_reason, 0);
  la_store32_rel(&stream->flags, 0);
  jit_trace_stream_writer_release(stream, sequence);
  return 1;

rollback_handle:
rollback_session:
  if (LJ_UNLIKELY(!jit_event_session_unpublish_l(
	L, J, &handle->terminal_session)))
    abort();
  memset(handle, 0, sizeof(*handle));
  return 0;
}

static int jit_trace_flush_handoff_l(lua_State *L, jit_State *J,
				     const LJJitTraceStreamHandle *handle)
{
  global_State *g = G(L);
  uint32_t tid = handle->owner_tid;
  if (trace_test_take_event_handoff_failure())
    return 0;
  jit_owner_l_rel(J, NULL);
  if (jit_token_release_exact(g, tid))
    return 1;
  if (jit_owner_word_acq(g) != jit_owner_pack(tid, 0))
    abort();  /* No legal peer can steal this exact low-half token. */
  jit_owner_l_rel(J, L);
  return 0;
}

static int jit_trace_flush_callback_owner_exact(
  TGState *tg, lua_State *L, const LJJitTraceStreamHandle *stream_handle,
  const LJJitEventCallbackHandle *callback_handle)
{
  LJJitEventCallbackSnapshot snapshot;
  return callback_handle &&
    lj_jit_event_callback_snapshot(tg, &snapshot) ==
      LJ_JIT_EVENT_CALLBACK_SNAPSHOT_ACTIVE &&
    snapshot.tg == tg && snapshot.owner_L == L &&
    snapshot.generation == callback_handle->generation &&
    snapshot.next_generation == callback_handle->generation &&
    snapshot.stream_generation == stream_handle->generation &&
    snapshot.stream_generation == callback_handle->stream_generation &&
    snapshot.session_generation ==
      stream_handle->terminal_session.generation &&
    snapshot.session_generation == callback_handle->session_generation &&
    snapshot.state == LJ_JIT_EVENT_CALLBACK_CALLING &&
    snapshot.owner_actor == stream_handle->owner_actor &&
    snapshot.owner_actor == callback_handle->owner_actor &&
    snapshot.event == LJ_JIT_EVENT_TRACE_FLUSH &&
    snapshot.event == callback_handle->event &&
    snapshot.session_slot == stream_handle->terminal_session.slot &&
    snapshot.session_slot == callback_handle->session_slot;
}

static int jit_trace_flush_callback_phase_l(
  TGState *tg, lua_State *L, const LJJitTraceStreamHandle *stream_handle,
  const LJJitEventCallbackHandle *callback_handle)
{
  LJJitTraceStream *stream = jit_trace_stream(tg ? tg->gl : NULL);
  uint64_t sequence;
  if (!stream || stream_handle->callback_root_count != 1u ||
      !jit_trace_flush_session_exact(tg, L, stream_handle) ||
      !jit_trace_flush_descriptor_exact_phase(
	stream, stream_handle, LJ_JIT_STREAM_DETACHED_PENDING) ||
      !jit_trace_flush_callback_owner_exact(
	tg, L, stream_handle, callback_handle) ||
      !jit_trace_stream_writer_claim(stream, &sequence, 4u))
    return 0;
  if (!jit_trace_flush_session_exact(tg, L, stream_handle) ||
      !jit_trace_flush_descriptor_exact_phase(
	stream, stream_handle, LJ_JIT_STREAM_DETACHED_PENDING) ||
      !jit_trace_flush_callback_owner_exact(
	tg, L, stream_handle, callback_handle)) {
    jit_trace_stream_writer_release(stream, sequence);
    return 0;
  }
  la_store32_rel(&stream->phase, LJ_JIT_STREAM_DETACHED_CALLBACK);
  jit_trace_stream_writer_release(stream, sequence);
  return 1;
}

static void jit_trace_flush_rollback_l(
  lua_State *L, jit_State *J, TGState *tg,
  LJJitTraceStreamHandle *stream_handle,
  LJJitEventCallbackHandle *callback_handle, uint32_t phase)
{
  if (callback_handle && callback_handle->generation != 0) {
    if (LJ_UNLIKELY(!lj_jit_event_callback_unwind_l(
	    L, callback_handle) ||
	  !lj_jit_event_callback_release_l(L, callback_handle)))
      abort();
  }
  if (LJ_UNLIKELY(!jit_trace_flush_clear_exact(
	  tg, L, stream_handle, phase) ||
	!jit_event_session_unpublish_l(
	  L, J, &stream_handle->terminal_session)))
    abort();
  memset(stream_handle, 0, sizeof(*stream_handle));
  if (callback_handle)
    memset(callback_handle, 0, sizeof(*callback_handle));
}

int lj_jit_trace_flush_admit_l(lua_State *L, jit_State *J,
			       uint64_t attachment_generation,
			       LJJitTraceStreamHandle *handle)
{
  TGState *tg;
  if (!handle)
    return 0;
  memset(handle, 0, sizeof(*handle));
  if (!L || !J || attachment_generation == 0 || G(L) != J2G(J) ||
      !(tg = jit_event_owner_tg(L)) ||
      !jit_trace_flush_publish_l(
	L, J, LJ_VMEVENT_ATTACHMENT_PUBLISHED, attachment_generation,
	NULL, 4u, handle))
    return 0;
  if (jit_trace_flush_handoff_l(L, J, handle))
    return 1;
  jit_trace_flush_rollback_l(
    L, J, tg, handle, NULL, LJ_JIT_STREAM_DETACHED_PENDING);
  return 0;
}

int lj_jit_trace_flush_callback_admit_l(
  lua_State *L, jit_State *J, uint32_t attachment_state,
  uint64_t attachment_generation, GCfunc *callback_handler,
  LJJitTraceStreamHandle *stream_handle,
  LJJitEventCallbackHandle *callback_handle)
{
  LJJitEventSessionSnapshot session;
  TGState *tg;
  int snapshot_state;
  if (!stream_handle || !callback_handle)
    return 0;
  memset(stream_handle, 0, sizeof(*stream_handle));
  memset(callback_handle, 0, sizeof(*callback_handle));
  if (!L || !J || !callback_handler ||
      (attachment_state != LJ_VMEVENT_ATTACHMENT_INITIAL &&
	attachment_state != LJ_VMEVENT_ATTACHMENT_PUBLISHED) ||
      !lj_vmevent_attachment_identity_valid(attachment_state,
					     attachment_generation) ||
      G(L) != J2G(J) || !(tg = jit_event_owner_tg(L)) ||
      !jit_trace_flush_publish_l(
	L, J, attachment_state, attachment_generation, callback_handler,
	6u, stream_handle))
    return 0;

  memset(&session, 0, sizeof(session));
  snapshot_state = lj_jit_event_session_snapshot_acquire(
    G(L), tg, &session);
  if (snapshot_state != LJ_JIT_EVENT_SNAPSHOT_ACTIVE ||
      session.generation != stream_handle->terminal_session.generation ||
      session.slot_index != stream_handle->terminal_session.slot ||
      session.event != LJ_JIT_EVENT_TRACE_FLUSH ||
      session.owner_mode != LJ_JIT_EVENT_OWNER_DETACHED_IMMUTABLE ||
      session.edge_proof != LJ_JIT_EVENT_EDGE_NONE ||
      session.attachment_state != attachment_state ||
      session.attachment_generation != attachment_generation ||
      session.callback_root_count != 1u ||
      session.callback_handler != callback_handler) {
    if (snapshot_state == LJ_JIT_EVENT_SNAPSHOT_ACTIVE &&
	LJ_UNLIKELY(!lj_jit_event_session_snapshot_release(&session)))
      abort();
    jit_trace_flush_rollback_l(
      L, J, tg, stream_handle, NULL, LJ_JIT_STREAM_DETACHED_PENDING);
    return 0;
  }
  if (!lj_jit_event_callback_claim_l(
	L, stream_handle->generation, &session, callback_handle)) {
    if (LJ_UNLIKELY(!lj_jit_event_session_snapshot_release(&session)))
      abort();
    jit_trace_flush_rollback_l(
      L, J, tg, stream_handle, NULL, LJ_JIT_STREAM_DETACHED_PENDING);
    return 0;
  }
  /* Claim makes the session immutable-close exclusion durable.  Never carry
  ** its temporary GC2 reader across token release or arbitrary Lua. */
  if (LJ_UNLIKELY(!lj_jit_event_session_snapshot_release(&session))) {
    jit_trace_flush_rollback_l(
      L, J, tg, stream_handle, callback_handle,
      LJ_JIT_STREAM_DETACHED_PENDING);
    return 0;
  }
  if (!jit_trace_flush_callback_phase_l(
	tg, L, stream_handle, callback_handle)) {
    jit_trace_flush_rollback_l(
      L, J, tg, stream_handle, callback_handle,
      LJ_JIT_STREAM_DETACHED_PENDING);
    return 0;
  }
  if (jit_trace_flush_handoff_l(L, J, stream_handle))
    return 1;
  jit_trace_flush_rollback_l(
    L, J, tg, stream_handle, callback_handle,
    LJ_JIT_STREAM_DETACHED_CALLBACK);
  return 0;
}

int lj_jit_trace_flush_close_l(lua_State *L, jit_State *J,
			       const LJJitTraceStreamHandle *handle)
{
  LJJitTraceStreamSnapshot snapshot;
  TGState *tg;
  global_State *g;
  LJJitOwnerWord owner_word;
  uint32_t phase;
  if (!L || !J || !handle || handle->generation == 0 ||
      !lj_vmevent_attachment_identity_valid(handle->attachment_state,
					     handle->attachment_generation) ||
      handle->callback_root_count > 1u ||
      ((handle->callback_handler != NULL) !=
	(handle->callback_root_count == 1u)) || G(L) != J2G(J) ||
      !(tg = jit_event_owner_tg(L)) || tg != lj_jit_owner_tg_l(L, J))
    return 0;
  g = tg->gl;
  phase = handle->callback_root_count != 0 ?
    LJ_JIT_STREAM_DETACHED_CALLBACK : LJ_JIT_STREAM_DETACHED_PENDING;
  if (!lj_tgregistry_key_equal(&handle->owner_key, &tg->registry_key) ||
      handle->owner_tid != lj_tg_tid_acq(tg) ||
      handle->owner_actor != lj_tg_actor_acq(tg) ||
      handle->owner_actor != lj_thr_actor_current() ||
      !lj_jit_event_callback_idle(tg) ||
      lj_jit_trace_stream_snapshot(g, &snapshot) !=
	LJ_JIT_STREAM_SNAPSHOT_ACTIVE ||
      snapshot.generation != handle->generation ||
      !jit_trace_flush_descriptor_exact_phase(
	jit_trace_stream(g), handle, phase) ||
      !jit_trace_flush_session_exact(tg, L, handle))
    return 0;
  owner_word = jit_owner_word_acq(g);
  if (jit_owner_token(owner_word) == handle->owner_tid ||
      jit_owner_lifecycle(owner_word) == handle->owner_tid)
    return 0;

  /* Storage-level detached safety permits a peer recorder. The global grammar
  ** becomes IDLE first; then the old immutable session is closed exactly and
  ** cannot invalidate that peer's owner word. */
  if (!jit_trace_flush_clear_exact(tg, L, handle, phase))
    return 0;
  if (LJ_UNLIKELY(!lj_jit_event_session_end_l(
	L, J, &handle->terminal_session)))
    abort();
  return 1;
}

int lj_jit_token_acquire_wait(jit_State *J)
{
  global_State *g = J2G(J);
  TGState *tg = J2TG(J);
  lua_State *L = tg ? lj_tg_load_cur_L(tg) : NULL;
  int had_stopreq = lj_safepoint_had_stopreq(L);
  if (lj_jit_token_held(J))
    return 0;
  for (;;) {
    LJJitOwnerWord owner;
    uint32_t actions = 0;
    if (lj_jit_token_try(J))
      return 1;
    /* An explicit flush or first shared admission must retire existing
    ** code before returning. A recorder and its callback reservation
    ** share the same compiler workspace. Wait for final release of that
    ** pair, including across callback handoff. Hot recording only tries. */
    lj_trace_state_abort(J);
    owner = jit_owner_word_acq(g);
    if (owner)
      actions = lj_thr_wait_owner(L, &g->jit_owner_word, owner,
                                  &g->jit_owner_wait_seq, LJ_THR_WAIT_NS);
    lj_safepoint_checkstop_fresh(L, actions, had_stopreq);
  }
}

void lj_trace_abort(global_State *g)
{
  jit_State *J = G2J(g);
  if (trace_sync_mcode_retry_owner == J) {
    trace_sync_mcode_retry_owner = NULL;
    return;
  }
  lj_trace_state_abort(J);
}

/* Synchronous abort with error message. */
void lj_trace_err(jit_State *J, TraceError e)
{
  setnilV(&J->errinfo);  /* No error info. */
  setintV(J->L->top++, (int32_t)e);
  if (e == LJ_TRERR_MCODELM) {
    lj_assertJ(trace_sync_mcode_retry_owner == NULL,
	       "nested synchronous mcode retry");
    trace_sync_mcode_retry_owner = J;
  }
  lj_err_throw(J->L, LUA_ERRRUN);
}

/* Synchronous abort with error message and error info. */
void lj_trace_err_info(jit_State *J, TraceError e)
{
  setintV(J->L->top++, (int32_t)e);
  lj_err_throw(J->L, LUA_ERRRUN);
}

/* -- Trace management ---------------------------------------------------- */

/* The current trace is first assembled in J->cur. The variable length
** arrays point to shared, growable buffers (J->irbuf etc.). When trace
** recording ends successfully, the current trace and its data structures
** are copied to a new (compact) GCtrace object.
*/

static TraceVec *tracevec_new(lua_State *L, MSize sizetrace)
{
  TraceVec *tv = (TraceVec *)lj_mem_new(L, tracevec_size(sizetrace));
  tv->sizetrace = sizetrace;
  tv->retire_epoch = 0;
  tracevec_retired_next_rel(tv, NULL);
  memset(tv->slot, 0, sizetrace*sizeof(GCRef));
  return tv;
}

static void tracevec_free(global_State *g, TraceVec *tv)
{
  lj_mem_free(g, tv, tracevec_size(tv->sizetrace));
}

static void tracevec_publish(jit_State *J, TraceVec *tv)
{
  trace_sizetrace_rel(J, tv->sizetrace);
  tracevec_rel(J, tv);
}

static void tracevec_retired_push(jit_State *J, TraceVec *tv)
{
  TraceVec *head = tracevec_retired_head_acq(J);
  do {
    tracevec_retired_next_rel(tv, head);
  } while (!tracevec_retired_head_cas(J, &head, tv));
  /* 08 section 8.3 RCU retire. */
}

static void tracevec_preserve_retired(global_State *g, TraceVec *tv)
{
  /* The recorder token owns tv before the push and excludes its list reclaimer
  ** afterwards. The two publication-side marks are tactical root-certificate
  ** barriers, not the body-lifetime authority for this exact vector. */
  if (tv)
    (void)lj_gc2_markmem_registered_publish_try(g, tv);
}

static void tracevec_retire(jit_State *J, TraceVec *tv)
{
  if (tv) {
    global_State *g = J2G(J);
    la_store64_rel(&tv->retire_epoch, lj_gc2_retire_epoch(J2G(J)));
    /*
    ** Retired trace vectors are raw arena records, not ordinary Lua roots.
    ** Preserve both sides of publication: the first mark protects against an
    ** in-progress sweep, the second covers a GC2 root scan that starts between
    ** the mark and the CAS push. A later idle cycle clears stale marks before
    ** it starts tracing.
    */
    tracevec_preserve_retired(g, tv);
    tracevec_retired_push(J, tv);
    tracevec_preserve_retired(g, tv);
  }
}

static void trace_exittab_free(global_State *g, GCtrace *T, SnapNo nsnap);
static void trace_preservebody(global_State *g, GCtrace *T);

static LJArenaAllocD *trace_arena_allocd_for_tg(global_State *g, TGState *tg)
{
  if (tg && lj_tg_flags_test_acq(tg, TGF_ARENA_INTERNAL))
    return &tg->allocd;
  return (LJArenaAllocD *)g->allocd;
}

static LJArenaAllocD *trace_arena_allocd_for_ptr(global_State *g, const void *p)
{
  if (p) {
    uint32_t owner_tid = lj_arena_owner_acq(lj_arena_of(p));
    TGState *tg = lj_tg_find_owner(g, owner_tid);
    if (tg)
      return trace_arena_allocd_for_tg(g, tg);
  }
  return (LJArenaAllocD *)g->allocd;
}

static int trace_body_fits_alloc(global_State *g, GCtrace *T, GCSize size)
{
  GCArena *a;
  uint32_t cell, maxcells;
  if (g->allocf != lj_arena_allocf)
    return 1;
  if (!T || size > LJ_MAX_MEM32)
    return 0;
  a = lj_arena_of(T);
  if (lj_arena_ishuge(a)) {
    LJArenaAllocD *ad = trace_arena_allocd_for_ptr(g, T);
    LJHugeInfo hi;
    return ad && ad->huge &&
	   lj_arena_hugetab_lookup(ad->huge, T, &hi) == 1 &&
	   hi.size == size;
  }
  cell = lj_arena_cellof(T);
  if (cell < LJ_AFIRST_CELL || cell >= LJ_ARENA_CELLS)
    return 0;
  maxcells = LJ_ARENA_CELLS - cell;
  return lj_arena_ncells(size) <= maxcells;
}

static int trace_size_checked(global_State *g, GCtrace *T, GCSize *sizep,
			      SnapNo *nsnapp)
{
  IRRef nins, nk;
  SnapNo nsnap;
  MSize nsnapmap;
  GCSize size = (GCSize)((sizeof(GCtrace)+7)&~7);
  GCSize nref;
  const MSize snapmap_per_snap =
    (MSize)LJ_MAX_JSLOTS + (MSize)LJ_STACK_EXTRA + 32u;
  if (!T || !checkptrGC(T) || T->gct != (uint32_t)~LJ_TTRACE)
    return 0;
  nins = trace_nins_acq(T);
  nk = trace_nk_acq(T);
  nsnap = trace_nsnap_acq(T);
  nsnapmap = trace_nsnapmap_acq(T);
  /*
  ** A trace body's allocation size is reconstructed from its geometry at free
  ** time. Retired traces are still visible to stale exits and bytecode readers
  ** until their SMR epoch expires, so close/reclaim can observe a stale body if a
  ** duplicate retire entry slipped through. Validate the format invariants before
  ** using the header as an allocator contract.
  */
  if (nins < REF_BASE || nins > 0xffffu || nk > REF_BIAS || nk > nins)
    return 0;
  if ((nsnap == 0 && nsnapmap != 0) ||
      (nsnap != 0 && nsnapmap > (MSize)nsnap * snapmap_per_snap))
    return 0;
  nref = (GCSize)(nins - nk);
  if (nref > ((GCSize)LJ_MAX_MEM32 - size) / (GCSize)sizeof(IRIns))
    return 0;
  size += nref * (GCSize)sizeof(IRIns);
  if ((GCSize)nsnap > ((GCSize)LJ_MAX_MEM32 - size) /
			(GCSize)sizeof(SnapShot))
    return 0;
  size += (GCSize)nsnap * (GCSize)sizeof(SnapShot);
  if ((GCSize)nsnapmap > ((GCSize)LJ_MAX_MEM32 - size) /
			   (GCSize)sizeof(SnapEntry))
    return 0;
  size += (GCSize)nsnapmap * (GCSize)sizeof(SnapEntry);
#if LJ_TARGET_ARM64
  {
    MSize nentrybc = la_load32_acq(&T->arm64_nentrybc);
    if (nentrybc > UINT8_MAX ||
        nentrybc > ((GCSize)LJ_MAX_MEM32-size)/(GCSize)sizeof(BCIns))
      return 0;
    size += (GCSize)nentrybc * (GCSize)sizeof(BCIns);
  }
#endif
  if (!trace_body_fits_alloc(g, T, size))
    return 0;
  *sizep = size;
  *nsnapp = nsnap;
  return 1;
}

static int trace_body_refs_valid(global_State *g, GCtrace *T, SnapNo *nsnapp)
{
  GCSize size;
  SnapNo nsnap;
  IRRef nins, nk;
  MSize nsnapmap;
  char *p;
  IRIns *irbase;
  SnapShot *snap;
  SnapEntry *snapmap;
  if (LJ_UNLIKELY(!trace_size_checked(g, T, &size, &nsnap)))
    return 0;
  nins = trace_nins_acq(T);
  nk = trace_nk_acq(T);
  nsnapmap = trace_nsnapmap_acq(T);
  p = (char *)T + ((sizeof(GCtrace)+7)&~7);
  irbase = trace_ir_acq(T);
  /*
  ** Published trace bodies are compact: IR, snapshots and snapmap live inside
  ** the same allocation immediately after GCtrace. Retired bodies can be seen
  ** through stale list entries until SMR completes, so do not trust derived
  ** payload pointers unless they still match the compact layout.
  */
  if (!irbase || &irbase[nk] != (IRIns *)p)
    return 0;
  p += (MSize)(nins - nk) * sizeof(IRIns);
  snap = trace_snap_acq(T);
  if (snap != (SnapShot *)p)
    return 0;
  p += (MSize)nsnap * sizeof(SnapShot);
  snapmap = trace_snapmap_acq(T);
  if (snapmap != (SnapEntry *)p)
    return 0;
  p += nsnapmap * sizeof(SnapEntry);
#if LJ_TARGET_ARM64
  p += la_load32_acq(&T->arm64_nentrybc) * sizeof(BCIns);
#endif
  if (p != (char *)T + size)
    return 0;
  if (nsnapp)
    *nsnapp = nsnap;
  return 1;
}

/* Validate only the immutable fields which distinguish an assembler scratch
** allocation from a semantic trace body. Retire-list consumers use this before
** exact destruction; they must never infer snapshot, prototype, exit-table or
** native-code ownership from a scratch body's reserved compact storage. */
static int trace_unpublished_scratch_valid(GCtrace *T)
{
  uint8_t flags;
  if (!T || !trace_retired_unpublished_acq(T))
    return 0;
  flags = la_load8_acq(&T->unused1);
  if (flags != TRACE_RETIRED_UNPUBLISHED ||
      trace_traceno_acq(T) != 0 || trace_link_acq(T) != 0 ||
      trace_root_acq(T) != 0 || trace_nextroot_acq(T) != 0 ||
      trace_nextside_acq(T) != 0 || trace_startptgco_acq(T) != NULL ||
      trace_startpc_acq(T) != NULL || trace_snap_acq(T) != NULL ||
      trace_snapmap_acq(T) != NULL || trace_szmcode_acq(T) != 0 ||
      trace_mcode_acq(T) != NULL || trace_exittab_acq(T) != NULL ||
      trace_exitstub_acq(T) != NULL || trace_native_pins_acq(T) != 0 ||
      !trace_native_pin_closed_acq(T) ||
      la_load64_acq(&T->retire_epoch) == 0)
    return 0;
#ifdef LUAJIT_USE_GDBJIT
  if (trace_gdbjit_entry_acq(T) != NULL)
    return 0;
#endif
  return 1;
}

/*
** Insert an embedded trace body while owning the sole recorder token. GC uses
** the same one-shot, nonwaiting token protocol as the recorder, so reclaimer
** detach/free and list insertion are serialized and no containment scan or
** same-node help protocol can create a duplicate/cycle.
*/
static void trace_retired_publish_token(jit_State *J, GCtrace *T)
{
  uintptr_t link = trace_retired_link_acq(T);
  lj_assertJ(lj_jit_token_held(J),
	     "trace retire-list insertion without recorder token");
  if (link & TRACE_RETIRED_LINK_LISTED)
    return;
  lj_assertJ(link == TRACE_RETIRED_LINK_UNLINKED,
	     "trace retire-list node has incomplete link state");
  for (;;) {
    GCtrace *head = trace_retired_head_acq(J);
    trace_retired_link_rel(T, (uintptr_t)head | TRACE_RETIRED_LINK_LISTED);
    if (trace_retired_head_cas(J, &head, T))
      break;
    /* Only a token protocol violation can change this head. Rebuild the
    ** unpublished descriptor defensively in release builds and retry.
    */
    lj_assertJ(0, "concurrent trace retire-list writer");
  }
}

static LJ_AINLINE uint64_t trace_retire_stamp(uint64_t epoch)
{
  /* Reserve zero for a live trace. Saturation is conservative at epoch wrap. */
  return epoch >= UINT64_MAX-1u ? UINT64_MAX : epoch + 1u;
}

static LJ_AINLINE uint64_t trace_retire_epoch_decode(uint64_t stamp)
{
  return stamp == UINT64_MAX ? UINT64_MAX : stamp - 1u;
}

static int trace_retired_payload_grace_active(global_State *g, GCtrace *T)
{
  uint64_t completed_epoch, retire_epoch;
  if (!g || !T)
    return 0;
  retire_epoch = la_load64_acq(&T->retire_epoch);
  if (retire_epoch == 0)
    return 0;
  retire_epoch = trace_retire_epoch_decode(retire_epoch);
  completed_epoch = lj_gc2_retire_epoch(g);
  return completed_epoch < retire_epoch ||
	 completed_epoch - retire_epoch < LJ_FLUSH_EPOCHS;
}

static int trace_retired_needs_payload_preserve(global_State *g, GCtrace *T)
{
  if (trace_retired_unpublished_acq(T))
    return 0;
  /*
  ** A public slot reservation remains an exit-restore name through its SMR grace
  ** generations. The raw body alone is not enough: snapshot restore and stale
  ** exits may still need the compact IR/snapshot/KGC payload while the slot names
  ** this retired body. Non-public retired bodies only need that payload during
  ** the same grace window.
  */
  if (trace_traceno_acq(T) != 0 || trace_nextroot_acq(T) != 0)
    return 1;
  return trace_retired_payload_grace_active(g, T);
}

static int trace_preservebody_raw_(global_State *g, GCtrace *T,
				   int reclaim_held)
{
  if (reclaim_held) {
    if (lj_gc2_markmem_reclaim_held_status(g, T) < 0)
      return 0;
  } else {
    (void)lj_gc2_markmem(g, T);
  }
  /* An unpublished assembler copy has only an immutable compact IR payload.
  ** It never owns snapshot, exit-table or native-code fields, and its KGC
  ** operands cease to be semantic roots when the failed recording is aborted.
  ** Retain the exact allocation without decoding it as a published trace. */
  if (trace_retired_unpublished_acq(T) ||
      LJ_UNLIKELY(!trace_body_refs_valid(g, T, NULL)))
    return 1;  /* The exact body is preserved; malformed children stay opaque. */
  {
    MCode **exittab = trace_exittab_acq(T);
    if (exittab && !trace_exittab_ismcode(T)) {
	if (reclaim_held) {
	  if (lj_gc2_markmem_reclaim_held_status(g, exittab) < 0)
	    return 0;
	} else {
	(void)lj_gc2_markmem(g, exittab);
	}
    }
  }
  return 1;
}

static void trace_preservebody_raw(global_State *g, GCtrace *T)
{
  (void)trace_preservebody_raw_(g, T, 0);
}

/* Tactical publication for a recorder-owned assembler scratch allocation.
** The construction owner retains T until its retire-list CAS, and list
** membership owns it afterwards. A failed one-shot admission requests a root
** retry without reading T; no semantic child graph exists for this body kind. */
static int trace_preserve_unpublished_publish(global_State *g, GCtrace *T)
{
  if (!g || !T)
    return 0;
  return lj_gc2_markmem_registered_publish_try(g, T);
}

static void trace_preserve_retired_body(global_State *g, GCtrace *T)
{
  if (trace_retired_unpublished_acq(T))
    trace_preservebody_raw(g, T);
  else if (trace_retired_needs_payload_preserve(g, T))
    trace_preservebody(g, T);
  else
    trace_preservebody_raw(g, T);
}

static void trace_preserve_retired_publish(global_State *g, GCtrace *T)
{
  trace_preserve_retired_body(g, T);
}

static void trace_retired_push_preserved(jit_State *J, GCtrace *T)
{
  global_State *g = J2G(J);
  /*
  ** Retired trace bodies can be named by stale patched bytecode, exit restore,
  ** or mcode until their SMR epoch completes. Preserve before and after list
  ** publication for the same race covered by tracevec_retire(): active sweep
  ** may already be running, or a root scan may begin between the local mark and
  ** the CAS push.
  */
  lj_assertJ(lj_jit_token_held(J),
	     "retired trace preservation without recorder token");
  trace_preserve_retired_publish(g, T);
  trace_retired_publish_token(J, T);
  trace_preserve_retired_body(g, T);
}

/* Requeue from inside the exclusive SMR writer. Entering an ordinary reader
** here would wait for this same writer to finish and deadlock the safepoint
** leader. The writer gate and recorder token already protect every detached
** trace/list body consumed by this path. */
static void trace_retired_push_preserved_reclaim(jit_State *J, GCtrace *T)
{
  global_State *g = J2G(J);
  lj_assertJ(lj_gc2_jit_reclaim_context_acq(g) && lj_jit_token_held(J),
	     "retired trace requeue without exclusive reclaim ownership");
  /* Requeue does not create or extend a semantic edge: retirement publication
  ** or this cycle's retired-root scan already preserved every proto/KGC child.
  ** The exclusive SMR writer excludes a concurrent retired-root scan while the
  ** node is detached. Retain the raw body on both sides of republishing so an
  ** arena owner cannot consume the detached allocation, but do not repeat an
  ** unchanged snapshot-PC ownership-spine traversal for every 64-cell sweep
  ** slice. The next cycle's root scan will close the graph again before sweep. */
  if (LJ_UNLIKELY(!trace_preservebody_raw_(g, T, 1))) {
    /* A detached-list ticket authorizes the current body access, but arena
    ** quarantine only observes its durable mark (and the exittab needs its own
    ** mark). Never publish a list node whose physical allocations were not
    ** preserved: that would defer a deterministic UAF into a later epoch. */
    lj_assertJ(0, "retired trace requeue without durable allocation marks");
    abort();
  }
  trace_retired_publish_token(J, T);
  if (LJ_UNLIKELY(!trace_preservebody_raw_(g, T, 1))) {
    lj_assertJ(0, "retired trace publication lost allocation marks");
    abort();
  }
}

/*
** The retirement LP is the encoded epoch claim while holding the sole recorder
** token. The same owner then closes native-pin admission in the count word and
** publishes the intrusive retire node before releasing ownership; slot or
** semantic unlink can only follow both publications. Thus a native pin either
** increments before CLOSED and is retained by slot disposition, or observes
** CLOSED and fails. GC never waits for the token and simply retries its bounded
** root/quarantine item after requesting an asynchronous recorder abort.
*/
static void trace_native_pin_close(GCtrace *T)
{
  uint32_t word = trace_native_pinword_acq(T);
  while ((word & TRACE_NATIVE_PIN_CLOSED) == 0) {
    if (la_cas32(&T->native_pins, &word, word | TRACE_NATIVE_PIN_CLOSED,
		 LA_ACQ_REL, LA_ACQ))
      return;
  }
}

static void trace_retire_close(GCtrace *T, uint64_t epoch)
{
  uint64_t expect = 0;
  uint64_t stamp = trace_retire_stamp(epoch);
#if defined(LJ_TRACE_TEST_HELPERS) || defined(LJ_GC2_TEST_HELPERS)
  (void)la_add32_acqrel(&trace_test_retire_publish_calls, 1);
#endif
  (void)la_cas64(&T->retire_epoch, &expect, stamp, LA_ACQ_REL, LA_ACQ);
  trace_native_pin_close(T);
  /* Root readers load the pending flag before rechecking the epoch. */
  (void)la_and8_acqrel(&T->unused1, (uint8_t)~TRACE_RETIRE_PENDING);
}

static void trace_retire_claim_at_epoch(global_State *g, GCtrace *T,
                                       uint64_t epoch, int unpublished)
{
  /* Preserve in GC2 before the unique entry gate; a root-prune caller can then
  ** unlink only after this helper returns without opening an unpreserved gap.
  ** Only the recorder's exact unpublished construction may use the tactical
  ** raw marker. It is an explicitly nonsemantic retire-list kind. */
  if (unpublished) {
    lj_assertG(trace_traceno_acq(T) == 0 && trace_nextroot_acq(T) == 0 &&
	       la_load64_acq(&T->retire_epoch) == 0 &&
	       !trace_retired_link_listed_acq(T),
	       "invalid unpublished trace pre-claim publication");
    trace_retired_unpublished_set_rel(T);
    (void)trace_preserve_unpublished_publish(g, T);
  } else {
    lj_assertG(!trace_retired_unpublished_acq(T),
	       "published trace carries unpublished retire kind");
    trace_preserve_retired_publish(g, T);
  }
  trace_retire_close(T, epoch);
}

static int trace_retire_discoverable_acq(jit_State *J, GCtrace *T)
{
  TraceVec *tv;
  TraceNo traceno;
  GCobj *slot;
  /* Once listed, the token-owned retire stack is authoritative even if its
  ** public trace slot has already been disconnected.
  */
  if (trace_retired_link_listed_acq(T))
    return 1;
  traceno = trace_traceno_acq(T);
  if (traceno == 0 && la_load64_acq(&T->retire_epoch) != 0)
    traceno = trace_nextroot_acq(T);  /* Retired public-slot reservation. */
  tv = tracevec_acq(J);
  if (traceno != 0 && tv && (MSize)traceno < tv->sizetrace) {
    slot = gcref_acq(tv->slot[traceno]);
    if (slot == obj2gco(T))
      return 1;
  }
  /* A token owner always lists before clearing its exact slot. Recheck the
  ** list publication after a failed slot snapshot to close that handoff race.
  */
  return trace_retired_link_listed_acq(T);
}

static int trace_has_runnable_inbound_link(jit_State *J, GCtrace *target)
{
  TraceVec *tv = tracevec_acq(J);
  TraceNo targetno = trace_traceno_acq(target);
  TraceNo i;
  if (targetno == 0 && la_load64_acq(&target->retire_epoch) != 0)
    targetno = trace_nextroot_acq(target);
  if (targetno == 0 || tv == NULL)
    return 0;
  /*
  ** The recorder token serializes the assembler's validate->publish window and
  ** every semantic trace-link rewrite. Thus a single reverse scan is the
  ** retirement admission check: once it reports no runnable terminal source,
  ** no new persistent mcode edge can appear before the target's epoch claim and
  ** disconnect transaction complete.
  **
  ** A runnable but otherwise unreachable source may conservatively rescue its
  ** target for one collection. The source is retired later in the same root
  ** pass and the target becomes collectible in the next cycle. This bounded
  ** retention is required because root-spine order does not tell admission
  ** whether the source is semantically live; retiring the target first would
  ** leave an unretargetable native edge and an immortal deferred arena cell.
  */
  for (i = 1; (MSize)i < tv->sizetrace; i++) {
    GCtrace *T = traceref_fromgco(gcref_acq(tv->slot[i]));
    if (T && T != target && trace_runnable_acq(T, i) &&
	trace_link_acq(T) == targetno)
      return 1;
  }
  return 0;
}

static void trace_rescue_runnable_target(global_State *g, GCtrace *T)
{
  GCobj *o = obj2gco(T);
  /*
  ** The reverse edge is semantic reachability, not stale-reader body
  ** retention. Reopen the GC2 traversal frontier before declining retirement.
  ** During sweep this publishes through the current TG's SSB; during an earlier
  ** phase the same helper performs an ordinary GC2 semantic mark. The root-prune
  ** cursor then retries the same body and observes its new mark instead of
  ** transferring it to RETIRED.
  */
  (void)lj_gc2_trace_sweep_root(g, o);
}

static void trace_retire_at_epoch(global_State *g, GCtrace *T,
				  uint64_t epoch);

int LJ_FASTCALL lj_trace_retire_gc_claim(global_State *g, GCtrace *T)
{
  jit_State *J;
  int token = 0;
  int smr = 0;
  int arm64_edge;
  int discoverable;
  if (!g || !T)
    return 0;
  J = G2J(g);
  if (la_load64_acq(&T->retire_epoch) != 0 &&
      trace_retire_discoverable_acq(J, T))
    return 1;
  /* Recorder/assembler target validation and final direct-link publication are
  ** token-private, but an epoch-only GC claim would otherwise race between
  ** those two operations and retire a target newly published into machine code.
  ** Take the token once without waiting, publish the retire node before release,
  ** and let the bounded root/quarantine pass retry if a recorder won. Abort that
  ** recorder asynchronously so continuous compilation cannot starve sweep.
  */
  if (!lj_jit_token_held(J)) {
    if (!lj_jit_token_try(J)) {
      lj_trace_state_abort(J);
      return 0;
    }
    token = 1;
  }
  /* A peer may have completed the whole synchronous retirement transaction
  ** between the optimistic entry snapshot and our token acquisition. Treat
  ** its listed body as success instead of revalidating the now-disconnected
  ** live-edge grammar. */
  if (la_load64_acq(&T->retire_epoch) != 0 &&
      trace_retire_discoverable_acq(J, T)) {
    if (token)
      lj_jit_token_release(J);
    return 1;
  }
  /* The admitted ARM64 first child names both its child and parent bodies while
  ** validating retirement. Pin that graph before the reverse-link scan too;
  ** a GC worker never waits for the exclusive SMR writer. */
  if (trace_arm64_first_side_retire_candidate(T)) {
    if (!lj_gc2_smr_read_try(g)) {
      if (token)
	lj_jit_token_release(J);
      return 0;
    }
    smr = 1;
  }
  /* A terminal link is a persistent native inbound edge. It cannot be
  ** retargeted by disconnecting the target, so admit retirement only after the
  ** token-protected reverse scan proves that no runnable source still names it.
  */
  if (trace_has_runnable_inbound_link(J, T)) {
    trace_rescue_runnable_target(g, T);
    if (smr)
      lj_gc2_smr_read_leave(g);
    if (token)
      lj_jit_token_release(J);
    return 0;
  }
  /* The admitted child also has an inbound machine-code edge which is not
  ** represented by trace_link. Remove that exact raw word before publishing
  ** its retirement descriptor. */
  arm64_edge = trace_arm64_first_side_retire_edge(J, T, 0);
  if (arm64_edge == TRACE_ARM64_FIRST_SIDE_RETIRE_RETRY) {
    if (smr)
      lj_gc2_smr_read_leave(g);
    if (token)
      lj_jit_token_release(J);
    return 0;
  }
  trace_retire_at_epoch(g, T, lj_gc2_retire_epoch(g));
  trace_retire_disconnect(J, T, 0);
  discoverable = trace_retire_discoverable_acq(J, T);
  if (smr)
    lj_gc2_smr_read_leave(g);
  if (token)
    lj_jit_token_release(J);
  return discoverable;
}

static void trace_retire_at_epoch(global_State *g, GCtrace *T, uint64_t epoch)
{
  jit_State *J = G2J(g);
  lj_assertJ(lj_jit_token_held(J),
	     "trace retire-list publication without recorder token");
  trace_retire_claim_at_epoch(g, T, epoch, 0);
  trace_retired_push_preserved(J, T);
}

static void trace_retire_unpublished(global_State *g, GCtrace *T)
{
  jit_State *J = G2J(g);
  lj_assertJ(lj_jit_token_held(J),
	     "unpublished trace retire-list publication without recorder token");
  trace_retire_claim_at_epoch(g, T, lj_gc2_retire_epoch(g), 1);
  /* The token/local-construction owner covers the pre-CAS side; the tagged
  ** retire-list node is the exact lifetime descriptor afterwards. The second
  ** tactical mark closes a root snapshot between the first mark and list CAS.
  ** Both operations are one-shot and neither decodes semantic trace fields. */
  trace_retired_publish_token(J, T);
  (void)trace_preserve_unpublished_publish(g, T);
}

static void trace_retire(global_State *g, GCtrace *T)
{
  trace_retire_at_epoch(g, T, lj_gc2_retire_epoch(g));
}

/*
** Acquire an exact trace-body lease for native execution. The caller must
** already own an independent lifetime proof for T (currently jit_base/JIT
** activity; later the generic FFI entry handoff). This prerequisite closes the
** zero-to-one race with a reclaimer which has already observed no pins. A raw
** pointer obtained without such a lease is not safe input to this API.
**
** Retirement may start before or after this increment. Once published, the
** pin keeps the retired body, its public slot reservation and every referenced
** mcode area alive until the matching release.
*/
int LJ_FASTCALL lj_trace_native_pin(GCtrace *T)
{
  uint32_t word;
  if (LJ_UNLIKELY(T == NULL))
    return 0;
  word = trace_native_pinword_acq(T);
  while ((word & TRACE_NATIVE_PIN_CLOSED) == 0 &&
	 (word & TRACE_NATIVE_PIN_COUNT_MASK) != TRACE_NATIVE_PIN_COUNT_MASK) {
    if (la_cas32(&T->native_pins, &word, word + 1u,
		 LA_ACQ_REL, LA_ACQ))
      return 1;
  }
  return 0;
}

static void trace_native_pin_release_notify(global_State *g)
{
  jit_State *J = G2J(g);
  uint64_t seq = la_load64_acq(&J->trace_pin_release_seq);
  while (!la_cas64(&J->trace_pin_release_seq, &seq, seq + 1u,
		   LA_ACQ_REL, LA_ACQ))
    ;
}

void LJ_FASTCALL lj_trace_native_unpin(global_State *g, GCtrace *T)
{
  uint32_t word;
  if (LJ_UNLIKELY(g == NULL || T == NULL))
    abort();
  word = trace_native_pinword_acq(T);
  for (;;) {
    uint32_t count = word & TRACE_NATIVE_PIN_COUNT_MASK;
    uint32_t next;
    if (LJ_UNLIKELY(count == 0)) {
      lj_assertX(0, "trace native pin underflow");
      abort();
    }
    next = (word & TRACE_NATIVE_PIN_CLOSED) | (count - 1u);
    if (la_cas32(&T->native_pins, &word, next, LA_ACQ_REL, LA_ACQ)) {
      /* Only a final release of a retired body can unblock a memoized mature
      ** trace/mcode scan. Publish one shared notification after the count. */
      if (count == 1u && (word & TRACE_NATIVE_PIN_CLOSED) != 0)
	trace_native_pin_release_notify(g);
      return;
    }
  }
}

static int trace_freebody_(global_State *g, GCtrace *T, int reclaim_held,
			   int terminal)
{
  GCSize size;
  SnapNo nsnap;
  LJGCDestructCtx dctx;
  int acquired;
  int unpublished = trace_retired_unpublished_acq(T);
  if (LJ_UNLIKELY(unpublished &&
		  !trace_unpublished_scratch_valid(T))) {
    /* The immutable kind bit is exact destruction authority only together with
    ** the scratch shape. Runtime reclaim retries fail-closed; terminal close
    ** cannot safely guess which side allocation a corrupt body might own. */
    if (terminal) {
      lj_assertG(0, "invalid unpublished trace scratch at VM close");
      abort();
    }
    return 0;
  }
  if (LJ_UNLIKELY(trace_native_pins_acq(T) != 0)) {
    /* Runtime retirement leaves the exact body list-owned and retries. VM close
    ** has no later retry point: an outstanding native frame is a violated
    ** teardown precondition and must never become a silent executable UAF. */
    if (terminal) {
      lj_assertG(0, "terminal trace destruction with native execution pin");
      abort();
    }
    return 0;
  }
  if (LJ_UNLIKELY(!trace_size_checked(g, T, &size, &nsnap)))
    return 0;
  if (terminal && g->allocf == lj_arena_allocf &&
      la_load32_acq(&g->allocf_arena) != 0) {
    GCArena *a = lj_arena_of(T);
    if (!lj_arena_ishuge(a) && !lj_arena_terminal_reconcile(a))
      abort();
  }
  acquired = reclaim_held ?
    lj_gc_destructor_enter_reclaim_held(g, T, size, &dctx) :
    lj_gc_destructor_enter(g, T, size, &dctx);
  if (acquired == LJ_GC_DESTRUCT_OWNED)
    return 1;
  if (acquired != LJ_GC_DESTRUCT_ACQUIRED)
    return 0;
  /* Runtime reclaim only reaches here after the nonwaiting debugger unregister
  ** succeeded. At VM close, lj_trace_freeretired() performs the exceptional
  ** teardown unregister before entering this helper.
  */
#ifdef LUAJIT_USE_GDBJIT
  lj_assertG(trace_gdbjit_entry_acq(T) == NULL,
	     "trace freed with live GDB JIT descriptor");
#endif
  if (!unpublished)
    trace_exittab_free(g, T, nsnap);
  /* This release is the exact physical-destructor completion signal consumed
  ** by bounded arena quarantine. The trace retire list is the sole owner of
  ** payload/exittab destruction; a quarantined arena retains the allocation
  ** bitmap until it observes this byte with acquire ordering.
  */
  la_store8_rel(&T->gct, 0);
  lj_mem_free(g, T, size);
  lj_gc_destructor_leave(g, &dctx);
  return 1;
}

int LJ_FASTCALL lj_trace_body_destroyed_acq(const GCtrace *T)
{
  return T && la_load8_acq(&T->gct) == 0;
}

static void trace_free_immediate(global_State *g, GCtrace *T)
{
  GCSize size;
  SnapNo nsnap;
  LJGCDestructCtx dctx;
  int acquired;
  if (LJ_UNLIKELY(trace_native_pins_acq(T) != 0)) {
    lj_assertG(0, "immediate trace destruction with native execution pin");
    abort();
  }
  if (LJ_UNLIKELY(!trace_size_checked(g, T, &size, &nsnap)))
    return;
  acquired = lj_gc_destructor_enter(g, T, size, &dctx);
  if (acquired != LJ_GC_DESTRUCT_ACQUIRED)
    return;
  trace_exittab_free(g, T, nsnap);
  T->gct = 0;  /* Unpublished aborts may race with preserved retired scans. */
  lj_mem_free(g, T, size);
  lj_gc_destructor_leave(g, &dctx);
}

void LJ_FASTCALL lj_trace_free_unpublished(global_State *g, GCtrace *T)
{
  jit_State *J = G2J(g);
  int abandoned;
  /* GC2 may have acquired J->curfinal immediately before the owner replaces or
  ** aborts it. Use the ordinary epoch/SMR retire path even though no trace slot
  ** was published; this keeps the compact body immutable until that reader exits.
  ** Unlike a public GC claim, this body has no discovery slot, so its recorder
  ** owner must insert it while retaining the token.
  */
  lj_assertJ(lj_jit_token_held(J),
	     "unpublished trace retirement without recorder token");
  abandoned = lj_mem_abandon_gco_unpublished(g, T);
  if (LJ_UNLIKELY(abandoned != LJ_ARENA_HUGE_ROOT_COMPLETE_LIVE)) {
    /* A second logical owner for an unpublished recorder body is corruption;
    ** do not enqueue a pointer whose mapping may already be sweep-owned. */
    lj_assertJ(0, "unpublished trace construction ownership lost");
    abort();
  }
  trace_retire_unpublished(g, T);
}

static LJ_AINLINE int trace_body_retire_ready(GCtrace *T,
					       uint64_t completed_epoch)
{
  uint64_t stamp = la_load64_acq(&T->retire_epoch);
  uint64_t retire_epoch;
  if (stamp == 0)
    return 0;
  retire_epoch = trace_retire_epoch_decode(stamp);
  return completed_epoch >= retire_epoch &&
	 completed_epoch - retire_epoch >= LJ_FLUSH_EPOCHS;
}

static int trace_preserve_body_candidate(global_State *g, GCobj *o,
					 uint32_t *gctp,
					 LJGC2Lease *lease)
{
  uint32_t gct;
  if (!lease)
    return 0;
  memset(lease, 0, sizeof(*lease));
  /* Every successful caller is about to preserve or inspect an object reached
  ** through a trace-owned edge. Keep the counted admission in the caller's
  ** lease until its final gct/proto/trace/gcw read; a status-only validator
  ** would drop the body lease before the type-specific dereference. */
  if (lj_gc2_obj_lease_acquire(g, o, 0, &gct, lease) < 0)
    return 0;
  if (LJ_UNLIKELY(gct == 0 || gct < (uint32_t)~LJ_TSTR ||
		  gct > (uint32_t)~LJ_TUDATA)) {
    lj_gc2_lease_release(lease);
    return 0;
  }
  if (gctp)
    *gctp = gct;
  return 1;
}

static void trace_preserve_body_obj(global_State *g, GCobj *o)
{
  if (gc2_phase_acq(g) == LJ_GC2_IDLE)
    return;  /* No reclaim can race; active root scans republish this edge. */
  /* Retired KGC operands share the semantic arena mark domain. Queue their
  ** graph so this body pin cannot poison later ordinary marking. Retain first:
  ** the retired trace lease protects T/IR, not the child allocation. FINREG is
  ** allowed to observe the resulting physical cdata pin independently. */
  (void)lj_gc2_markobj(g, o);
}

static void trace_preserve_proto_obj(global_State *g, GCobj *o)
{
  uint32_t gct;
  if (gc2_phase_acq(g) == LJ_GC2_IDLE)
    return;  /* The retired body/list remains discoverable at activation. */
  /* Retired traces need prototype bodies for stale PC ownership checks. */
  if (lj_gc2_markobj_status(g, o, &gct) < 0 ||
      gct != (uint32_t)~LJ_TPROTO)
    return;
  /* The semantic mark plane cannot encode "body only". Queue traversal when
  ** active so a proto body pin never hides its graph from a later root. Trace
  ** unlink still owns the lifetime of the retired proto->trace edge. */
}

static GCproto *trace_proto_pc_candidate_valid(global_State *g, GCobj *o,
					       uint32_t gct,
					       const BCIns **bcp,
					       const BCIns **endp,
					       const LJGC2Lease *lease)
{
  GCproto *pt;
  const BCIns *bc;
  if (gct != (uint32_t)~LJ_TPROTO)
    return NULL;
  pt = gco2pt(o);
  if (!lj_gc2_valid_proto_for_traverse_held(g, pt, lease))
    return NULL;
  bc = proto_bc(pt);
  if (bcp)
    *bcp = bc;
  if (endp)
    *endp = bc + pt->sizebc;
  return pt;
}

static GCproto *trace_proto_pc_candidate(global_State *g, GCobj *o,
					 const BCIns **bcp,
					 const BCIns **endp,
					 LJGC2Lease *lease)
{
  GCproto *pt;
  uint32_t gct;
  if (!trace_preserve_body_candidate(g, o, &gct, lease))
    return NULL;
  pt = trace_proto_pc_candidate_valid(g, o, gct, bcp, endp, lease);
  if (!pt)
    lj_gc2_lease_release(lease);
  return pt;
}

static int trace_pc_in_proto_range(const BCIns *pc, const BCIns *bc,
				    MSize sizebc)
{
  uintptr_t p, b, bytes;
  if (!pc || !bc || sizebc == 0)
    return 0;
  p = (uintptr_t)pc;
  b = (uintptr_t)bc;
  bytes = (uintptr_t)sizebc * sizeof(BCIns);
  if (bytes / sizeof(BCIns) != (uintptr_t)sizebc)
    return 0;
  return p >= b && p - b < bytes &&
	 ((p - b) % sizeof(BCIns)) == 0;
}

#ifdef LJ_TRACE_TEST_HELPERS
int lj_trace_test_preserve_body_candidate(global_State *g, GCobj *o)
{
  LJGC2Lease lease;
  int valid = trace_preserve_body_candidate(g, o, NULL, &lease);
  lj_gc2_lease_release(&lease);
  return valid;
}

int lj_trace_test_proto_pc_candidate(global_State *g, GCobj *o,
				     const BCIns *pc)
{
  LJGC2Lease lease;
  const BCIns *bc, *end;
  GCproto *pt = pc ? trace_proto_pc_candidate(g, o, &bc, &end, &lease) :
		    NULL;
  int valid = pt && trace_pc_in_proto_range(pc, bc, (MSize)(end - bc));
  if (pc)
    lj_gc2_lease_release(&lease);
  return valid;
}
#else
#if LJ_TARGET_ARM64
#define trace_test_root_entry_pause_at(stage) ((void)0)
#define trace_test_root_entry_pause_for(stage, traceno) ((void)0)
#define trace_test_root_entry_published() ((void)0)
#define trace_test_root_entry_succeeded() ((void)0)
#define trace_test_root_entry_cleaned() ((void)0)
#endif
#endif

#if LJ_TARGET_ARM64
static LJ_AINLINE int trace_root_entry_source_valid(uint32_t sourceop)
{
  return sourceop == (uint32_t)BC_JLOOP ||
	 sourceop == (uint32_t)BC_JFORL ||
         sourceop == (uint32_t)BC_JITERL ||
	 sourceop == (uint32_t)BC_JFUNCF;
}

static LJ_AINLINE int trace_root_entry_source_admitted(uint32_t sourceop)
{
  if (sourceop == (uint32_t)BC_JLOOP)
    return !LJ_ARM64_JIT_LOOP_NATIVE_ENTRY_FAIL_CLOSED;
  if (sourceop == (uint32_t)BC_JFORL)
    return !LJ_ARM64_JIT_FORL_NATIVE_ENTRY_FAIL_CLOSED;
  if (sourceop == (uint32_t)BC_JITERL)
    return !LJ_ARM64_JIT_ITERL_NATIVE_ENTRY_FAIL_CLOSED;
  if (sourceop == (uint32_t)BC_JFUNCF)
    return !LJ_ARM64_JIT_JFUNCF_NATIVE_ENTRY_FAIL_CLOSED;
  return 0;
}

static LJ_AINLINE int trace_root_entry_start_valid(uint32_t sourceop,
					    BCIns startins)
{
  BCOp op = bc_op(startins);
  if (sourceop == (uint32_t)BC_JFUNCF)
    return op == BC_FUNCF;
  if (sourceop == (uint32_t)BC_JFORL)
    return op == BC_FORL;
  if (sourceop == (uint32_t)BC_JITERL)
    return op == BC_ITERL;
  return sourceop == (uint32_t)BC_JLOOP && op == BC_LOOP;
}

static LJ_AINLINE GCtrace *trace_root_entry_slot_acq(jit_State *J,
					      TraceNo traceno,
					      TraceVec **tvp)
{
  TraceVec *tv = tracevec_acq(J);
  GCobj *o;
  *tvp = tv;
  if (traceno == 0 || tv == NULL || (MSize)traceno >= tv->sizetrace)
    return NULL;
  o = gcref_acq(tv->slot[traceno]);
  return traceref_fromgco_safe(o);
}

/* Validate mutable FUNCF entry metadata. The sealed entry-bytecode copy binds
** the complete body generation separately; do not rescan its grammar here. */
static int trace_root_entry_funcf_generation_valid(const GCproto *pt,
	const BCIns *pc, BCIns startins, BCIns liveins)
{
  return pt != NULL && pc == proto_bc(pt) &&
	(proto_flags_acq(pt) & PROTO_VARARG) == 0 && pt->sizebc >= 3 &&
	pt->sizebc <= UINT8_MAX && pt->framesize != 0 &&
	pt->framesize <= UINT8_MAX && pt->numparams < pt->framesize &&
	bc_op(startins) == BC_FUNCF && bc_a(startins) == pt->framesize &&
	bc_d(startins) == 0 && bc_op(liveins) == BC_JFUNCF &&
	bc_a(liveins) == bc_a(startins) && bc_d(liveins) != 0;
}

static LJ_AINLINE int trace_root_entry_bytecode_valid(const BCIns *pc,
					       const GCproto *pt,
					       TraceNo traceno,
					       uint32_t sourceop,
					       BCIns startins,
					       BCIns sourceins)
{
  BCIns ins = (BCIns)la_load32_acq((const uint32_t *)pc);
  BCIns expected = BCINS_AD((BCOp)sourceop, bc_a(startins), traceno);
  if (sourceins != expected || ins != sourceins)
    return 0;
  if (sourceop == (uint32_t)BC_JITERL) {
    LJArm64IteratorSource iter;
    return lj_asm_arm64_iterl_tuple(pt, pc, startins, sourceins, 0, &iter);
  }
  if (sourceop == (uint32_t)BC_JFUNCF)
    return trace_root_entry_funcf_generation_valid(
	pt, pc, startins, sourceins);
  return 1;
}

static int trace_root_entry_loop_geometry(uint32_t sourceop,
	const GCproto *pt, const BCIns *pc, BCIns startins)
{
  const BCIns *bc;
  BCPos pos;
  int64_t endpos, target, bodypos, foripos;
  BCIns back, fori;
  BCReg ra;
  if (pt == NULL)
    return 0;
  bc = proto_bc(pt);
  if (!trace_pc_in_proto_range(pc, bc, pt->sizebc))
    return 0;
  pos = proto_bcpos(pt, pc);
  if (sourceop == (uint32_t)BC_JITERL) {
    LJArm64IteratorSource iter;
    BCIns live = (BCIns)la_load32_acq((const uint32_t *)pc);
    return lj_asm_arm64_iterl_tuple(pt, pc, startins, live,
                                    live == startins, &iter);
  }
  if (sourceop == (uint32_t)BC_JFUNCF) {
    if (pos != 0 || pt->sizebc < 3 || pt->sizebc > UINT8_MAX ||
	pt->framesize == 0 ||
	pt->framesize > UINT8_MAX || (proto_flags_acq(pt) & PROTO_VARARG) != 0 ||
	bc_op(startins) != BC_FUNCF || bc_a(startins) != pt->framesize ||
	bc_d(startins) != 0)
      return 0;
    return pt->numparams < pt->framesize;
  }
  if (sourceop == (uint32_t)BC_JFORL) {
    ra = bc_a(startins);
    bodypos = (int64_t)pos+1+(int64_t)bc_j(startins);
    foripos = bodypos-1;
    if (bc_op(startins) != BC_FORL || bc_j(startins) >= 0 ||
	bodypos <= 0 || bodypos > (int64_t)pos || foripos < 0 ||
	foripos >= (int64_t)pt->sizebc ||
	(MSize)ra+FORL_EXT >= (MSize)pt->framesize)
      return 0;
    fori = (BCIns)la_load32_acq(
	(const uint32_t *)&bc[(BCPos)foripos]);
    endpos = foripos+1+(int64_t)bc_j(fori);
    return bc_op(fori) == BC_FORI && bc_a(fori) == ra &&
	   bc_j(fori) > 0 && endpos == (int64_t)pos+1 &&
	   (BCIns)la_load32_acq(
	     (const uint32_t *)&bc[(BCPos)foripos]) == fori;
  }
  if (sourceop != (uint32_t)BC_JLOOP || bc_op(startins) != BC_LOOP ||
      (MSize)bc_a(startins) > (MSize)pt->framesize)
    return 0;
  endpos = (int64_t)pos + (int64_t)bc_j(startins);
  if (bc_j(startins) <= 0 || endpos < 0 ||
      endpos >= (int64_t)pt->sizebc)
    return 0;
  back = (BCIns)la_load32_acq((const uint32_t *)&bc[(BCPos)endpos]);
  target = endpos + 1 + (int64_t)bc_j(back);
  return bc_op(back) == BC_JMP && bc_j(back) < 0 && target >= 0 &&
	 target <= (int64_t)pos && target < (int64_t)pt->sizebc;
}

/* Derive the source interval of a root loop from its original entry
** instruction. FORL is a backward jump at the end of the body; unlike LOOP,
** it has no forward header-to-backedge displacement. */
static int trace_arm64_root_loop_interval(const GCproto *pt,
	const BCIns *pc, BCIns startins, MSize *headerp, MSize *startp,
	MSize *endp)
{
  const BCIns *bc;
  BCPos pos;
  int64_t end, start;
  BCIns back;
  if (pt == NULL || pc == NULL || pt->sizebc == 0)
	return 0;
  bc = proto_bc(pt);
  if (!trace_pc_in_proto_range(pc, bc, pt->sizebc))
	return 0;
  pos = proto_bcpos(pt, pc);
  if (bc_op(startins) == BC_LOOP) {
	end = (int64_t)pos+(int64_t)bc_j(startins);
	if (bc_j(startins) <= 0 || end < 0 || end >= (int64_t)pt->sizebc)
	  return 0;
	back = (BCIns)la_load32_acq((const uint32_t *)&bc[(BCPos)end]);
	start = end+1+(int64_t)bc_j(back);
	if (bc_op(back) != BC_JMP || bc_j(back) >= 0 || start < 0 ||
	    start >= end || start > (int64_t)pos)
	  return 0;
	if (headerp) *headerp = pos;
	if (startp) *startp = (MSize)start;
	if (endp) *endp = (MSize)end;
	return 1;
  }
  if (bc_op(startins) == BC_FORL) {
	int64_t body = (int64_t)pos+1+(int64_t)bc_j(startins);
	int64_t foripos = body-1;
	BCIns fori;
	if (bc_j(startins) >= 0 || body <= 0 || body > (int64_t)pos ||
	    foripos < 0 || foripos >= (int64_t)pt->sizebc)
	  return 0;
	fori = (BCIns)la_load32_acq((const uint32_t *)&bc[(BCPos)foripos]);
	if (bc_op(fori) != BC_FORI || bc_a(fori) != bc_a(startins) ||
	    bc_j(fori) <= 0 || foripos+1+(int64_t)bc_j(fori) !=
	    (int64_t)pos+1 ||
	    (BCIns)la_load32_acq((const uint32_t *)&bc[(BCPos)foripos]) != fori)
	  return 0;
	if (headerp) *headerp = (MSize)foripos;
	if (startp) *startp = (MSize)body;
	if (endp) *endp = pos;
	return 1;
  }
  return 0;
}

typedef struct TraceArm64LoopView {
  uint64_t retire_epoch;
  GCobj *startpt;
  const BCIns *startpc;
  BCIns startins;
  MCode *mcode;
  MCode **exittab;
  MCode *exitstub;
  MSize szmcode;
  MSize mcloop;
  MSize spadjust;
  MSize topslot;
  MSize nchild;
  TraceNo link;
  TraceNo nextside;
  TraceLink linktype;
  IRIns *ir;
  IRRef nins;
  IRRef nk;
  SnapShot *snap;
  SnapEntry *snapmap;
  MSize nsnap;
  MSize nsnapmap;
  TraceNo traceno;
  uint32_t admission;
  uint8_t flags;
} TraceArm64LoopView;

static int trace_root_entry_loop_view_acq(const GCtrace *T, TraceNo traceno,
	const BCIns *pc, const GCproto *pt, uint32_t sourceop,
	TraceArm64LoopView *v)
{
  uint32_t observed_admission = trace_arm64_admission_acq(T);
  uint32_t expected_admission = sourceop == (uint32_t)BC_JFORL ?
	(observed_admission == TRACE_ARM64_INT_FORL_ADMITTED ?
	 TRACE_ARM64_INT_FORL_ADMITTED :
	 (observed_admission == (TRACE_ARM64_NUM_FORL_ADMITTED |
	  TRACE_ARM64_NUM_FORL_ASCENDING) ||
	  observed_admission == (TRACE_ARM64_NUM_FORL_ADMITTED |
	  TRACE_ARM64_NUM_FORL_DESCENDING) ? observed_admission : 0)) :
	(sourceop == (uint32_t)BC_JFUNCF ?
	 TRACE_ARM64_TRUE_FUNCF_ADMITTED :
         sourceop == (uint32_t)BC_JITERL ? TRACE_ARM64_ITERL_ADMITTED :
         TRACE_ARM64_INT_LOOP_ADMITTED);
  int function_root = sourceop == (uint32_t)BC_JFUNCF;
  v->retire_epoch = la_load64_acq(&T->retire_epoch);
  v->startpt = trace_startptgco_acq((GCtrace *)T);
  v->startpc = trace_startpc_acq(T);
  v->startins = trace_startins_acq(T);
  v->mcode = trace_mcode_acq(T);
  v->exittab = trace_exittab_acq(T);
  v->exitstub = trace_exitstub_acq(T);
  v->szmcode = trace_szmcode_acq(T);
  v->mcloop = trace_mcloop_acq(T);
  v->spadjust = trace_spadjust_acq(T);
  v->topslot = trace_topslot_acq(T);
  v->nchild = trace_nchild_acq(T);
  v->link = trace_link_acq(T);
  v->nextside = trace_nextside_acq(T);
  v->linktype = trace_linktype_acq(T);
  v->ir = trace_ir_acq(T);
  v->nins = trace_nins_acq(T);
  v->nk = trace_nk_acq(T);
  v->snap = trace_snap_acq(T);
  v->snapmap = trace_snapmap_acq(T);
  v->nsnap = trace_nsnap_acq(T);
  v->nsnapmap = trace_nsnapmap_acq(T);
  v->traceno = trace_traceno_acq(T);
  v->admission = trace_arm64_admission_acq(T);
  v->flags = la_load8_acq(&T->unused1);
  return v->retire_epoch == 0 && v->traceno == traceno &&
	 trace_root_acq(T) == 0 &&
	 ((v->nextside == 0 && v->nchild == 0) ||
	  ((sourceop == (uint32_t)BC_JLOOP ||
	    sourceop == (uint32_t)BC_JFORL) && v->nextside != 0 &&
	   v->nextside != traceno && v->nchild != 0)) &&
	 (function_root ?
	  (v->link == 0 && v->linktype == LJ_TRLINK_RETURN &&
	   v->mcloop == 0 && v->spadjust == 0) :
	  (v->link == traceno && v->linktype == LJ_TRLINK_LOOP &&
	   v->mcloop > 0 && v->mcloop < v->szmcode &&
	   (v->mcloop & (sizeof(MCode)-1u)) == 0)) &&
	 v->startpt == obj2gco(pt) && v->startpc == pc &&
	 trace_root_entry_loop_geometry(sourceop, pt, pc, v->startins) &&
	 v->mcode != NULL && v->exittab != NULL && v->exitstub != NULL &&
	 (v->flags & TRACE_EXITTAB_MCODE) == 0 &&
	 v->szmcode > sizeof(MCode) &&
	 v->topslot == (MSize)pt->framesize &&
	 v->ir != NULL && v->nins > REF_FIRST && v->nins < REF_DROP &&
	 v->nk > 0 && v->nk <= REF_TRUE &&
	 v->snap != NULL && v->snapmap != NULL && v->nsnap != 0 &&
	 v->nsnapmap != 0 &&
	 expected_admission != 0 &&
	 v->admission == expected_admission &&
	 (!function_root || v->flags == 0) &&
	 (v->flags & TRACE_ENTRY_GATED) == 0;
}

static int trace_root_entry_arm64_exit_layout_valid(
	const TraceArm64LoopView *v)
{
  uintptr_t mcode = (uintptr_t)(void *)v->mcode;
  uintptr_t exitstub = (uintptr_t)(void *)v->exitstub;
  uintptr_t bodyend, fallback, gatesz;

  if (mcode > UINTPTR_MAX-(uintptr_t)v->szmcode ||
      exitstub < ARM64_EXIT_FALLBACK_WORDS * sizeof(MCode) ||
      (exitstub & (sizeof(void *)-1u)) != 0 ||
      ((uintptr_t)(void *)v->exittab & (sizeof(void *)-1u)) != 0)
    return 0;
  bodyend = mcode + (uintptr_t)v->szmcode;
  fallback = exitstub - ARM64_EXIT_FALLBACK_WORDS * sizeof(MCode);
  gatesz = (uintptr_t)v->nsnap *
	    (ARM64_EXIT_GATE_WORDS * sizeof(MCode));
  if (exitstub > UINTPTR_MAX-gatesz || bodyend > fallback ||
      fallback-bodyend > sizeof(MCode))
    return 0;
  return 1;
}

static CTState *trace_arm64_cts(global_State *g)
{
#if LJ_HASFFI
  return ctype_ctsG(g);
#else
  UNUSED(g);
  return NULL;
#endif
}

static int trace_root_entry_arm64_layout_scan(
	const TraceArm64LoopView *v, const GCtrace *owner, CTState *cts, BCIns sourceins,
	int prepublication)
{
  LJArm64PostRAView postra = { 0 };
  GCproto *pt = gco2pt(v->startpt);
  postra.ir = v->ir;
  postra.owner = owner;
  postra.cts = cts;
  postra.snap = v->snap;
  postra.snapmap = v->snapmap;
  postra.proto_bc = proto_bc(pt);
  postra.proto = pt;
  postra.startpc = v->startpc;
  postra.owner_private = (uint8_t)prepublication;
  postra.nins = v->nins;
  postra.nk = v->nk;
  postra.nsnap = v->nsnap;
  postra.nsnapmap = v->nsnapmap;
  postra.spadjust = v->spadjust;
  postra.proto_sizebc = pt->sizebc;
  postra.proto_numparams = pt->numparams;
  postra.root_topslot = v->topslot;
  postra.startins = v->startins;
  postra.base_delta = 0;
  if (!trace_root_entry_arm64_exit_layout_valid(v))
    return 0;
  if (bc_op(v->startins) == BC_FUNCF && prepublication) {
    /* The source header is still FUNCF while the compact body is private.
    ** Runtime entry instead validates the patched JFUNCF generation below. */
    return sourceins == v->startins &&
      lj_asm_arm64_postra_admit(&postra, NULL);
  }
  if (bc_op(v->startins) == BC_FUNCF)
    return lj_asm_arm64_postra_funcf_entry_admit(
	&postra, sourceins, NULL);
  return lj_asm_arm64_postra_admit(&postra, NULL);
}

/* Unlike the immutable IR body, a prototype's bytecode header is patched
** during publication/flush. FUNCF entry also binds every body word: accepting
** the same instruction grammar does not establish the compiled generation.
** The compact tail stores an exact copy, so there are no hash collisions and
** no release-entry scans of the IR, snapshots or register allocation. */
static int trace_arm64_entrybc_matches(const LJArm64RootCertificate *c,
    const GCproto *pt)
{
  MSize i;
  if (bc_op(c->startins) != BC_FUNCF)
    return c->nentrybc == 0 && c->entrybc == NULL;
  if (c->nentrybc == 0 || c->nentrybc > UINT8_MAX ||
      c->nentrybc+1u != pt->sizebc || c->entrybc == NULL)
    return 0;
  for (i = 0; i < c->nentrybc; i++)
    if (c->entrybc[i] != (BCIns)la_load32_acq(
          (const uint32_t *)&proto_bc(pt)[i+1u])) return 0;
  return 1;
}

/* Run only while constructing a private root body. Both semantic and
** allocated-state passes have already succeeded before the admission marker;
** rescan the final compact layout before sealing its exact identity. */
static int trace_arm64_root_certify(jit_State *J, GCtrace *T)
{
  TraceArm64LoopView v;
  LJArm64RootCertificate cert;
  GCobj *p = trace_startptgco_acq(T);
  GCproto *pt;
  BCOp op = bc_op(trace_startins_acq(T));
  uint32_t sourceop;
  uint64_t generation = la_load64_acq(&T->arm64_generation);
  if (!generation || !p || !checkptrGC(p) || p->gch.gct != (uint32_t)~LJ_TPROTO ||
      (op != BC_LOOP && op != BC_FORL && op != BC_ITERL && op != BC_FUNCF)) return 0;
  pt = gco2pt(p);
  sourceop = (uint32_t)op + (uint32_t)BC_JLOOP - (uint32_t)BC_LOOP;
  if (!trace_root_entry_loop_view_acq(T, trace_traceno_acq(T),
        trace_startpc_acq(T), pt, sourceop, &v) ||
      !trace_root_entry_arm64_layout_scan(&v, T, trace_arm64_cts(J2G(J)),
        (BCIns)la_load32_acq((const uint32_t *)v.startpc), 1)) return 0;
  memset(&cert, 0, sizeof(cert));
  cert.body = T;
  cert.ir = v.ir; cert.snap = v.snap; cert.snapmap = v.snapmap;
  cert.startpt = v.startpt; cert.startpc = v.startpc;
  cert.mcode = v.mcode; cert.exittab = v.exittab; cert.exitstub = v.exitstub;
  cert.nins = v.nins; cert.nk = v.nk;
  cert.nsnap = v.nsnap; cert.nsnapmap = v.nsnapmap;
  cert.szmcode = v.szmcode; cert.mcloop = v.mcloop;
  cert.spadjust = v.spadjust; cert.topslot = v.topslot;
  cert.proto_sizebc = pt->sizebc; cert.proto_numparams = pt->numparams;
  cert.startins = v.startins; cert.admission = v.admission;
  cert.traceno = v.traceno;
  cert.nentrybc = la_load32_acq(&T->arm64_nentrybc);
  cert.entrybc = cert.nentrybc ?
    (const BCIns *)(v.snapmap + v.nsnapmap) : NULL;
  if (!trace_arm64_entrybc_matches(&cert, pt)) return 0;
  T->arm64_root_cert = cert;
  la_store64_rel(&T->arm64_root_cert.generation, generation);
  return 1;
}

static int trace_root_entry_arm64_certificate_valid(
    const TraceArm64LoopView *v, const GCtrace *owner)
{
  const LJArm64RootCertificate *c = &owner->arm64_root_cert;
  GCproto *pt = gco2pt(v->startpt);
  uint64_t generation = la_load64_acq(&c->generation);
  return generation != 0 &&
    generation == la_load64_acq(&owner->arm64_generation) && c->body == owner &&
    c->ir == v->ir && c->snap == v->snap && c->snapmap == v->snapmap &&
    c->startpt == v->startpt && c->startpc == v->startpc &&
    c->mcode == v->mcode && c->exittab == v->exittab && c->exitstub == v->exitstub &&
    c->nins == v->nins && c->nk == v->nk &&
    c->nsnap == v->nsnap && c->nsnapmap == v->nsnapmap &&
    c->szmcode == v->szmcode && c->mcloop == v->mcloop &&
    c->spadjust == v->spadjust && c->topslot == v->topslot &&
    c->proto_sizebc == pt->sizebc && c->proto_numparams == pt->numparams &&
    c->startins == v->startins && c->admission == v->admission &&
    c->traceno == v->traceno &&
    c->nentrybc == la_load32_acq(&owner->arm64_nentrybc) &&
    c->entrybc == (c->nentrybc ?
      (const BCIns *)(v->snapmap + v->nsnapmap) : NULL) &&
    trace_arm64_entrybc_matches(c, pt);
}

/* Recover the literal NUM FORL increment only from the already sealed root
** body. The root semantic and post-RA passes certified this recurrence before
** publication; this bounded lookup copies the exact constant for a child
** proof while the caller holds the root-body lifetime. Dynamic steps remain
** closed until their source slot and snapshot lineage are carried explicitly. */
static int trace_arm64_num_forl_literal_step(const IRIns *ir, IRRef nins,
	IRRef nk, BCIns startins, uint32_t admission, lua_Number *stepp)
{
  MSize idxslot;
  IRRef ref, loop = 0, idx = 0, stepref = 0;
  unsigned nloop = 0, nidx = 0, npre = 0;
  lua_Number step;
  if (!ir || !stepp || bc_op(startins) != BC_FORL ||
      (admission != (TRACE_ARM64_NUM_FORL_ADMITTED|
		     TRACE_ARM64_NUM_FORL_ASCENDING) &&
       admission != (TRACE_ARM64_NUM_FORL_ADMITTED|
		     TRACE_ARM64_NUM_FORL_DESCENDING)) ||
      nins <= REF_FIRST || nins >= REF_DROP || nk == 0 || nk > REF_TRUE)
    return 0;
  idxslot = 1u+LJ_FR2+(MSize)bc_a(startins);
  for (ref = REF_FIRST; ref < nins; ref++) {
    IRIns x = ir_load_acq(&ir[ref]);
    if (x.o == IR_LOOP) { loop = ref; nloop++; }
    if (x.o == IR_SLOAD && x.op1 == idxslot) { idx = ref; nidx++; }
  }
  if (nloop != 1u || nidx != 1u) return 0;
  for (ref = REF_FIRST; ref < loop; ref++) {
    IRIns x = ir_load_acq(&ir[ref]);
    if (x.o == IR_ADD && x.t.irt == (IRT_NUM|IRT_ISPHI) &&
	 x.op1 == idx) {
      if (++npre != 1u) return 0;
      stepref = x.op2;
    }
  }
  if (npre != 1u || !irref_isk(stepref) || stepref < nk ||
      stepref >= REF_TRUE || ir_load_acq(&ir[stepref]).o != IR_KNUM)
    return 0;
  step = ir_knum(&ir[stepref])->n;
  if (!(step > 0.0 || step < 0.0) ||
      ((step > 0.0) !=
	(admission == (TRACE_ARM64_NUM_FORL_ADMITTED|
		      TRACE_ARM64_NUM_FORL_ASCENDING))))
    return 0;
  *stepp = step;
  return 1;
}

static int trace_root_entry_arm64_layout_valid(
    const TraceArm64LoopView *v, const GCtrace *owner, CTState *cts,
    BCIns sourceins)
{
  if (!trace_root_entry_arm64_certificate_valid(v, owner)) return 0;
#ifdef LUA_USE_ASSERT
  /* Debug builds audit the immutable-content invariant as well. Release
  ** entry needs only the sealed tuple; legal writers never edit that body. */
  return trace_root_entry_arm64_layout_scan(v, owner, cts, sourceins, 0);
#else
  UNUSED(sourceins);
  UNUSED(cts);
  return 1;
#endif
}

#ifdef LJ_TRACE_TEST_HELPERS
int lj_trace_test_arm64_root_certify(jit_State *J, GCtrace *T)
{
  return trace_arm64_root_certify(J, T);
}
#endif

static int trace_root_entry_loop_view_equal(const TraceArm64LoopView *a,
	const TraceArm64LoopView *b)
{
  return a->retire_epoch == b->retire_epoch &&
	 a->startpt == b->startpt && a->startpc == b->startpc &&
	 a->startins == b->startins && a->mcode == b->mcode &&
	 a->exittab == b->exittab && a->exitstub == b->exitstub &&
	 a->szmcode == b->szmcode && a->mcloop == b->mcloop &&
	 a->spadjust == b->spadjust && a->topslot == b->topslot &&
	 a->nchild == b->nchild && a->link == b->link &&
	 a->nextside == b->nextside && a->linktype == b->linktype &&
	 a->ir == b->ir && a->nins == b->nins && a->nk == b->nk &&
	 a->snap == b->snap && a->snapmap == b->snapmap &&
	 a->nsnap == b->nsnap && a->nsnapmap == b->nsnapmap &&
	 a->traceno == b->traceno &&
	 a->admission == b->admission && a->flags == b->flags;
}

static LJ_AINLINE int trace_root_entry_request_pending(const TGState *tg)
{
  return lj_tg_poll_acq(tg) != 0 || lj_tg_reqmask_acq(tg) != 0 ||
	 lj_tg_vm_events_acq(tg) != 0;
}

/* Point-in-time input for the first-level side-recording checkpoint. Stable
** body fields are captured together with live retirement/admission/topology,
** selected-topslot and exit-retarget gates, then the complete view is captured
** again around generation validation. Snapshot count is absent from the view:
** hot-exit attempts update that byte independently, so it is reread at each
** snapshot check instead. The caller supplies the body-lifetime authority
** documented by lj_trace_arm64_first_side_loop_valid(). */
typedef struct TraceArm64FirstSideLoopView {
  TraceVec *tracev;
  GCtrace *parent;
  GCtrace *rootbody;
  GCobj *startpt;
  const BCIns *startpc;
  BCIns startins;
  IRIns *ir;
  IRRef nins;
  IRRef nk;
  SnapShot *snap;
  SnapEntry *snapmap;
  MCode *mcode;
  MCode *rootmcode;
  MCode **exittab;
  MCode *exitstub;
  MCode *fallback;
  void *exittarget_raw;
  void *fallback_encoding;
  uintptr_t exittarget_bits;
  uintptr_t fallback_encoding_bits;
  MSize szmcode;
  MSize mcloop;
  MSize topslot;
  MSize spadjust;
  MSize nsnap;
  MSize nsnapmap;
  MSize mapofs;
  MSize nextofs;
  IRRef snapref;
  MSize nslots;
  MSize snaptopslot;
  MSize mcofs;
  MSize nent;
  SnapEntry footer0;
#if LJ_FR2
  SnapEntry footer1;
#endif
  BCIns continuationins;
  ExitNo exitno;
  TraceNo traceno;
  TraceNo link;
  TraceNo root;
  TraceNo rootno;
  TraceNo nextroot;
  TraceNo nextside;
  MSize nchild;
  TraceLink linktype;
  uint64_t retire_epoch;
  uint64_t root_generation;
  uint32_t admission;
  uint32_t parent_admission;
  lua_Number num_forl_step;
  uint8_t num_forl_valid;
  uint8_t flags;
  uint8_t sinktags;
#if LJ_ABI_PAUTH
  uintptr_t mcauth_bits;
#endif
} TraceArm64FirstSideLoopView;

static LJ_AINLINE uintptr_t trace_arm64_first_side_pointer_bits(void *target)
{
  uintptr_t bits;
  LJ_STATIC_ASSERT(sizeof(bits) == sizeof(target));
  memcpy(&bits, &target, sizeof(bits));
  return bits;
}

#if LJ_ABI_PAUTH
static LJ_AINLINE uintptr_t trace_arm64_first_side_function_bits(
	ASMFunction target)
{
  uintptr_t bits;
  LJ_STATIC_ASSERT(sizeof(bits) == sizeof(target));
  memcpy(&bits, &target, sizeof(bits));
  return bits;
}
#endif

static int trace_arm64_first_side_mapref_valid(
    const TraceArm64FirstSideLoopView *v, IRRef ref)
{
  if (irref_isk(ref))
    return ref >= v->nk && ref < REF_BIAS;
  return ref >= REF_FIRST && ref < v->nins;
}

static int trace_arm64_side_forl_norestore_valid(const IRIns *ir,
	IRRef nins, IRRef nk, IRRef snapref, BCIns startins,
	uint32_t admission, SnapEntry sn);

static int trace_arm64_nested_forl_norestore_valid(
	const TraceArm64FirstSideLoopView *v,
	const TraceArm64FirstSideLoopView *rootview, SnapEntry sn);

static int trace_arm64_first_side_snapshot_valid(
    const TraceArm64FirstSideLoopView *v, const BCIns *pc,
    const TraceArm64FirstSideLoopView *rootview, int child_frame,
    MSize child_base, MSize child_top)
{
  MSize i;
  BCReg previous = 0;
  int have_previous = 0;
  const MSize footer = 1u + LJ_FR2;
#if LJ_FR2
  SnapEntry rawpc[2];
  uint64_t pcbase;
#else
  SnapEntry rawpc;
#endif

  if (v->nslots < 1u+LJ_FR2 ||
      v->nslots >= LJ_MAX_JSLOTS ||
      (child_frame ? v->snaptopslot != child_top :
                     v->snaptopslot > v->topslot) ||
      v->snapref < REF_FIRST ||
      v->snapref >= v->nins || v->mapofs > v->nsnapmap ||
      v->nent > v->nsnapmap-v->mapofs ||
      footer > v->nsnapmap-v->mapofs-v->nent ||
      v->nextofs != v->mapofs+v->nent+footer ||
      v->nextofs > v->nsnapmap) {
    return 0;
  }

  for (i = 0; i < v->nent; i++) {
    SnapEntry sn = snapentry_acq(&v->snapmap[v->mapofs+i]);
    BCReg slot = snap_slot(sn);
    IRRef ref = snap_ref(sn);
    if ((sn & UINT32_C(0x00ff0000)) != 0 &&
        sn != SNAP(1, SNAP_FRAME|SNAP_NORESTORE, REF_NIL) &&
        !(child_frame && slot == v->topslot &&
	  (sn & UINT32_C(0x00ff0000)) == SNAP_FRAME) &&
        !(rootview != NULL ?
          trace_arm64_nested_forl_norestore_valid(v, rootview, sn) :
          trace_arm64_side_forl_norestore_valid(v->ir, v->nins, v->nk,
            v->snapref, v->startins, v->admission, sn))) {
      return 0;
    }
    if (slot >= v->nslots || (have_previous && slot <= previous) ||
        !trace_arm64_first_side_mapref_valid(v, ref)) {
      return 0;
    }
    previous = slot;
    have_previous = 1;
  }
#if LJ_FR2
  rawpc[0] = v->footer0;
  rawpc[1] = v->footer1;
  memcpy(&pcbase, rawpc, sizeof(pcbase));
  if ((uint8_t)pcbase != (child_frame ? child_base : 0) ||
      (const BCIns *)(uintptr_t)(pcbase >> 8) != pc) {
    return 0;
  }
#else
  rawpc = v->footer0;
  if ((const BCIns *)(uintptr_t)rawpc != pc) {
    return 0;
  }
#endif
  /* Child-specific inherited slots are checked against this copied parent
  ** map before lj_snap_regspmap() is used by the assembler. */
  if (snap_count_acq(&v->snap[v->exitno]) == SNAPCOUNT_DONE) {
    return 0;
  }
  return 1;
}

/* An active-MT nested side may inherit visible locals, but cannot restore a
** physical local-cell identity as a TValue. Snapshot generation marks such a
** slot SNAP_NORESTORE. Keep only the exact frame footer and already-proved
** FORL control slots; also reject mapped P32 SLOADs, which are cell guards.
** The source and independent IR passes separately bind CGET/CSET effects to
** rooted cell helpers. */
static int trace_arm64_nested_cell_snapshot_valid(
    const TraceArm64FirstSideLoopView *v,
    const TraceArm64FirstSideLoopView *rootview)
{
  GCproto *pt;
  MSize i;
  if (v == NULL || v->startpt == NULL || v->ir == NULL ||
      v->mapofs > v->nsnapmap || v->nent > v->nsnapmap-v->mapofs)
    return 0;
  pt = gco2pt(v->startpt);
  if (!proto_cellops(pt)) return 1;
  for (i = 0; i < v->nent; i++) {
    SnapEntry sn = snapentry_acq(&v->snapmap[v->mapofs+i]);
    IRRef ref = snap_ref(sn);
    if ((sn & UINT32_C(0x00ff0000)) != 0 &&
        sn != SNAP(1, SNAP_FRAME|SNAP_NORESTORE, REF_NIL) &&
        !(rootview != NULL ?
          trace_arm64_nested_forl_norestore_valid(v, rootview, sn) :
          trace_arm64_side_forl_norestore_valid(v->ir, v->nins, v->nk,
            v->snapref, v->startins, v->admission, sn)))
      return 0;
    if (irref_isk(ref)) continue;
    if (ref < REF_FIRST || ref >= v->nins) return 0;
    {
      IRIns source = ir_load_acq(&v->ir[ref]);
      if (source.o == IR_SLOAD && irt_type(source.t) == IRT_P32) return 0;
    }
  }
  return 1;
}

static int trace_arm64_side_certificate_valid_held(jit_State *J,
	GCtrace *T);
static int trace_arm64_side_certificate_sealed_valid_held(jit_State *J,
	GCtrace *T);
static int trace_arm64_side_certificate_local_valid_held(jit_State *J,
	GCtrace *T);
static MSize trace_arm64_side_certificate_depth_held(jit_State *J,
	GCtrace *T);
static int trace_arm64_side_ancestry_capture_held(jit_State *J,
	TraceNo parentno, TraceNo rootno, uint64_t root_generation,
	LJArm64SideAncestor *ancestry, MSize ancestry_capacity,
	uint16_t *ancestry_count);
static int trace_arm64_side_graph_valid(jit_State *J, GCtrace *root,
	TraceNo rootno, TraceNo head, MSize count);

static int trace_arm64_root_direct_side_present(jit_State *J, TraceVec *tv,
    GCtrace *root, TraceNo rootno, TraceNo wanted)
{
  TraceNo side_no;
  MSize count, i, found = 0;
  if (J == NULL || tv == NULL || root == NULL || rootno == 0 ||
      wanted == 0 || wanted == rootno ||
      (count = trace_nchild_acq(root)) == 0 || count > tv->sizetrace)
    return 0;
  side_no = trace_nextside_acq(root);
  for (i = 0; i < count; i++) {
    GCtrace *side;
    IRIns base;
    uint64_t side_epoch;
    if (side_no == 0 || side_no == rootno ||
        (MSize)side_no >= tv->sizetrace)
      return 0;
    side = traceref_fromgco_safe(gcref_acq(tv->slot[side_no]));
    if (side == NULL)
      return 0;
    side_epoch = la_load64_acq(&side->retire_epoch);
    if ((!trace_runnable_acq(side, side_no) &&
         !trace_scope_pending_acq(side) &&
         (side_epoch == 0 || !trace_retired_link_listed_acq(side) ||
          !trace_native_pin_closed_acq(side))) ||
        trace_root_acq(side) != rootno || trace_ir_acq(side) == NULL ||
        trace_nins_acq(side) <= REF_BASE || trace_nins_acq(side) >= REF_DROP)
      return 0;
    base = ir_load_acq(&trace_ir_acq(side)[REF_BASE]);
    if (base.o != IR_BASE || base.t.irt != IRT_PGC ||
        (TraceNo)base.op1 == 0 || (TraceNo)base.op1 == side_no)
      return 0;
    if ((TraceNo)base.op1 == rootno) {
      /* Direct children establish roots for nested list entries too. */
    } else {
      GCtrace *mid;
      IRIns midbase;
      TraceNo midno = (TraceNo)base.op1;
      uint64_t mid_epoch;
      if ((MSize)midno >= tv->sizetrace || midno == rootno ||
          (side->arm64_side_cert.parentno != midno) ||
          side->arm64_side_cert.rootno != rootno)
        return 0;
      mid = traceref_fromgco_safe(gcref_acq(tv->slot[midno]));
      mid_epoch = mid ? la_load64_acq(&mid->retire_epoch) : 0;
      if (mid == NULL ||
          (!trace_runnable_acq(mid, midno) &&
           !trace_scope_pending_acq(mid) &&
           (mid_epoch == 0 || !trace_retired_link_listed_acq(mid) ||
            !trace_native_pin_closed_acq(mid))) ||
          trace_root_acq(mid) != rootno ||
          mid->arm64_side_cert.parentno != rootno ||
          mid->arm64_side_cert.rootno != rootno ||
          trace_ir_acq(mid) == NULL || trace_nins_acq(mid) <= REF_BASE ||
          trace_nins_acq(mid) >= REF_DROP)
        return 0;
      midbase = ir_load_acq(&trace_ir_acq(mid)[REF_BASE]);
      if (midbase.o != IR_BASE || midbase.t.irt != IRT_PGC ||
          (TraceNo)midbase.op1 != rootno)
        return 0;
    }
    if (side_no == wanted) {
      if ((TraceNo)base.op1 != rootno)
        return 0;
      found++;
    }
    side_no = trace_nextside_acq(side);
  }
  return side_no == 0 && found == 1 &&
    trace_nextside_acq(root) != 0 &&
    trace_nchild_acq(root) == count;
}

/* Keep the common root-owned list indexed on the stack. Larger graphs use
** the same prepend-order proof without allocating in metadata readers. */
#define TRACE_ARM64_SIDE_GRAPH_MAX 64u
#define TRACE_ARM64_SIDE_GRAPH_HASH 128u
typedef struct TraceArm64SideGraphIndex {
  TraceVec *tv;
  GCtrace *root;
  TraceNo rootno, head;
  MSize count;
  TraceNo member[TRACE_ARM64_SIDE_GRAPH_MAX];
  TraceNo next[TRACE_ARM64_SIDE_GRAPH_MAX];
  uint64_t generation[TRACE_ARM64_SIDE_GRAPH_MAX];
  TraceNo hashkey[TRACE_ARM64_SIDE_GRAPH_HASH];
  uint8_t hashindex[TRACE_ARM64_SIDE_GRAPH_HASH];
} TraceArm64SideGraphIndex;

/* A validated graph may grow up to the trace-number representation bound.
** The copied ancestry capacity is reserved separately by the recorder. */
static int trace_arm64_side_graph_extension_allowed(MSize count,
    MSize childdepth)
{
  return count < UINT16_MAX && childdepth != 0 && childdepth <= count+1u;
}

static uint32_t trace_arm64_side_graph_hash(TraceNo no)
{
  uint32_t x = no;
  x ^= x >> 16;
  x *= UINT32_C(0x7feb352d);
  x ^= x >> 15;
  x *= UINT32_C(0x846ca68b);
  x ^= x >> 16;
  return x & (TRACE_ARM64_SIDE_GRAPH_HASH-1u);
}

static int trace_arm64_side_graph_find(const TraceArm64SideGraphIndex *g,
	TraceNo no)
{
  uint32_t slot, probes;
  if (no == 0) return -1;
  slot = trace_arm64_side_graph_hash(no);
  for (probes = 0; probes < TRACE_ARM64_SIDE_GRAPH_HASH; probes++) {
	if (g->hashkey[slot] == 0) return -1;
	if (g->hashkey[slot] == no)
	  return (int)g->hashindex[slot]-1;
	slot = (slot+1u) & (TRACE_ARM64_SIDE_GRAPH_HASH-1u);
  }
  return -1;
}

static int trace_arm64_side_graph_capture(jit_State *J, GCtrace *root,
	TraceNo rootno, TraceNo head, MSize count, TraceArm64SideGraphIndex *g)
{
  TraceNo side_no = head;
  MSize i;
  memset(g, 0, sizeof(*g));
  if (J == NULL || root == NULL || rootno == 0 ||
	  count > TRACE_ARM64_SIDE_GRAPH_MAX)
	return 0;
  g->tv = tracevec_acq(J);
  if (g->tv == NULL || (MSize)rootno >= g->tv->sizetrace ||
	  gcref_acq(g->tv->slot[rootno]) != obj2gco(root) ||
	  trace_traceno_acq(root) != rootno || trace_root_acq(root) != 0 ||
	  trace_nextside_acq(root) != head || trace_nchild_acq(root) != count ||
	  (count == 0) != (head == 0))
	return 0;
  g->root = root;
  g->rootno = rootno;
  g->head = head;
  g->count = count;
  for (i = 0; i < count; i++) {
	GCtrace *side;
	TraceNo slot;
	uint32_t probes;
	if (side_no == 0 || side_no == rootno ||
	    (MSize)side_no >= g->tv->sizetrace ||
	    (side = traceref_fromgco_safe(gcref_acq(g->tv->slot[side_no]))) == NULL ||
	    trace_traceno_acq(side) != side_no || trace_root_acq(side) != rootno ||
	    trace_nextroot_acq(side) != 0 || trace_nchild_acq(side) != 0 ||
	    la_load64_acq(&side->arm64_generation) == 0)
	  return 0;
	for (probes = 0, slot = trace_arm64_side_graph_hash(side_no);
	     probes < TRACE_ARM64_SIDE_GRAPH_HASH; probes++,
	       slot = (slot+1u) & (TRACE_ARM64_SIDE_GRAPH_HASH-1u)) {
	  if (g->hashkey[slot] == 0) {
	    g->hashkey[slot] = side_no;
	    g->hashindex[slot] = (uint8_t)(i+1u);
	    break;
	  }
	  if (g->hashkey[slot] == side_no) return 0;
	}
	if (probes == TRACE_ARM64_SIDE_GRAPH_HASH) return 0;
	g->member[i] = side_no;
	g->next[i] = trace_nextside_acq(side);
	g->generation[i] = la_load64_acq(&side->arm64_generation);
	side_no = g->next[i];
  }
  if (side_no != 0) return 0;
  return 1;
}

static int trace_arm64_side_graph_path_valid(jit_State *J,
	const TraceArm64SideGraphIndex *g, TraceNo start, TraceNo *direct,
	ExitNo *rootexit)
{
  uint64_t seen = 0;
  TraceNo current = start;
  MSize depth;
  if (direct != NULL) *direct = 0;
  if (rootexit != NULL) *rootexit = 0;
  for (depth = 0; depth < g->count; depth++) {
	int index = trace_arm64_side_graph_find(g, current);
	GCtrace *side;
	const LJArm64SideCertificate *cert;
	IRIns base;
	TraceNo parentno;
	if (index < 0 || (MSize)index >= g->count ||
	    (seen & (UINT64_C(1) << (unsigned)index)) != 0)
	  return 0;
	seen |= UINT64_C(1) << (unsigned)index;
	side = traceref_fromgco_safe(gcref_acq(g->tv->slot[current]));
	if (side == NULL || trace_traceno_acq(side) != current ||
	    trace_root_acq(side) != g->rootno ||
	    la_load64_acq(&side->arm64_generation) != g->generation[index] ||
	    !trace_arm64_side_certificate_local_valid_held(J, side) ||
	    trace_ir_acq(side) == NULL || trace_nins_acq(side) <= REF_BASE ||
	    trace_nins_acq(side) >= REF_DROP)
	  return 0;
	cert = &side->arm64_side_cert;
	base = ir_load_acq(&trace_ir_acq(side)[REF_BASE]);
	parentno = (TraceNo)base.op1;
	if (base.o != IR_BASE || base.t.irt != IRT_PGC ||
	    parentno == 0 || parentno == current ||
	    parentno != cert->parentno || (ExitNo)base.op2 != cert->exitno)
	  return 0;
	if (parentno == g->rootno) {
	  if (direct != NULL) *direct = current;
	  if (rootexit != NULL) *rootexit = cert->exitno;
	  return 1;
	}
	/* Publication prepends each new child to the root-owned list. Thus every
	** parent must occur after its descendant; this is also the order used by
	** one-pass descendant-before-ancestor retirement. */
	{
	  int parent_index = trace_arm64_side_graph_find(g, parentno);
	  if (parent_index <= index) return 0;
	}
	current = parentno;
  }
  return 0;
}

static int trace_arm64_side_graph_revalidate(jit_State *J,
	const TraceArm64SideGraphIndex *g)
{
  TraceNo side_no = g->head;
  MSize i;
  if (tracevec_acq(J) != g->tv ||
	  gcref_acq(g->tv->slot[g->rootno]) != obj2gco(g->root) ||
	  trace_nextside_acq(g->root) != g->head ||
	  trace_nchild_acq(g->root) != g->count)
	return 0;
  for (i = 0; i < g->count; i++) {
	GCtrace *side;
	if (side_no != g->member[i] ||
	    (MSize)side_no >= g->tv->sizetrace ||
	    (side = traceref_fromgco_safe(gcref_acq(g->tv->slot[side_no]))) == NULL ||
	    trace_traceno_acq(side) != side_no ||
	    trace_root_acq(side) != g->rootno ||
	    trace_nextside_acq(side) != g->next[i] ||
	    la_load64_acq(&side->arm64_generation) != g->generation[i])
	  return 0;
	side_no = g->next[i];
  }
  return side_no == 0;
}

/* Search a suffix after the complete list's count/termination was checked.
** Requiring a non-root parent after its child proves publication order. Stop
** at that parent: ordinary deep chains place it immediately after the child.
** This predicate alone is not a complete topology validation. */
static int trace_arm64_side_list_contains(TraceVec *tv, TraceNo rootno,
    TraceNo head, MSize count, TraceNo wanted)
{
  TraceNo current = head;
  MSize i;
  if (tv == NULL || rootno == 0 || wanted == 0 || wanted == rootno ||
      count > tv->sizetrace) return 0;
  for (i = 0; i < count; i++) {
    GCtrace *side;
    if (current == 0 || current == rootno ||
        (MSize)current >= tv->sizetrace ||
        (side = traceref_fromgco_safe(gcref_acq(tv->slot[current]))) == NULL ||
        trace_traceno_acq(side) != current || trace_root_acq(side) != rootno)
      return 0;
    if (current == wanted) return 1;
    current = trace_nextside_acq(side);
  }
  return 0;
}

/* SMR protects body storage while the immutable certificates authenticate
** parent generations. This path also runs before the recorder token is held,
** so it must neither allocate nor use recorder-owned scratch. */
static int trace_arm64_side_graph_large_valid(jit_State *J, GCtrace *root,
    TraceNo rootno, TraceNo head, MSize count, MSize *maxdepthp)
{
  MSize i, maxdepth = 0;
  TraceVec *tv = tracevec_acq(J);
  TraceNo side_no = head;
  if (tv == NULL || root == NULL || rootno == 0 || count == 0 ||
      (MSize)rootno >= tv->sizetrace ||
      count > tv->sizetrace || trace_traceno_acq(root) != rootno ||
      trace_root_acq(root) != 0 ||
      gcref_acq(tv->slot[rootno]) != obj2gco(root) ||
      trace_nchild_acq(root) != count || trace_nextside_acq(root) != head)
    return 0;
  /* First authenticate every member and the exact list length. The second
  ** pass checks parent order, after termination has ruled out list cycles. */
  for (i = 0; i < count; i++) {
    GCtrace *side;
    IRIns base;
    TraceNo nextside, parentno;
    if (side_no == 0 || (MSize)side_no >= tv->sizetrace ||
        (side = traceref_fromgco_safe(gcref_acq(tv->slot[side_no]))) == NULL ||
        trace_traceno_acq(side) != side_no ||
        trace_root_acq(side) != rootno || trace_nchild_acq(side) != 0 ||
        trace_nextroot_acq(side) != 0 ||
        !trace_arm64_side_certificate_local_valid_held(J, side))
      return 0;
    base = ir_load_acq(&trace_ir_acq(side)[REF_BASE]);
    parentno = (TraceNo)base.op1;
    if (base.o != IR_BASE || base.t.irt != IRT_PGC || parentno == 0 ||
        (ExitNo)base.op2 != side->arm64_side_cert.exitno ||
        side->arm64_side_cert.parentno != parentno)
      return 0;
    nextside = trace_nextside_acq(side);
    if (parentno == side_no) return 0;
    if (maxdepthp != NULL) {
      MSize depth = trace_arm64_side_certificate_depth_held(J, side);
      if (depth == 0) return 0;
      if (depth > maxdepth) maxdepth = depth;
    }
    side_no = nextside;
  }
  if (side_no != 0 || tracevec_acq(J) != tv ||
      gcref_acq(tv->slot[rootno]) != obj2gco(root) ||
      trace_nchild_acq(root) != count || trace_nextside_acq(root) != head)
    return 0;
  side_no = head;
  for (i = 0; i < count; i++) {
    GCtrace *side;
    TraceNo nextside, parentno;
    if (side_no == 0 || (MSize)side_no >= tv->sizetrace ||
        (side = traceref_fromgco_safe(gcref_acq(tv->slot[side_no]))) == NULL ||
        trace_traceno_acq(side) != side_no || trace_root_acq(side) != rootno)
      return 0;
    nextside = trace_nextside_acq(side);
    parentno = side->arm64_side_cert.parentno;
    if (parentno != rootno && !trace_arm64_side_list_contains(
          tv, rootno, nextside, count-i-1u, parentno)) return 0;
    side_no = nextside;
  }
  if (side_no != 0 || tracevec_acq(J) != tv ||
      gcref_acq(tv->slot[rootno]) != obj2gco(root) ||
      trace_nchild_acq(root) != count || trace_nextside_acq(root) != head)
    return 0;
  if (maxdepthp != NULL) *maxdepthp = maxdepth;
  return 1;
}

static int trace_arm64_side_graph_valid(jit_State *J, GCtrace *root,
	TraceNo rootno, TraceNo head, MSize count)
{
  TraceArm64SideGraphIndex graph;
  MSize i;
  if (count > TRACE_ARM64_SIDE_GRAPH_MAX)
    return trace_arm64_side_graph_large_valid(J, root, rootno, head, count, NULL);
  if (!trace_arm64_side_graph_capture(
	J, root, rootno, head, count, &graph))
	return 0;
  for (i = 0; i < graph.count; i++) {
	if (!trace_arm64_side_graph_path_valid(
	      J, &graph, graph.member[i], NULL, NULL))
	  return 0;
  }
  return trace_arm64_side_graph_revalidate(J, &graph);
}

#if defined(LJ_TRACE_TEST_HELPERS)
/* Diagnostic maximum depth. Publication only needs validated membership and
** the prospective parent's actual depth, not every sibling's maximum. */
static MSize trace_arm64_side_graph_max_depth(jit_State *J, GCtrace *root,
	TraceNo rootno, TraceNo head, MSize count)
{
  TraceArm64SideGraphIndex graph;
  MSize i, maxdepth = 0;
  if (count > TRACE_ARM64_SIDE_GRAPH_MAX)
    return trace_arm64_side_graph_large_valid(
      J, root, rootno, head, count, &maxdepth) ? maxdepth : 0;
  if (!trace_arm64_side_graph_capture(J, root, rootno, head, count, &graph))
	return 0;
  for (i = 0; i < graph.count; i++) {
	TraceNo current = graph.member[i];
	MSize depth;
	for (depth = 1; depth <= graph.count; depth++) {
	  int index = trace_arm64_side_graph_find(&graph, current);
	  GCtrace *side;
	  TraceNo parentno;
	  if (index < 0 ||
	      (side = traceref_fromgco_safe(
		gcref_acq(graph.tv->slot[current]))) == NULL ||
	      !trace_arm64_side_certificate_local_valid_held(J, side))
		return 0;
	  parentno = side->arm64_side_cert.parentno;
	  if (parentno == rootno)
		break;
	  if (parentno == 0 || parentno == current ||
	      trace_arm64_side_graph_find(&graph, parentno) < 0)
		return 0;
	  current = parentno;
	}
	if (depth > graph.count) return 0;
	if (depth > maxdepth) maxdepth = depth;
  }
  return trace_arm64_side_graph_revalidate(J, &graph) ? maxdepth : 0;
}

#endif

/* Validate the complete topology before descendant-first retirement. */
static int trace_arm64_side_graph_retire_valid(jit_State *J, GCtrace *root,
    TraceNo rootno, TraceNo head, MSize count)
{
  return trace_arm64_side_graph_valid(J, root, rootno, head, count);
}

/* Return whether this side or any source-certified ancestor is scope-pending.
** The caller validates the whole root list first and owns the recorder token,
** so topology cannot change during this walk. */
static int trace_arm64_side_scope_pending_held(jit_State *J,
	GCtrace *root, TraceNo rootno, GCtrace *side, MSize count)
{
  TraceVec *tv = tracevec_acq(J);
  TraceNo currentno;
  GCtrace *current = side;
  MSize depth;
  if (tv == NULL || root == NULL || side == NULL || rootno == 0 ||
	  count == 0 || trace_traceno_acq(root) != rootno ||
	  trace_traceno_acq(side) == 0 || trace_root_acq(side) != rootno)
	return -1;
  if (trace_scope_pending_acq(root)) return 1;
  currentno = trace_traceno_acq(side);
  for (depth = 0; depth < count; depth++) {
	TraceNo parentno;
	if (trace_traceno_acq(current) != currentno ||
	    trace_root_acq(current) != rootno ||
	    !trace_arm64_side_certificate_sealed_valid_held(J, current))
	  return -1;
	if (trace_scope_pending_acq(current)) return 1;
	parentno = current->arm64_side_cert.parentno;
	if (parentno == rootno) return 0;
	if (parentno == 0 || parentno == currentno ||
	    (MSize)parentno >= tv->sizetrace)
	  return -1;
	current = traceref_fromgco_safe(gcref_acq(tv->slot[parentno]));
	if (current == NULL) return -1;
	currentno = parentno;
  }
  return -1;
}

static int trace_arm64_side_graph_direct_ancestor(jit_State *J,
	GCtrace *root, TraceNo rootno, TraceNo head, MSize count,
	TraceNo start, TraceNo *direct, ExitNo *rootexit)
{
  TraceArm64SideGraphIndex graph;
  TraceVec *tv;
  GCtrace *side;
  IRIns base;
  if (direct != NULL) *direct = 0;
  if (rootexit != NULL) *rootexit = 0;
  if (J == NULL || root == NULL || rootno == 0 || start == 0 ||
	  direct == NULL || rootexit == NULL ||
	  (tv = tracevec_acq(J)) == NULL || (MSize)start >= tv->sizetrace ||
	  (side = traceref_fromgco_safe(gcref_acq(tv->slot[start]))) == NULL ||
	  trace_traceno_acq(side) != start || trace_root_acq(side) != rootno ||
	  !trace_arm64_side_certificate_valid_held(J, side))
	return 0;
  base = ir_load_acq(&trace_ir_acq(side)[REF_BASE]);
  if (base.o != IR_BASE || base.t.irt != IRT_PGC ||
	  (TraceNo)base.op1 != side->arm64_side_cert.parentno ||
	  (ExitNo)base.op2 != side->arm64_side_cert.exitno)
	return 0;
  /* Direct root children need no indexed ancestry copy. This keeps direct
  ** side recording available even when the root owns a wide shallow list. */
  if ((TraceNo)base.op1 == rootno) {
	*direct = start;
	*rootexit = side->arm64_side_cert.exitno;
	return 1;
  }
  if (count > TRACE_ARM64_SIDE_GRAPH_MAX) {
    MSize depth;
    TraceNo currentno = start;
    if (!trace_arm64_side_graph_large_valid(J, root, rootno, head, count, NULL) ||
        !trace_arm64_side_list_contains(tv, rootno, head, count, start))
      return 0;
    for (depth = 0; depth < count; depth++) {
      TraceNo parentno = side->arm64_side_cert.parentno;
      if (!trace_arm64_side_certificate_valid_held(J, side)) return 0;
      if (parentno == rootno) {
        *direct = currentno;
        *rootexit = side->arm64_side_cert.exitno;
        return tracevec_acq(J) == tv && trace_nchild_acq(root) == count &&
          trace_nextside_acq(root) == head;
      }
      if (parentno == 0 || parentno == currentno ||
          (MSize)parentno >= tv->sizetrace) return 0;
      side = traceref_fromgco_safe(gcref_acq(tv->slot[parentno]));
      if (!side || trace_traceno_acq(side) != parentno ||
          trace_root_acq(side) != rootno) return 0;
      currentno = parentno;
    }
    return 0;
  }
  return trace_arm64_side_graph_capture(J, root, rootno, head, count, &graph) &&
	trace_arm64_side_graph_path_valid(
	  J, &graph, start, direct, rootexit) &&
	trace_arm64_side_graph_revalidate(J, &graph);
}

static int trace_arm64_side_graph_has_ancestor(
	const TraceArm64SideGraphIndex *g, TraceNo start, TraceNo wanted)
{
  TraceNo current = start;
  MSize depth;
  for (depth = 0; depth < g->count; depth++) {
	int index = trace_arm64_side_graph_find(g, current);
	GCtrace *side;
	TraceNo parentno;
	if (index < 0 || (MSize)index >= g->count ||
	    (side = traceref_fromgco_safe(gcref_acq(g->tv->slot[current]))) == NULL)
	  return 0;
	parentno = side->arm64_side_cert.parentno;
	if (parentno == wanted) return 1;
	if (parentno == g->rootno) return 0;
	current = parentno;
  }
  return 0;
}

/* Larger roots use the advertised child count without a fixed-size scratch
** index. A sealed source certificate authenticates each parent edge. */
static int trace_arm64_side_chain_has_ancestor(jit_State *J, TraceNo rootno,
	TraceNo start, TraceNo wanted, MSize bound)
{
  TraceVec *tv = tracevec_acq(J);
  TraceNo current = start;
  MSize depth;
  if (tv == NULL || rootno == 0 || start == 0 || wanted == 0)
	return -1;
  for (depth = 0; depth < bound; depth++) {
	GCtrace *side;
	TraceNo parentno;
	if ((MSize)current >= tv->sizetrace ||
	    (side = traceref_fromgco_safe(gcref_acq(tv->slot[current]))) == NULL ||
	    trace_traceno_acq(side) != current || trace_root_acq(side) != rootno ||
	    !trace_arm64_side_certificate_local_valid_held(J, side))
	  return -1;
	parentno = side->arm64_side_cert.parentno;
	if (parentno == wanted) return 1;
	if (parentno == rootno) return 0;
	if (parentno == 0 || parentno == current ||
	    (MSize)parentno >= tv->sizetrace)
	  return -1;
	current = parentno;
  }
  return -1;
}

/* Capture one selected root snapshot without deriving pointers until all
** advertised counts needed for that derivation have been bounded. */
static int trace_arm64_first_side_view_acq_mode(jit_State *J, TraceNo parent,
    ExitNo exitno, TraceArm64FirstSideLoopView *v, int allow_published_child)
{
  TraceVec *tv;
  GCtrace *T;
  GCtrace *sidechild = NULL;
  TraceNo side_no;
  MSize side_i;
  int selected_child_found = 0;
  int side_graph_checked = 0;
  SnapShot *selected;
  MSize maxsnapmap;
  BCOp rootop;
  uint32_t expected_admission;
  uintptr_t mcodep, bodyend, fallbackp, gatesz;
  const MSize footer = 1u + LJ_FR2;

  memset(v, 0, sizeof(*v));
  tv = J ? tracevec_acq(J) : NULL;
  if (tv == NULL || parent == 0 || (MSize)parent >= tv->sizetrace ||
      (MSize)parent >= trace_sizetrace_acq(J))
    return 0;
  T = traceref_fromgco_safe(gcref_acq(tv->slot[parent]));
  if (!trace_runnable_acq(T, parent))
    return 0;

  v->tracev = tv;
  v->parent = T;
  v->rootbody = T;
  v->exitno = exitno;
  v->retire_epoch = la_load64_acq(&T->retire_epoch);
  v->traceno = trace_traceno_acq(T);
  v->root = trace_root_acq(T);
  v->rootno = parent;
  v->link = trace_link_acq(T);
  v->nextroot = trace_nextroot_acq(T);
  v->nextside = trace_nextside_acq(T);
  v->nchild = trace_nchild_acq(T);
  v->linktype = trace_linktype_acq(T);
  v->admission = trace_arm64_admission_acq(T);
  v->parent_admission = v->admission;
  v->root_generation = la_load64_acq(&T->arm64_generation);
  v->flags = la_load8_acq(&T->unused1);
  v->sinktags = T->sinktags;
  v->startpt = trace_startptgco_acq(T);
  v->startpc = trace_startpc_acq(T);
  v->startins = trace_startins_acq(T);
  rootop = bc_op(v->startins);
  expected_admission = rootop == BC_FORL ?
	(v->admission == TRACE_ARM64_INT_FORL_ADMITTED ||
	 v->admission == (TRACE_ARM64_NUM_FORL_ADMITTED|
			   TRACE_ARM64_NUM_FORL_ASCENDING) ||
	 v->admission == (TRACE_ARM64_NUM_FORL_ADMITTED|
			   TRACE_ARM64_NUM_FORL_DESCENDING) ? v->admission : 0) :
	TRACE_ARM64_INT_LOOP_ADMITTED;
  v->ir = trace_ir_acq(T);
  v->nins = trace_nins_acq(T);
  v->nk = trace_nk_acq(T);
  v->snap = trace_snap_acq(T);
  v->snapmap = trace_snapmap_acq(T);
  v->mcode = trace_mcode_acq(T);
  v->rootmcode = v->mcode;
  v->exittab = trace_exittab_acq(T);
  v->exitstub = trace_exitstub_acq(T);
  v->szmcode = trace_szmcode_acq(T);
  v->mcloop = trace_mcloop_acq(T);
  v->topslot = trace_topslot_acq(T);
  v->spadjust = trace_spadjust_acq(T);
  v->nsnap = trace_nsnap_acq(T);
  v->nsnapmap = trace_nsnapmap_acq(T);
#if LJ_ABI_PAUTH
  v->mcauth_bits = trace_arm64_first_side_function_bits(trace_mcauth_acq(T));
#endif

  maxsnapmap = (MSize)LJ_MAX_JSLOTS + (MSize)LJ_STACK_EXTRA + 32u;
  /* Keep the parent restricted to a certified scalar root loop. Every listed
  ** child is checked against this root generation and its own selected exit. */
  if (v->retire_epoch != 0 || v->traceno != parent || v->root != 0 ||
      (rootop != BC_LOOP && rootop != BC_FORL) ||
      v->link != parent || v->linktype != LJ_TRLINK_LOOP ||
      ((v->nchild == 0) != (v->nextside == 0)) ||
      (v->nchild != 0 && (!allow_published_child ||
	v->nchild > tv->sizetrace || (MSize)v->nextside >= tv->sizetrace)) ||
      expected_admission == 0 ||
      v->admission != expected_admission ||
      (v->flags & TRACE_EXITTAB_MCODE) != 0 ||
      (v->flags & TRACE_ENTRY_GATED) != 0 ||
      v->startpt == NULL || !checkptrGC(v->startpt) ||
      v->startpt->gch.gct != (uint32_t)~LJ_TPROTO ||
      v->startpc == NULL ||
      !((rootop == BC_FORL && trace_root_entry_loop_geometry(
	(uint32_t)BC_JFORL, gco2pt(v->startpt), v->startpc, v->startins)) ||
	(rootop == BC_LOOP && trace_root_entry_loop_geometry(
	(uint32_t)BC_JLOOP, gco2pt(v->startpt), v->startpc, v->startins))) ||
      v->ir == NULL || v->nins <= REF_FIRST || v->nins >= REF_DROP ||
      v->nk == 0 || v->nk > REF_TRUE || v->snap == NULL ||
      v->snapmap == NULL || v->mcode == NULL || v->exittab == NULL ||
      v->exitstub == NULL || v->szmcode <= sizeof(MCode) ||
      v->mcloop == 0 || v->mcloop >= v->szmcode ||
      (v->mcloop & (sizeof(MCode)-1u)) != 0 ||
      v->topslot != gco2pt(v->startpt)->framesize ||
      v->topslot > LJ_MAX_JSLOTS ||
      v->spadjust != 0 ||
      v->nsnap == 0 || exitno >= v->nsnap || v->nsnapmap == 0 ||
      v->nsnap > ~(MSize)0/maxsnapmap ||
      v->nsnapmap > v->nsnap*maxsnapmap ||
      ((uintptr_t)(void *)v->exittab & (sizeof(void *)-1u)) != 0 ||
      ((uintptr_t)(void *)v->mcode & (sizeof(MCode)-1u)) != 0 ||
      ((uintptr_t)(void *)v->exitstub & (sizeof(MCode)-1u)) != 0 ||
      (uintptr_t)(void *)v->exitstub <
	(uintptr_t)ARM64_EXIT_FALLBACK_WORDS*sizeof(MCode))
    return 0;

  if (v->admission == (TRACE_ARM64_NUM_FORL_ADMITTED|
		       TRACE_ARM64_NUM_FORL_ASCENDING) ||
      v->admission == (TRACE_ARM64_NUM_FORL_ADMITTED|
		       TRACE_ARM64_NUM_FORL_DESCENDING)) {
    TraceArm64LoopView rootview;
    if (!trace_root_entry_loop_view_acq(T, parent, v->startpc,
		gco2pt(v->startpt), (uint32_t)BC_JFORL, &rootview) ||
	!trace_root_entry_arm64_certificate_valid(&rootview, T) ||
	!trace_arm64_num_forl_literal_step(v->ir, v->nins, v->nk,
		v->startins, v->admission, &v->num_forl_step))
      return 0;
    v->num_forl_valid = 1;
  }

#if LJ_ABI_PAUTH
  {
    ASMFunction expected = lj_ptr_sign(
      ptrauth_nop_cast(ASMFunction, v->mcode), T);
    if (v->mcauth_bits != trace_arm64_first_side_function_bits(expected))
      return 0;
  }
#endif

  mcodep = (uintptr_t)(void *)v->mcode;
  fallbackp = (uintptr_t)(void *)v->exitstub -
    (uintptr_t)ARM64_EXIT_FALLBACK_WORDS*sizeof(MCode);
  gatesz = (uintptr_t)v->nsnap *
    (uintptr_t)ARM64_EXIT_GATE_WORDS*sizeof(MCode);
  if (mcodep > UINTPTR_MAX-(uintptr_t)v->szmcode ||
      (uintptr_t)(void *)v->exitstub > UINTPTR_MAX-gatesz)
    return 0;
  bodyend = mcodep+(uintptr_t)v->szmcode;
  if (bodyend > fallbackp || fallbackp-bodyend > sizeof(MCode))
    return 0;
  v->fallback = (MCode *)(void *)fallbackp;
  v->exittarget_raw =
    la_loadptr_acq((void *const *)&v->exittab[exitno]);
#if LJ_ARM64_JIT_EXIT_TARGET_SLOTS
  v->fallback_encoding =
    trace_exittarget_arm64_encode(J2G(J), v->fallback);
#else
  v->fallback_encoding = (void *)v->fallback;
#endif
  v->exittarget_bits =
    trace_arm64_first_side_pointer_bits(v->exittarget_raw);
  v->fallback_encoding_bits =
    trace_arm64_first_side_pointer_bits(v->fallback_encoding);
  if (v->nchild != 0) {
    side_no = v->nextside;
    for (side_i = 0; side_i < v->nchild; side_i++) {
      IRIns childbase;
      void *expected_child;
      TraceNo immediate_parent;
      GCtrace *mid;
      if (side_no == 0 || side_no == parent ||
          (MSize)side_no >= tv->sizetrace)
        return 0;
      sidechild = traceref_fromgco_safe(gcref_acq(tv->slot[side_no]));
      if (!trace_runnable_acq(sidechild, side_no) ||
          trace_root_acq(sidechild) != parent ||
          !trace_arm64_side_certificate_valid_held(J, sidechild))
        return 0;
      childbase = ir_load_acq(&trace_ir_acq(sidechild)[REF_BASE]);
      if (childbase.o != IR_BASE || childbase.t.irt != IRT_PGC ||
          (TraceNo)childbase.op1 == 0 ||
          (TraceNo)childbase.op1 == side_no ||
          (TraceNo)childbase.op1 >= tv->sizetrace)
        return 0;
      immediate_parent = (TraceNo)childbase.op1;
      mid = traceref_fromgco_safe(
        gcref_acq(tv->slot[immediate_parent]));
      if (mid == NULL || !trace_runnable_acq(mid, immediate_parent) ||
          (ExitNo)childbase.op2 >= trace_nsnap_acq(mid))
        return 0;
      if (immediate_parent == parent) {
        if ((ExitNo)childbase.op2 >= v->nsnap)
          return 0;
      } else {
        IRIns midbase;
        if (immediate_parent == 0 || immediate_parent == side_no ||
            immediate_parent >= tv->sizetrace ||
            trace_root_acq(mid) != parent ||
            !trace_arm64_side_certificate_valid_held(J, mid) ||
            mid->arm64_side_cert.rootno != parent ||
            !trace_arm64_side_certificate_sealed_valid_held(J, mid))
          return 0;
        midbase = ir_load_acq(&trace_ir_acq(mid)[REF_BASE]);
        if (midbase.o != IR_BASE || midbase.t.irt != IRT_PGC)
          return 0;
        if ((TraceNo)midbase.op1 == parent) {
          if (mid->arm64_side_cert.parentno != parent)
            return 0;
          /* The direct-parent fast path validates a shallow allocation list.
          ** Once another descendant is deeper, use the indexed graph proof
          ** for this list too. It establishes this exact parent's membership
          ** through the child's checked edge and validates every ancestry. */
          if (!side_graph_checked &&
              !trace_arm64_root_direct_side_present(
                J, tv, T, parent, immediate_parent)) {
            if (!trace_arm64_side_graph_valid(
                  J, T, parent, v->nextside, v->nchild))
              return 0;
            side_graph_checked = 1;
          }
        } else {
          if (!side_graph_checked &&
              !trace_arm64_side_graph_valid(
                J, T, parent, v->nextside, v->nchild))
            return 0;
          side_graph_checked = 1;
        }
        if (sidechild->arm64_side_cert.parentno != immediate_parent ||
            sidechild->arm64_side_cert.rootno != parent ||
            (ExitNo)childbase.op2 != sidechild->arm64_side_cert.exitno)
          return 0;
      }
      if (immediate_parent == parent &&
          (ExitNo)childbase.op2 == exitno) {
        expected_child = trace_exittarget_arm64_encode(
          J2G(J), trace_mcode_acq(sidechild));
        if (v->exittarget_bits !=
            trace_arm64_first_side_pointer_bits(expected_child))
          return 0;
        selected_child_found = 1;
      }
      side_no = trace_nextside_acq(sidechild);
    }
    if (side_no != 0)
      return 0;
  }
  if ((v->exittarget_bits != v->fallback_encoding_bits) !=
      selected_child_found ||
      trace_nchild_acq(T) != v->nchild ||
      trace_nextside_acq(T) != v->nextside)
    return 0;

  selected = &v->snap[exitno];
  v->mapofs = snap_mapofs_acq(selected);
  v->snapref = snap_ref_acq(selected);
  v->nslots = snap_nslots_acq(selected);
  v->snaptopslot = snap_topslot_acq(selected);
  v->mcofs = snap_mcofs_acq(selected);
  v->nent = snap_nent_acq(selected);
  if (v->mapofs > v->nsnapmap || v->nent > v->nsnapmap-v->mapofs ||
      footer > v->nsnapmap-v->mapofs-v->nent)
    return 0;
  v->nextofs = exitno+1u == v->nsnap ? v->nsnapmap :
    snap_mapofs_acq(&v->snap[exitno+1u]);
  v->footer0 = snapentry_acq(&v->snapmap[v->mapofs+v->nent]);
#if LJ_FR2
  v->footer1 = snapentry_acq(&v->snapmap[v->mapofs+v->nent+1u]);
#endif
  return trace_runnable_acq(T, parent) &&
    tracevec_acq(J) == tv &&
    gcref_acq(tv->slot[parent]) == obj2gco(T);
}

static int trace_arm64_first_side_view_acq(jit_State *J, TraceNo parent,
    ExitNo exitno, TraceArm64FirstSideLoopView *v)
{
  return trace_arm64_first_side_view_acq_mode(J, parent, exitno, v, 1);
}

static int trace_arm64_first_side_view_equal(
    const TraceArm64FirstSideLoopView *a,
    const TraceArm64FirstSideLoopView *b)
{
  return a->tracev == b->tracev && a->parent == b->parent &&
    a->rootbody == b->rootbody && a->rootno == b->rootno &&
    a->root_generation == b->root_generation &&
    a->parent_admission == b->parent_admission &&
    a->startpt == b->startpt && a->startpc == b->startpc &&
    a->startins == b->startins && a->ir == b->ir &&
    a->nins == b->nins && a->nk == b->nk && a->snap == b->snap &&
    a->snapmap == b->snapmap && a->mcode == b->mcode &&
    a->rootmcode == b->rootmcode &&
    a->exittab == b->exittab && a->exitstub == b->exitstub &&
    a->fallback == b->fallback &&
    a->exittarget_raw == b->exittarget_raw &&
    a->fallback_encoding == b->fallback_encoding &&
    a->exittarget_bits == b->exittarget_bits &&
    a->fallback_encoding_bits == b->fallback_encoding_bits &&
    a->szmcode == b->szmcode && a->mcloop == b->mcloop &&
    a->topslot == b->topslot && a->spadjust == b->spadjust &&
    a->nsnap == b->nsnap &&
    a->nsnapmap == b->nsnapmap && a->mapofs == b->mapofs &&
    a->nextofs == b->nextofs && a->snapref == b->snapref &&
    a->nslots == b->nslots && a->snaptopslot == b->snaptopslot &&
    a->mcofs == b->mcofs && a->nent == b->nent &&
    a->footer0 == b->footer0 &&
    a->continuationins == b->continuationins &&
    a->exitno == b->exitno &&
#if LJ_FR2
    a->footer1 == b->footer1 &&
#endif
    a->traceno == b->traceno && a->link == b->link &&
    a->root == b->root && a->nextroot == b->nextroot &&
    a->nextside == b->nextside &&
    a->nchild == b->nchild && a->linktype == b->linktype &&
    a->retire_epoch == b->retire_epoch &&
    a->admission == b->admission && a->flags == b->flags &&
    a->num_forl_valid == b->num_forl_valid &&
    (!a->num_forl_valid || a->num_forl_step == b->num_forl_step) &&
    a->sinktags == b->sinktags
#if LJ_ABI_PAUTH
    && a->mcauth_bits == b->mcauth_bits
#endif
    ;
}

static int trace_arm64_first_side_loop_generation_valid(
    TraceArm64FirstSideLoopView *v, TraceNo parent,
    const BCIns *continuation);

/* Build a recorder-parent view for one root-owned side at bounded ancestry
** depth. The canonical root owns the flattened allocation list, while the
** selected map and exit edge belong to the immediate side parent. */
static int trace_arm64_nested_side_view_acq(jit_State *J, TraceNo parentno,
    ExitNo exitno, const BCIns *continuation,
    TraceArm64FirstSideLoopView *v)
{
  TraceVec *tv;
  GCtrace *parent, *root;
  TraceArm64FirstSideLoopView rootview;
  IRIns base;
  TraceNo rootno, directno;
  ExitNo rootexit;
  MSize maxsnapmap, footer, nent;
  SnapShot *selected;
  uintptr_t mcodep, fallbackp, bodyend, gatesz;
  if (J == NULL || v == NULL || continuation == NULL || parentno == 0)
    return 0;
  tv = tracevec_acq(J);
  if (tv == NULL || (MSize)parentno >= tv->sizetrace ||
      (MSize)parentno >= trace_sizetrace_acq(J))
    return 0;
  parent = traceref_fromgco_safe(gcref_acq(tv->slot[parentno]));
  if (!trace_runnable_acq(parent, parentno))
    return 0;
  rootno = trace_root_acq(parent);
  if (rootno == 0 || rootno == parentno || (MSize)rootno >= tv->sizetrace)
    return 0;
  root = traceref_fromgco_safe(gcref_acq(tv->slot[rootno]));
  if (!trace_runnable_acq(root, rootno) || trace_root_acq(root) != 0)
    return 0;
  base = ir_load_acq(&trace_ir_acq(parent)[REF_BASE]);
  if (base.o != IR_BASE || base.t.irt != IRT_PGC ||
      (TraceNo)base.op1 != parent->arm64_side_cert.parentno ||
      (ExitNo)base.op2 != parent->arm64_side_cert.exitno ||
      !trace_arm64_side_certificate_valid_held(J, parent) ||
      !trace_arm64_side_graph_direct_ancestor(J, root, rootno,
        trace_nextside_acq(root), trace_nchild_acq(root), parentno,
        &directno, &rootexit))
    return 0;
  if (!trace_arm64_first_side_view_acq_mode(
        J, rootno, rootexit, &rootview, 1) ||
      rootview.parent != root || rootview.root_generation == 0) {
    return 0;
  }
  if (directno == 0 ||
      !trace_arm64_side_certificate_valid_held(J, parent)) {
    return 0;
  }
  memset(v, 0, sizeof(*v));
  v->tracev = tv;
  v->parent = parent;
  v->rootbody = root;
  v->startpt = rootview.startpt;
  v->startpc = rootview.startpc;
  v->startins = rootview.startins;
  v->ir = trace_ir_acq(parent);
  v->nins = trace_nins_acq(parent);
  v->nk = trace_nk_acq(parent);
  v->snap = trace_snap_acq(parent);
  v->snapmap = trace_snapmap_acq(parent);
  v->mcode = trace_mcode_acq(parent);
  v->rootmcode = rootview.mcode;
  v->exittab = trace_exittab_acq(parent);
  v->exitstub = trace_exitstub_acq(parent);
  v->szmcode = trace_szmcode_acq(parent);
  v->mcloop = trace_mcloop_acq(parent);
  v->topslot = trace_topslot_acq(parent);
  v->spadjust = trace_spadjust_acq(parent);
  v->nsnap = trace_nsnap_acq(parent);
  v->nsnapmap = trace_nsnapmap_acq(parent);
  v->traceno = parentno;
  v->root = rootno;
  v->rootno = rootno;
  v->link = trace_link_acq(parent);
  v->nextroot = trace_nextroot_acq(parent);
  v->nextside = rootview.nextside;
  v->nchild = rootview.nchild;
  v->linktype = trace_linktype_acq(parent);
  v->retire_epoch = la_load64_acq(&parent->retire_epoch);
  v->root_generation = rootview.root_generation;
  v->admission = rootview.admission;
  v->parent_admission = trace_arm64_admission_acq(parent);
  v->num_forl_step = rootview.num_forl_step;
  v->num_forl_valid = rootview.num_forl_valid;
  v->flags = la_load8_acq(&parent->unused1);
  v->sinktags = parent->sinktags;
  v->exitno = exitno;
  footer = 1u+LJ_FR2;
  maxsnapmap = (MSize)LJ_MAX_JSLOTS+(MSize)LJ_STACK_EXTRA+32u;
  if (v->retire_epoch != 0 || v->traceno != parentno ||
      v->root != rootno || v->parent_admission != TRACE_ARM64_INT_SIDE_ADMITTED ||
      v->flags != 0 || v->spadjust != 0 || v->topslot != rootview.topslot ||
      v->startpt != trace_startptgco_acq(parent) ||
      v->nins <= REF_FIRST || v->nins >= REF_DROP || v->nk == 0 ||
      v->nk > REF_TRUE || v->snap == NULL || v->snapmap == NULL ||
      v->mcode == NULL || v->exittab == NULL || v->exitstub == NULL ||
      v->nsnap == 0 || exitno >= v->nsnap || v->nsnapmap == 0 ||
      v->nsnap > ~(MSize)0/maxsnapmap ||
      v->nsnapmap > v->nsnap*maxsnapmap ||
      v->szmcode <= sizeof(MCode) ||
      ((uintptr_t)(void *)v->mcode & (sizeof(MCode)-1u)) != 0 ||
      ((uintptr_t)(void *)v->exittab & (sizeof(void *)-1u)) != 0 ||
      ((uintptr_t)(void *)v->exitstub & (sizeof(MCode)-1u)) != 0 ||
      (uintptr_t)(void *)v->exitstub <
	(uintptr_t)ARM64_EXIT_FALLBACK_WORDS*sizeof(MCode)) {
    return 0;
  }
  mcodep = (uintptr_t)(void *)v->mcode;
  fallbackp = (uintptr_t)(void *)v->exitstub -
    (uintptr_t)ARM64_EXIT_FALLBACK_WORDS*sizeof(MCode);
  gatesz = (uintptr_t)v->nsnap *
    (uintptr_t)ARM64_EXIT_GATE_WORDS*sizeof(MCode);
  if (mcodep > UINTPTR_MAX-(uintptr_t)v->szmcode ||
      (uintptr_t)(void *)v->exitstub > UINTPTR_MAX-gatesz)
    return 0;
  bodyend = mcodep+(uintptr_t)v->szmcode;
  if (bodyend > fallbackp || fallbackp-bodyend > sizeof(MCode))
    return 0;
  v->fallback = (MCode *)(void *)fallbackp;
  v->exittarget_raw =
    la_loadptr_acq((void *const *)&v->exittab[exitno]);
#if LJ_ARM64_JIT_EXIT_TARGET_SLOTS
  v->fallback_encoding = trace_exittarget_arm64_encode(J2G(J), v->fallback);
#else
  v->fallback_encoding = (void *)v->fallback;
#endif
  v->exittarget_bits =
    trace_arm64_first_side_pointer_bits(v->exittarget_raw);
  v->fallback_encoding_bits =
    trace_arm64_first_side_pointer_bits(v->fallback_encoding);
  /* A nested side is published only onto an unused parent exit. The root
  ** allocation list is separately checked below through rootview. */
  if (v->exittarget_bits != v->fallback_encoding_bits)
    return 0;
  selected = &v->snap[exitno];
  v->mapofs = snap_mapofs_acq(selected);
  v->snapref = snap_ref_acq(selected);
  v->nslots = snap_nslots_acq(selected);
  v->snaptopslot = snap_topslot_acq(selected);
  v->mcofs = snap_mcofs_acq(selected);
  v->nent = nent = snap_nent_acq(selected);
  if (nent > maxsnapmap || v->mapofs > v->nsnapmap ||
      nent > v->nsnapmap-v->mapofs ||
      footer > v->nsnapmap-v->mapofs-nent)
    return 0;
  v->nextofs = exitno+1u == v->nsnap ? v->nsnapmap :
    snap_mapofs_acq(&v->snap[exitno+1u]);
  v->footer0 = snapentry_acq(&v->snapmap[v->mapofs+nent]);
#if LJ_FR2
  v->footer1 = snapentry_acq(&v->snapmap[v->mapofs+nent+1u]);
#endif
  v->continuationins = rootview.continuationins;
  if (!trace_arm64_first_side_snapshot_valid(v, continuation, &rootview,
	      0, 0, 0) ||
      !trace_arm64_nested_cell_snapshot_valid(v, &rootview)) {
    return 0;
  }
  if (!trace_arm64_first_side_loop_generation_valid(v, rootno, continuation))
    return 0;
  return
    trace_runnable_acq(parent, parentno) && trace_runnable_acq(root, rootno) &&
    tracevec_acq(J) == tv &&
    gcref_acq(tv->slot[parentno]) == obj2gco(parent) &&
    gcref_acq(tv->slot[rootno]) == obj2gco(root);
}

#if defined(LJ_TRACE_TEST_HELPERS)
/* Positive plus private-map/source corruptions for the bounded nested-cell
** snapshot predicate. Bits 0..3 report the valid parent map, rejected
** NORESTORE cell identity, rejected mapped P32 source, and accepted private
** map with the original mapped IR source. */
uint32_t lj_trace_test_arm64_nested_cell_snapshot_contract(
    jit_State *J, TraceNo parentno)
{
  TraceArm64FirstSideLoopView view, bad;
  GCtrace *parent;
  TraceVec *tv;
  SnapShot *snaps;
  SnapEntry *snapmap;
  MSize nsnap, nsnapmap, exitno, i;
  uint32_t result = 0;
  if (J == NULL || parentno == 0 || (tv = tracevec_acq(J)) == NULL ||
      (MSize)parentno >= tv->sizetrace ||
      (parent = traceref_safe(J, parentno)) == NULL ||
      (nsnap = trace_nsnap_acq(parent)) == 0 ||
      (snaps = trace_snap_acq(parent)) == NULL ||
      (snapmap = trace_snapmap_acq(parent)) == NULL)
    return 0;
  nsnapmap = trace_nsnapmap_acq(parent);
  memset(&view, 0, sizeof(view));
  view.startpt = trace_startptgco_acq(parent);
  view.ir = trace_ir_acq(parent);
  view.nins = trace_nins_acq(parent);
  view.nk = trace_nk_acq(parent);
  view.snap = snaps;
  view.snapmap = snapmap;
  view.nsnap = nsnap;
  view.nsnapmap = nsnapmap;
  view.startins = trace_startins_acq(parent);
  view.topslot = trace_topslot_acq(parent);
  if (view.startpt == NULL || view.ir == NULL ||
      !proto_cellops(gco2pt(view.startpt)))
    return 0;
  for (exitno = 0; exitno < nsnap; exitno++) {
    MSize ofs = snap_mapofs_acq(&snaps[exitno]);
    MSize nent = snap_nent_acq(&snaps[exitno]);
    if (ofs > nsnapmap || nent > nsnapmap-ofs ||
        1u+LJ_FR2 > nsnapmap-ofs-nent)
      return 0;
    view.exitno = (ExitNo)exitno;
    view.snapref = snap_ref_acq(&snaps[exitno]);
    view.mapofs = ofs;
    view.nent = nent;
    view.nslots = snap_nslots_acq(&snaps[exitno]);
    view.snaptopslot = snap_topslot_acq(&snaps[exitno]);
    if (!trace_arm64_nested_cell_snapshot_valid(&view, NULL))
      continue;
    if (nent > LJ_MAX_JSLOTS || view.nins >= REF_DROP) continue;
    for (i = 0; i < nent; i++) {
      SnapEntry sn = snapentry_acq(&snapmap[ofs+i]);
      MSize slot = snap_slot(sn);
      IRRef ref = snap_ref(sn);
      SnapEntry copy[LJ_MAX_JSLOTS];
      IRIns p32source;
      if ((sn & UINT32_C(0x00ff0000)) != 0 ||
          slot < 1u+LJ_FR2 || slot >= view.topslot ||
          ref < REF_FIRST || ref >= view.nins)
        continue;
      result |= 1u;
      memcpy(copy, &snapmap[ofs], nent*sizeof(*copy));
      bad = view;
      bad.snapmap = copy;
      bad.mapofs = 0;
      copy[i] |= SNAP_NORESTORE;
      if (!trace_arm64_nested_cell_snapshot_valid(&bad, NULL))
        result |= 2u;
      {
        SnapEntry p32map[1];
        IRIns *ircopy = (IRIns *)calloc(ref+1u, sizeof(*ircopy));
        TraceArm64FirstSideLoopView p32view = view;
        if (ircopy == NULL) continue;
        p32map[0] = sn;
        memset(&p32source, 0, sizeof(p32source));
        p32source.o = IR_SLOAD;
        p32source.t.irt = IRT_P32;
        ircopy[ref] = p32source;
        p32view.ir = ircopy;
        p32view.nins = ref+1u;
        p32view.snapmap = p32map;
        p32view.mapofs = 0;
        p32view.nent = 1;
        p32view.nsnapmap = 1;
        p32view.topslot = slot+1u;
        ircopy[ref] = ir_load_acq(&view.ir[ref]);
        if (trace_arm64_nested_cell_snapshot_valid(&p32view, NULL)) {
          result |= 8u;
          memset(&p32source, 0, sizeof(p32source));
          p32source.o = IR_SLOAD;
          p32source.t.irt = IRT_P32;
          ircopy[ref] = p32source;
          if (!trace_arm64_nested_cell_snapshot_valid(&p32view, NULL))
            result |= 4u;
        }
        free(ircopy);
      }
      if (result == 15u) return result;
    }
  }
  return result;
}
#endif

static int trace_arm64_side_parent_metadata_view_valid(jit_State *J,
    TraceNo parent, ExitNo exitno, const BCIns *pc, GCproto **ptp,
    TraceArm64FirstSideLoopView *viewp)
{
  TraceArm64FirstSideLoopView first, second;
  if (J == NULL || parent == 0 || pc == NULL ||
      !trace_arm64_nested_side_view_acq(J, parent, exitno, pc, &first) ||
      !trace_arm64_nested_side_view_acq(J, parent, exitno, pc, &second) ||
      !trace_arm64_first_side_view_equal(&first, &second))
    return 0;
  if (ptp) *ptp = gco2pt(first.startpt);
  if (viewp) *viewp = second;
  return 1;
}

static int trace_arm64_loop_generation_valid(GCproto *pt,
    const BCIns *startpc, BCIns startins, TraceNo parent,
    const BCIns *continuation, BCIns *continuationinsp)
{
  const BCIns *bc = proto_bc(pt);
  BCPos startpos;
  int64_t endpos, target;
  const BCIns *backpc;
  BCIns expected, live1, live2, back1, back2, shadow1, shadow2;
  BCIns continuation1, continuation2;
  BCPos continuationpos;

  if (!trace_pc_in_proto_range(startpc, bc, pt->sizebc) ||
      !trace_pc_in_proto_range(continuation, bc, pt->sizebc))
    return 0;
  startpos = proto_bcpos(pt, startpc);
  continuationpos = proto_bcpos(pt, continuation);
  if (bc_op(startins) == BC_FORL) {
    int64_t bodypos = (int64_t)startpos+1+(int64_t)bc_j(startins);
    int64_t foripos = bodypos-1;
    BCIns fori1, fori2;
    if (bc_j(startins) >= 0 || bodypos <= 0 || bodypos > (int64_t)startpos ||
	foripos < 0 || foripos >= (int64_t)pt->sizebc ||
	(MSize)bc_a(startins)+FORL_EXT >= (MSize)pt->framesize ||
	(int64_t)continuationpos < bodypos ||
	(int64_t)continuationpos >= (int64_t)startpos)
      return 0;
    live1 = (BCIns)la_load32_acq((const uint32_t *)startpc);
    fori1 = (BCIns)la_load32_acq((const uint32_t *)&bc[(BCPos)foripos]);
    shadow1 = proto_jit_startins_acq(pt, startpc);
    continuation1 = (BCIns)la_load32_acq((const uint32_t *)continuation);
    expected = BCINS_AD(BC_JFORL, bc_a(startins), parent);
    if (live1 != expected || shadow1 != startins ||
	bc_op(fori1) != BC_FORI || bc_a(fori1) != bc_a(startins) ||
	bc_j(fori1) <= 0 || foripos+1+(int64_t)bc_j(fori1) !=
	(int64_t)startpos+1)
      return 0;
    live2 = (BCIns)la_load32_acq((const uint32_t *)startpc);
    fori2 = (BCIns)la_load32_acq((const uint32_t *)&bc[(BCPos)foripos]);
    shadow2 = proto_jit_startins_acq(pt, startpc);
    continuation2 = (BCIns)la_load32_acq((const uint32_t *)continuation);
    if (live2 != live1 || fori2 != fori1 || shadow2 != shadow1 ||
	continuation1 != continuation2)
      return 0;
    if (continuationinsp)
      *continuationinsp = continuation2;
    return 1;
  }
  if (bc_op(startins) != BC_LOOP || bc_j(startins) <= 0 ||
      (MSize)bc_a(startins) > (MSize)pt->framesize)
    return 0;
  endpos = (int64_t)startpos + (int64_t)bc_j(startins);
  if (endpos < 0 || endpos >= (int64_t)pt->sizebc)
    return 0;
  backpc = &bc[(BCPos)endpos];
  /* A side continuation may start in the condition/setup prefix before the
  ** native loop body, but never before the validated bytecode backedge target
  ** or at or after the loop's backward-jump instruction. */
  continuation1 = (BCIns)la_load32_acq((const uint32_t *)continuation);
  live1 = (BCIns)la_load32_acq((const uint32_t *)startpc);
  back1 = (BCIns)la_load32_acq((const uint32_t *)backpc);
  shadow1 = proto_jit_startins_acq(pt, startpc);
  expected = BCINS_AD(BC_JLOOP, bc_a(startins), parent);
  target = endpos + 1 + (int64_t)bc_j(back1);
  if (live1 != expected || shadow1 != startins || bc_op(back1) != BC_JMP ||
      bc_j(back1) >= 0 || target < 0 || target > (int64_t)startpos ||
      target >= (int64_t)pt->sizebc ||
      (int64_t)continuationpos < target ||
      (int64_t)continuationpos >= endpos)
    return 0;
  live2 = (BCIns)la_load32_acq((const uint32_t *)startpc);
  back2 = (BCIns)la_load32_acq((const uint32_t *)backpc);
  shadow2 = proto_jit_startins_acq(pt, startpc);
  continuation2 = (BCIns)la_load32_acq((const uint32_t *)continuation);
  if (live2 != live1 || back2 != back1 || shadow2 != shadow1 ||
      continuation2 != continuation1)
    return 0;
  if (continuationinsp)
    *continuationinsp = continuation2;
  return 1;
}

static int trace_arm64_first_side_loop_generation_valid(
    TraceArm64FirstSideLoopView *v, TraceNo parent,
    const BCIns *continuation)
{
  GCproto *pt = gco2pt(v->startpt);
  if (bc_op(v->startins) == BC_FORL) {
	MSize header, start, end;
	const BCIns *bc = proto_bc(pt);
	BCIns expected, live1, live2, fori1, fori2, shadow1, shadow2;
	BCIns cont1, cont2;
	BCPos pos;
	if (!trace_arm64_root_loop_interval(pt, v->startpc, v->startins,
	      &header, &start, &end) ||
	    !trace_pc_in_proto_range(continuation, bc, pt->sizebc))
	  return 0;
	pos = proto_bcpos(pt, v->startpc);
	if (proto_bcpos(pt, continuation) < start ||
	    proto_bcpos(pt, continuation) >= end)
	  return 0;
	expected = BCINS_AD(BC_JFORL, bc_a(v->startins), parent);
	live1 = (BCIns)la_load32_acq((const uint32_t *)v->startpc);
	fori1 = (BCIns)la_load32_acq((const uint32_t *)&bc[header]);
	shadow1 = proto_jit_startins_acq(pt, v->startpc);
	cont1 = (BCIns)la_load32_acq((const uint32_t *)continuation);
	if (live1 != expected || shadow1 != v->startins ||
	    bc_op(fori1) != BC_FORI || bc_a(fori1) != bc_a(v->startins) ||
	    bc_j(fori1) <= 0 ||
	    (int64_t)header+1+(int64_t)bc_j(fori1) != (int64_t)pos+1)
	  return 0;
	live2 = (BCIns)la_load32_acq((const uint32_t *)v->startpc);
	fori2 = (BCIns)la_load32_acq((const uint32_t *)&bc[header]);
	shadow2 = proto_jit_startins_acq(pt, v->startpc);
	cont2 = (BCIns)la_load32_acq((const uint32_t *)continuation);
	if (live2 != live1 || fori2 != fori1 || shadow2 != shadow1 ||
	    cont1 != cont2)
	  return 0;
	v->continuationins = cont2;
	return 1;
  }
  if (!trace_arm64_loop_generation_valid(gco2pt(v->startpt), v->startpc,
	 v->startins, parent, continuation, &v->continuationins))
    return 0;
  return 1;
}

static int trace_arm64_first_side_child_frame_valid(jit_State *J,
    lua_State *L, GCproto *rootpt, GCfunc *fn, const BCIns *pc,
    const BCIns *snapshotpc, TraceNo parent, ExitNo exitno,
    const TraceArm64FirstSideLoopView *view, const BCIns **callpcp,
    MSize *childbasep, MSize *childtopp, MSize *basebytep,
    GCproto **childptp);

/* Confirm a literal reference is a constant head, not a payload word. */
static int trace_arm64_first_side_constant_head(
    const TraceArm64FirstSideLoopView *view, IRRef target, IROp expected)
{
  IRRef ref;
  if (view == NULL || view->ir == NULL || view->nk == 0 ||
      view->nk > REF_TRUE || view->nins <= REF_FIRST ||
      target < view->nk || target >= REF_TRUE || target >= view->nins)
    return 0;
  for (ref = view->nk; ref < REF_TRUE && ref < view->nins; ref++) {
    IRIns value = ir_load_acq(&view->ir[ref]);
    int paired = value.o == IR_KNUM || value.o == IR_KINT64 ||
	(LJ_GC64 && (value.o == IR_KGC || value.o == IR_KPTR ||
	             value.o == IR_KKPTR));
    if (paired && (ref+1u >= REF_TRUE || ref+1u >= view->nins ||
	   ref+1u == target))
      return 0;
    if (ref == target) {
      return value.o == expected;
    }
    if (paired)
      ref++;
  }
  return 0;
}

#if defined(LJ_TRACE_TEST_HELPERS)
int lj_trace_test_arm64_first_side_constant_head(const IRIns *ir,
    IRRef nins, IRRef nk, IRRef target, IROp expected)
{
  TraceArm64FirstSideLoopView view;
  memset(&view, 0, sizeof(view));
  view.ir = (IRIns *)(void *)ir;
  view.nins = nins;
  view.nk = nk;
  return trace_arm64_first_side_constant_head(&view, target, expected);
}
#endif

/* Validate the exact frame marker consumed by the child-frame proof. */
static int trace_arm64_first_side_frame_marker_valid(
    const TraceArm64FirstSideLoopView *view, SnapEntry sn, MSize frameslot,
    uint64_t framebits)
{
  IRRef ref = snap_ref(sn);
  IRIns payload;
  if ((sn & SNAP_FRAME) == 0 ||
      sn == SNAP(1, SNAP_FRAME|SNAP_NORESTORE, REF_NIL) ||
      snap_slot(sn) != frameslot ||
      (sn & UINT32_C(0x00ff0000)) != SNAP_FRAME || !irref_isk(ref) ||
      !trace_arm64_first_side_constant_head(view, ref, IR_KNUM) ||
      ref+1u >= view->nins || ref+1u >= REF_TRUE)
    return 0;
  payload = ir_load_acq(&view->ir[ref+1u]);
  return payload.tv.u64 == framebits;
}

#if defined(LJ_TRACE_TEST_HELPERS)
int lj_trace_test_arm64_first_side_frame_marker(const IRIns *ir,
    IRRef nins, IRRef nk, IRRef ref, BCReg markerslot, BCReg frameslot,
    uint64_t framebits)
{
  TraceArm64FirstSideLoopView view;
  memset(&view, 0, sizeof(view));
  view.ir = (IRIns *)(void *)ir;
  view.nins = nins;
  view.nk = nk;
  return trace_arm64_first_side_frame_marker_valid(
    &view, SNAP(markerslot, SNAP_FRAME, ref), frameslot, framebits);
}
#endif

/* Recover a child closure after its physical frame has returned. The parent
** trace must contain the exact rooted-upvalue read and function identity
** guard, and the source CALL target must still be defined by that same UGET.
** This certificate is only for the recorded child/root transition; it does
** not authorize a cross-prototype trace by itself. */
static int trace_arm64_first_side_guarded_call_valid(
    const TraceArm64FirstSideLoopView *view, GCproto *rootpt,
    const BCIns *callpc, GCfunc *childfn)
{
  GCtrace *T;
  BCIns call;
  BCReg target;
  MSize callpos, ugetpos, uv, pos;
  IRRef r;
  int found = 0;
  if (view == NULL || (T = view->parent) == NULL || rootpt == NULL ||
      childfn == NULL || !isluafunc(childfn) || view->ir == NULL ||
      view->nins <= REF_FIRST || callpc == NULL ||
      trace_startptgco_acq(T) != obj2gco(rootpt) ||
      !trace_pc_in_proto_range(callpc, proto_bc(rootpt), rootpt->sizebc))
    return 0;
  call = (BCIns)la_load32_acq((const uint32_t *)callpc);
  if (bc_op(call) != BC_CALL || bc_b(call) != 2u || bc_c(call) != 2u ||
      funcproto(childfn)->numparams > (MSize)bc_c(call)-1u)
    return 0;
  callpos = proto_bcpos(rootpt, callpc);
  target = bc_a(call);
  ugetpos = UINT32_MAX;
  uv = UINT32_MAX;
  /* Find the nearest definition of CALL.A. Only a direct UGET is supported;
  ** calls, open assignments, and base-window writes are ambiguous here. */
  for (pos = callpos; pos > 0; ) {
    BCIns ins;
    BCOp op;
    BCMode mode;
    pos--;
    ins = (BCIns)la_load32_acq((const uint32_t *)&proto_bc(rootpt)[pos]);
    op = bc_op(ins);
    if (op >= BC__MAX)
      return 0;
    mode = bcmode_a(op);
    if (mode == BCMdst && bc_a(ins) == target) {
      if (op != BC_UGET) return 0;
      ugetpos = pos;
      uv = bc_d(ins);
      break;
    }
    if ((mode == BCMbase || mode == BCMvar) && bc_a(ins) <= target)
      return 0;
  }
  if (ugetpos == UINT32_MAX || uv >= rootpt->sizeuv)
    return 0;
  /* No branch from elsewhere in the caller may enter after the UGET and
  ** bypass the identity-carrying function definition. */
  for (pos = 0; pos < rootpt->sizebc; pos++) {
    BCIns ins = (BCIns)la_load32_acq((const uint32_t *)&proto_bc(rootpt)[pos]);
    BCOp op = bc_op(ins);
    ptrdiff_t targetpc;
    if (op >= BC__MAX)
      return 0;
    if (bcmode_d(op) != BCMjump)
      continue;
    targetpc = (ptrdiff_t)pos + 1 + (ptrdiff_t)bc_j(ins);
    if (targetpc < 0 || targetpc >= (ptrdiff_t)rootpt->sizebc)
      return 0;
    if (targetpc > (ptrdiff_t)ugetpos && targetpc <= (ptrdiff_t)callpos)
      return 0;
  }

  for (r = REF_FIRST; r < view->nins; r++) {
    IRIns guard = ir_load_acq(&view->ir[r]);
    IRRef value, constant;
    IRIns load, tmp, rootfn;
    MSize rooted_reads = 0;
    IRRef q;
    SnapNo s;
    int guard_at_call = 0;
    if (guard.o != IR_EQ || guard.t.irt != (IRT_FUNC|IRT_GUARD))
      continue;
    if (irref_isk(guard.op1) &&
        trace_arm64_first_side_constant_head(view, guard.op1, IR_KGC) &&
        ir_kgc_acq(&view->ir[guard.op1]) == obj2gco(childfn)) {
      constant = guard.op1;
      value = guard.op2;
    } else if (irref_isk(guard.op2) &&
               trace_arm64_first_side_constant_head(view, guard.op2,
                                                    IR_KGC) &&
               ir_kgc_acq(&view->ir[guard.op2]) == obj2gco(childfn)) {
      constant = guard.op2;
      value = guard.op1;
    } else {
      continue;
    }
    UNUSED(constant);
    if (view->snap == NULL || view->snapmap == NULL)
      return 0;
    for (s = 0; s < view->nsnap; s++) {
      const SnapShot *snap = &view->snap[s];
      MSize ofs = snap->mapofs;
      if (snap->ref != r || ofs > view->nsnapmap ||
          snap->nent > view->nsnapmap-ofs ||
          view->nsnapmap-ofs-snap->nent < 1u+LJ_FR2)
        continue;
      if (snap_pc(&view->snapmap[ofs+snap->nent]) == callpc) {
        guard_at_call = 1;
        break;
      }
    }
    if (!guard_at_call)
      continue;
    if (value < REF_FIRST || value >= r || value >= view->nins)
      return 0;
    load = ir_load_acq(&view->ir[value]);
    if (load.o != IR_VLOAD || irt_type(load.t) != IRT_FUNC ||
        !irt_isguard(load.t) ||
        (load.t.irt & ~(IRT_TYPE|IRT_GUARD|IRT_ISPHI)) ||
        load.op2 != uv || load.op1 < REF_FIRST || load.op1 >= value) {
      return 0;
    }
    tmp = ir_load_acq(&view->ir[load.op1]);
    if (tmp.o != IR_TMPREF || tmp.op1 < REF_FIRST || tmp.op1 >= load.op1)
      return 0;
    rootfn = ir_load_acq(&view->ir[tmp.op1]);
    if (rootfn.o != IR_SLOAD || rootfn.t.irt != IRT_FUNC ||
        rootfn.op1 != 0u || rootfn.op2 != IRSLOAD_READONLY)
      return 0;
    for (q = REF_FIRST; q < value; q++) {
      IRIns fetch = ir_load_acq(&view->ir[q]);
      IRIns arg;
      IRRef z;
      int guarded_nonnull = 0;
      if (fetch.o != IR_CALLS ||
          fetch.op2 != IRCALL_lj_func_getuv_rooted_try ||
          fetch.op1 < REF_FIRST || fetch.op1 >= q)
        continue;
      arg = ir_load_acq(&view->ir[fetch.op1]);
      if (arg.o != IR_CARG || arg.op2 != load.op1)
        continue;
      for (z = q+1u; z < value; z++) {
        IRIns check = ir_load_acq(&view->ir[z]);
        if (check.o == IR_NE && irt_isguard(check.t) &&
            check.op1 == q && irref_isk(check.op2) &&
            trace_arm64_first_side_constant_head(view, check.op2, IR_KINT) &&
            ir_load_acq(&view->ir[check.op2]).i == 0) {
          guarded_nonnull = 1;
          break;
        }
      }
      if (guarded_nonnull) rooted_reads++;
    }
    if (rooted_reads) found++;
  }
  return found != 0;
}

static int trace_arm64_first_side_metadata_view_valid(jit_State *J,
    lua_State *L, TraceNo parent, ExitNo exitno, const BCIns *pc,
    GCproto **rootptp, GCproto **sideptp,
    TraceArm64FirstSideLoopView *viewp)
{
  TraceArm64FirstSideLoopView first, second;
  TraceVec *tv;
  GCtrace *parentT;
  const BCIns *first_continuation, *second_continuation;
  MSize first_marker, second_marker;
  MSize first_child_base = 0, second_child_base = 0;
  MSize first_child_top = 0, second_child_top = 0;
  GCproto *first_sidept = NULL;
  int first_child, second_child;
  if (J == NULL || L == NULL || pc == NULL || parent == 0)
    return 0;
  tv = tracevec_acq(J);
  if (tv == NULL || (MSize)parent >= tv->sizetrace)
    return 0;
  parentT = traceref_fromgco_safe(gcref_acq(tv->slot[parent]));
  if (!trace_runnable_acq(parentT, parent))
    return 0;
  if (trace_root_acq(parentT) != 0) {
    GCproto *pt = NULL;
    int ok = trace_arm64_side_parent_metadata_view_valid(
      J, parent, exitno, pc, &pt, viewp);
    if (ok && rootptp) *rootptp = pt;
    if (ok && sideptp) *sideptp = pt;
    return ok;
  }
  if (!trace_arm64_first_side_view_acq(J, parent, exitno, &first)) {
    return 0;
  }
  first_continuation = pc;
  first_child = trace_arm64_first_side_child_frame_valid(
    J, L, gco2pt(first.startpt), curr_func(L), pc, pc, parent, exitno,
    &first, &first_continuation, &first_child_base, &first_child_top,
    &first_marker, &first_sidept);
  if (first_child < 0 ||
      (first_child == 0 && !trace_pc_in_proto_range(pc,
	proto_bc(gco2pt(first.startpt)), gco2pt(first.startpt)->sizebc))) {
    return 0;
  }
  if (!trace_arm64_first_side_snapshot_valid(
	&first, pc, NULL, first_child == 1, first_marker, first_child_top)) {
    return 0;
  }
  if (!trace_arm64_first_side_loop_generation_valid(
	&first, parent, first_continuation)) {
    return 0;
  }
  if (!trace_arm64_first_side_view_acq(J, parent, exitno, &second))
    return 0;
  second_continuation = pc;
  second_child = trace_arm64_first_side_child_frame_valid(
    J, L, gco2pt(second.startpt), curr_func(L), pc, pc, parent, exitno,
    &second, &second_continuation, &second_child_base, &second_child_top,
    &second_marker, NULL);
  if (second_child < 0 || first_child != second_child ||
      (second_child == 1 && (first_continuation != second_continuation ||
			     first_marker != second_marker ||
			     first_child_base != second_child_base ||
			     first_child_top != second_child_top)) ||
      (second_child == 0 && !trace_pc_in_proto_range(pc,
	proto_bc(gco2pt(second.startpt)), gco2pt(second.startpt)->sizebc)) ||
      !trace_arm64_first_side_snapshot_valid(
	&second, pc, NULL, second_child == 1, second_marker, second_child_top) ||
      !trace_arm64_first_side_loop_generation_valid(
	&second, parent, second_continuation) ||
      !trace_arm64_first_side_view_equal(&first, &second))
    return 0;
  if (rootptp)
    *rootptp = gco2pt(first.startpt);
  if (sideptp)
    *sideptp = first_child == 1 ? first_sidept : gco2pt(first.startpt);
  if (viewp)
    *viewp = second;
  return 1;
}

static int trace_arm64_first_side_metadata_valid(jit_State *J,
    lua_State *L, TraceNo parent, ExitNo exitno, const BCIns *pc,
    GCproto **rootptp, GCproto **sideptp)
{
  return trace_arm64_first_side_metadata_view_valid(
    J, L, parent, exitno, pc, rootptp, sideptp, NULL);
}

/* A loop snapshot may resume inside a fixed one-result leaf that the root
** recorder inlined. Authenticate that child frame from the exact root CALL,
** live physical frame, and copied snapshot frame marker before allowing a
** side recorder to start at the child's PC. */
static int trace_arm64_first_side_child_frame_valid(jit_State *J,
    lua_State *L, GCproto *rootpt, GCfunc *fn, const BCIns *pc,
    const BCIns *snapshotpc, TraceNo parent, ExitNo exitno,
    const TraceArm64FirstSideLoopView *view, const BCIns **callpcp,
    MSize *childbasep, MSize *childtopp, MSize *basebytep,
    GCproto **childptp)
{
  GCproto *pt, *callerpt;
  GCfunc *callerfn;
  const TValue *frame, *caller;
  const BCIns *returnpc, *callpc;
  TValue *stack, *limit;
  uintptr_t stacklo, stackhi, baseaddr, frameaddr, calleraddr;
  BCIns call1, call2;
  MSize nargs, i, childbase, childtop, footerbase;
  MSize frame_markers = 0;
  MSize loop_header, loop_start, loop_end;
  int guarded_call;

  if (J == NULL || L == NULL || rootpt == NULL || fn == NULL ||
      !isluafunc(fn) || pc == NULL || snapshotpc == NULL ||
      !lj_trace_arm64_lua_leaf(fn) ||
      lj_trace_arm64_lua_leaf_nresults(fn) != 1u ||
      !(pt = funcproto(fn)) ||
      (la_load8_acq(&pt->flags) & PROTO_VARARG) != 0 ||
      !trace_pc_in_proto_range(pc, proto_bc(pt), pt->sizebc) ||
      view == NULL || callpcp == NULL || childbasep == NULL ||
      childtopp == NULL || basebytep == NULL ||
      view->rootbody != view->parent || view->rootno != parent ||
      view->exitno != exitno || view->startpt == NULL ||
      gco2pt(view->startpt) != rootpt || bc_op(view->startins) != BC_FORL ||
      !trace_arm64_root_loop_interval(rootpt, view->startpc, view->startins,
				      &loop_header, &loop_start, &loop_end))
    return 0;
  UNUSED(loop_header);

  stack = mref_acq(L->stack, TValue);
  limit = mref_acq(L->maxstack, TValue);
  stacklo = (uintptr_t)stack;
  stackhi = (uintptr_t)limit;
  baseaddr = (uintptr_t)L->base;
  if (stack == NULL || limit == NULL || stackhi <= stacklo ||
      baseaddr < stacklo + sizeof(TValue) || baseaddr >= stackhi ||
      (baseaddr-stacklo) % sizeof(TValue) != 0)
    return 0;
  frameaddr = baseaddr-sizeof(TValue);
  frame = (const TValue *)frameaddr;
  if (!frame_islua(frame) || frame_func(frame) != fn)
    return 0;
  caller = frame_prevl(frame);
  calleraddr = (uintptr_t)(const void *)caller;
  if (calleraddr < stacklo || calleraddr >= stackhi ||
      !frame_islua(caller) || !isluafunc(frame_func(caller)))
    return 0;
  callerfn = frame_func(caller);
  callerpt = funcproto(callerfn);
  if (callerpt != rootpt)
    return 0;
  returnpc = frame_pc(frame);
  if (!trace_pc_in_proto_range(returnpc, proto_bc(rootpt), rootpt->sizebc) ||
      returnpc == proto_bc(rootpt))
    return 0;
  callpc = returnpc-1u;
  if (!trace_pc_in_proto_range(callpc, proto_bc(rootpt), rootpt->sizebc))
    return 0;
  call1 = (BCIns)la_load32_acq((const uint32_t *)callpc);
  if (bc_op(call1) != BC_CALL || bc_b(call1) != 2u ||
      bc_c(call1) != 2u || pt->numparams > (MSize)bc_c(call1)-1u)
    return 0;
  guarded_call = trace_arm64_first_side_guarded_call_valid(
    view, rootpt, callpc, fn);
  if (!guarded_call)
    return 0;
  nargs = bc_c(call1)-1u;
  if ((MSize)bc_a(call1)+nargs+1u+LJ_FR2 > rootpt->framesize ||
      (MSize)bc_a(call1)+2u+LJ_FR2 > rootpt->framesize ||
      (uintptr_t)(const void *)(caller+bc_a(call1)+1u) > stackhi ||
      !tvisfunc(caller+bc_a(call1)+1u) ||
      funcV(caller+bc_a(call1)+1u) != fn ||
      (uintptr_t)(const void *)(caller+bc_a(call1)+2u+LJ_FR2+nargs) >
	stackhi ||
      L->base != caller+1u+bc_a(call1)+1u+LJ_FR2 ||
      proto_bcpos(rootpt, callpc) < loop_start ||
      proto_bcpos(rootpt, callpc) >= loop_end)
    return 0;
  /* The base equation above binds the physical argument window to the exact
  ** CALL.A/C window; do not compare the same addresses as a value proof. */

  /* The child frame link is represented by the exact SNAP_FRAME at the
  ** parent's frame extent. Its KNUM payload must equal the live Lua frame. */
  for (i = 0; i < view->nent; i++) {
    SnapEntry sn = snapentry_acq(&view->snapmap[view->mapofs+i]);
    if ((sn & SNAP_FRAME) == 0 ||
	sn == SNAP(1, SNAP_FRAME|SNAP_NORESTORE, REF_NIL))
      continue;
    frame_markers++;
	if (frame_markers != 1u ||
	    !trace_arm64_first_side_frame_marker_valid(
	      view, sn, rootpt->framesize, frame->u64))
      return 0;
  }
  if (frame_markers != 1u)
    return 0;

  /* snapshot_framelinks stores the active frame's base in the FR2 footer
  ** and computes topslot from the largest live frame in this root/child
  ** pair. Derive both from the actual CALL and callee prototype. */
  childbase = (MSize)(1u+LJ_FR2) + (MSize)bc_a(call1) + 1u + LJ_FR2;
  footerbase = childbase - 2u;
  childtop = (MSize)bc_a(call1)+1u+LJ_FR2+(MSize)pt->framesize;
  if (childtop < (MSize)rootpt->framesize)
    childtop = rootpt->framesize;
  if (childbase > LJ_MAX_JSLOTS || childtop > LJ_MAX_JSLOTS ||
      view->nslots > childbase+(MSize)pt->framesize ||
      view->snaptopslot != childtop)
    return 0;
#if LJ_FR2
  {
    SnapEntry rawpc[2];
    uint64_t pcbase;
    rawpc[0] = view->footer0;
    rawpc[1] = view->footer1;
    memcpy(&pcbase, rawpc, sizeof(pcbase));
    if ((uint8_t)pcbase != footerbase ||
        (const BCIns *)(uintptr_t)(pcbase >> 8) != snapshotpc)
      return 0;
  }
#else
  if ((const BCIns *)(uintptr_t)view->footer0 != snapshotpc)
    return 0;
#endif
  call2 = (BCIns)la_load32_acq((const uint32_t *)callpc);
  if (call2 != call1)
    return 0;
  *callpcp = callpc;
  *childbasep = childbase;
  *childtopp = childtop;
  *basebytep = footerbase;
  if (childptp)
    *childptp = pt;
  return 1;
}

static int trace_arm64_first_side_context_valid(jit_State *J, lua_State *L,
    GCproto *pt, GCproto *rootpt, TraceNo parent, ExitNo exitno,
    const BCIns *continuation, const BCIns *pc, uint32_t context)
{
  global_State *g;
  TGState *tg;
  GCfunc *fn;
  TraceVec *source_tv;
  GCtrace *source_parent;
  TraceState state;
  TraceArm64FirstSideLoopView sourceview;
  const BCIns *sourcecallpc = NULL;
  MSize sourcechildbase = 0, sourcechildtop = 0, sourcebasebyte = 0;
  GCproto *sourcechildpt = NULL;
  int child_side = 0;
  TValue *stack, *maxstack;
  uintptr_t basep, stackp, maxstackp;
  TraceNo rootno = parent;

  if (context == LJ_TRACE_ARM64_SIDE_CONTEXT_METADATA)
    return 1;
  if (J == NULL || L == NULL || pt == NULL || rootpt == NULL || pc == NULL)
    return 0;
  g = G(L);
  tg = L->tg_hint;
  stack = mref_acq(L->stack, TValue);
  maxstack = mref_acq(L->maxstack, TValue);
  basep = (uintptr_t)(void *)L->base;
  stackp = (uintptr_t)(void *)stack;
  maxstackp = (uintptr_t)(void *)maxstack;
  if (g == NULL || J != G2J(g) || L2J(L) != J || tg == NULL || tg->gl != g ||
      lj_tg_flags_test_acq(tg, TGF_DEAD) || lj_tg_load_cur_L(tg) != L ||
      !lj_tg_owns_state_acq(tg, L) ||
      lj_tg_actor_acq(tg) != lj_thr_actor_current() || stack == NULL ||
      maxstack == NULL || maxstackp <= stackp ||
      basep < stackp+(uintptr_t)(1u+LJ_FR2)*sizeof(TValue) ||
      basep >= maxstackp || (basep-stackp) % sizeof(TValue) != 0 ||
      (lj_tg_hookmask_combined_load(g, tg) & (HOOK_GC|HOOK_VMEVENT)) != 0 ||
      trace_root_entry_request_pending(tg) || !lj_jit_trace_stream_idle(g)) {
    return 0;
  }
  fn = curr_func(L);
  if (!isluafunc(fn))
    return 0;
  source_tv = tracevec_acq(J);
  if (source_tv == NULL || (MSize)parent >= source_tv->sizetrace)
    return 0;
  source_parent = traceref_fromgco_safe(
    gcref_acq(source_tv->slot[parent]));
  if (!trace_runnable_acq(source_parent, parent))
    return 0;
  if (trace_root_acq(source_parent) == 0) {
    if (!trace_arm64_first_side_view_acq(J, parent, exitno, &sourceview))
      return 0;
	if (funcproto(fn) == rootpt) {
	  if (pt != rootpt ||
	      !trace_pc_in_proto_range(pc, proto_bc(rootpt), rootpt->sizebc))
	    return 0;
	} else if (!trace_arm64_first_side_child_frame_valid(
	    J, L, rootpt, fn, pc, continuation, parent, exitno, &sourceview,
	    &sourcecallpc, &sourcechildbase, &sourcechildtop, &sourcebasebyte,
	    &sourcechildpt) || sourcechildpt != pt) {
      return 0;
    } else {
      child_side = 1;
    }
  } else if (funcproto(fn) != pt || funcproto(fn) != rootpt ||
             !trace_pc_in_proto_range(pc, proto_bc(pt), pt->sizebc)) {
    return 0;
  }
  UNUSED(sourcecallpc);
  UNUSED(sourcechildbase);
  UNUSED(sourcechildtop);
  UNUSED(sourcebasebyte);
  UNUSED(sourcechildpt);
  if (context == LJ_TRACE_ARM64_SIDE_CONTEXT_OWNER) {
    TraceVec *tv = tracevec_acq(J);
    GCtrace *parentT;
    if (tv == NULL || (MSize)parent >= tv->sizetrace)
      return 0;
    parentT = traceref_fromgco_safe(gcref_acq(tv->slot[parent]));
    if (!trace_runnable_acq(parentT, parent))
      return 0;
    if (trace_root_acq(parentT) != 0)
      rootno = trace_root_acq(parentT);
  }
  state = lj_trace_state_load(J);
  if (context == LJ_TRACE_ARM64_SIDE_CONTEXT_IDLE) {
    if (pc != continuation || state != LJ_TRACE_IDLE ||
        jit_owner_l_acq(J) != NULL ||
        jit_token_acq(g) != 0)
      return 0;
  } else if (context == LJ_TRACE_ARM64_SIDE_CONTEXT_CLAIM) {
    /* The hot-exit path has acquired the exact TG token but deliberately has
    ** not published recorder ownership or selectors yet. This checkpoint
    ** closes the IDLE-view/token-CAS race before the terminal hot-count CAS. */
    if (pc != continuation || state != LJ_TRACE_IDLE ||
	jit_owner_l_acq(J) != NULL || !lj_jit_token_held_l(L, J))
      return 0;
  } else if (context == LJ_TRACE_ARM64_SIDE_CONTEXT_OWNER) {
    if (jit_owner_l_acq(J) != L || !lj_jit_token_held_l(L, J) ||
        J->parent != parent ||
        J->exitno != exitno ||
        (state != LJ_TRACE_START && state != LJ_TRACE_RECORD))
      return 0;
    /* START is published before lj_trace_ins() installs the incoming pc,
    ** function and prototype. Recorder scratch is initialized by trace_start()
    ** only after START transitions to RECORD, so reject stale initialized
    ** state there without reading those fields at the START boundary. */
    if (state == LJ_TRACE_START) {
      if (pc != continuation)
        return 0;
    } else {
      GCobj *curpt = trace_startptgco_acq(&J->cur);
      int frame_geometry_valid =
	child_side ?
	  ((J->framedepth == 0 &&
	    J->baseslot == (BCReg)(1u+LJ_FR2)) ||
	   (J->framedepth == 1 &&
	    J->baseslot == (BCReg)sourcechildbase)) :
	  (J->framedepth == 0 &&
	   J->baseslot == (BCReg)(1u+LJ_FR2));
      if (J->pt != pt || J->fn != fn ||
	  !frame_geometry_valid ||
          J->retdepth != 0 || trace_root_acq(&J->cur) != rootno ||
          trace_traceno_acq(&J->cur) == 0 ||
          trace_traceno_acq(&J->cur) == parent ||
          curpt != obj2gco(pt) ||
          trace_startpc_acq(&J->cur) != continuation ||
          trace_startins_acq(&J->cur) != BCINS_AD(BC_JMP, 0, 0))
        return 0;
    }
  } else {
    return 0;
  }
  return lj_tg_load_cur_L(tg) == L && lj_tg_owns_state_acq(tg, L) &&
    lj_tg_actor_acq(tg) == lj_thr_actor_current() &&
    (lj_tg_hookmask_combined_load(g, tg) & (HOOK_GC|HOOK_VMEVENT)) == 0 &&
    !trace_root_entry_request_pending(tg) && lj_jit_trace_stream_idle(g);
}

int lj_trace_arm64_first_side_loop_valid(jit_State *J, lua_State *L,
    TraceNo parent, ExitNo exitno, const BCIns *continuation,
    const BCIns *pc, uint32_t context)
{
  GCproto *firstpt = NULL, *secondpt = NULL;
  GCproto *firstrootpt = NULL, *secondrootpt = NULL;
  int a, b, c, d;
  a = context <= LJ_TRACE_ARM64_SIDE_CONTEXT_OWNER &&
    trace_arm64_first_side_metadata_valid(J, L, parent, exitno,
      continuation, &firstrootpt, &firstpt);
  b = a && trace_arm64_first_side_context_valid(J, L, firstpt, firstrootpt,
      parent, exitno, continuation, pc, context);
  c = b && trace_arm64_first_side_metadata_valid(J, L, parent, exitno,
      continuation, &secondrootpt, &secondpt) && firstpt == secondpt &&
      firstrootpt == secondrootpt;
  d = c && trace_arm64_first_side_context_valid(J, L, secondpt, secondrootpt,
      parent, exitno, continuation, pc, context);
  if (!d) {
    return 0;
  }
  return 1;
}

/* FORL control slots can be marked NORESTORE only while their exact source
** SLOAD remains part of the selected root snapshot. Do not treat this as a
** generic permission to copy arbitrary marked values into a side. */
static int trace_arm64_side_forl_norestore_valid(const IRIns *ir,
	IRRef nins, IRRef nk, IRRef snapref, BCIns startins,
	uint32_t admission, SnapEntry sn)
{
  MSize idxslot, slot;
  IRRef ref;
  IRIns source;
  IRType type;
  if (ir == NULL || bc_op(startins) != BC_FORL ||
	  (sn & 0x00ff0000u) != SNAP_NORESTORE)
	return 0;
  if (admission != TRACE_ARM64_INT_FORL_ADMITTED &&
	  admission != (TRACE_ARM64_NUM_FORL_ADMITTED|
			TRACE_ARM64_NUM_FORL_ASCENDING) &&
	  admission != (TRACE_ARM64_NUM_FORL_ADMITTED|
			TRACE_ARM64_NUM_FORL_DESCENDING))
	return 0;
  type = admission == TRACE_ARM64_INT_FORL_ADMITTED ? IRT_INT : IRT_NUM;
  slot = snap_slot(sn);
  idxslot = 1u+LJ_FR2+(MSize)bc_a(startins);
  if (slot != idxslot && slot != idxslot+FORL_STOP &&
	  slot != idxslot+FORL_STEP)
	return 0;
  ref = snap_ref(sn);
  if (irref_isk(ref) || ref < REF_FIRST || ref >= snapref ||
	  ref >= nins || ref >= REF_DROP || nk == 0 || nk > REF_TRUE)
	return 0;
  source = ir_load_acq(&ir[ref]);
  if (source.o != IR_SLOAD || source.op1 != slot ||
	  (source.op2 & (IRSLOAD_CONVERT|IRSLOAD_PARENT)) != 0 ||
	  irt_type(source.t) != type)
	return 0;
  if (slot == idxslot) {
	return (source.t.irt & ~IRT_ISPHI) == (type|IRT_GUARD) &&
	  source.op2 == (IRSLOAD_TYPECHECK|IRSLOAD_INHERIT);
  }
	if (type == IRT_NUM && slot == idxslot+FORL_STEP)
	return 0;  /* A literal root step has no runtime SLOAD source. */
  return source.t.irt == type &&
	source.op2 == (IRSLOAD_READONLY|IRSLOAD_INHERIT);
}

/* A nested side may inherit a FORL control SLOAD from its immediate parent.
** Accept that marker only when the parent's exact root-linked entry snapshot
** contains the same control slot and the parent's SLOAD differs solely by the
** recorder's IRSLOAD_PARENT bit. */
static int trace_arm64_nested_forl_norestore_valid(
	const TraceArm64FirstSideLoopView *v,
	const TraceArm64FirstSideLoopView *rootview, SnapEntry sn)
{
  MSize slot, i;
  IRRef ref;
  IRIns source;
  SnapEntry root_entry = 0;
  IRIns root_source;
  if (v == NULL || rootview == NULL || v->rootbody != rootview->parent ||
	  v->rootno != rootview->traceno || v->startpc != rootview->startpc ||
	  v->startins != rootview->startins || bc_op(v->startins) != BC_FORL ||
	  (sn & 0x00ff0000u) != SNAP_NORESTORE)
	return 0;
  slot = snap_slot(sn);
  ref = snap_ref(sn);
  if (irref_isk(ref) || ref < REF_FIRST || ref >= v->snapref ||
	  ref >= v->nins || ref >= REF_DROP || v->nk == 0 || v->nk > REF_TRUE)
	return 0;
  source = ir_load_acq(&v->ir[ref]);
  if (source.o != IR_SLOAD || source.op1 != slot ||
	  (source.op2 & (IRSLOAD_CONVERT|IRSLOAD_PARENT)) != IRSLOAD_PARENT)
	return 0;
  for (i = 0; i < rootview->nent; i++) {
	SnapEntry entry = snapentry_acq(&rootview->snapmap[rootview->mapofs+i]);
	if (snap_slot(entry) == slot &&
	    (entry & 0x00ff0000u) == SNAP_NORESTORE) {
	  if (root_entry != 0) return 0;
	  root_entry = entry;
	}
  }
  if (root_entry == 0 ||
	  !trace_arm64_side_forl_norestore_valid(rootview->ir, rootview->nins,
	    rootview->nk, rootview->snapref, rootview->startins,
	    rootview->admission, root_entry))
	return 0;
  ref = snap_ref(root_entry);
  root_source = ir_load_acq(&rootview->ir[ref]);
  return source.t.irt == root_source.t.irt &&
	 source.op2 == (root_source.op2|IRSLOAD_PARENT);
}

/* Copy only the root loop-control sources needed to independently validate
** an inherited NORESTORE entry in a nested child's parent-map certificate. */
static int trace_arm64_nested_forl_sources(
	const TraceArm64FirstSideLoopView *rootview, IRIns sources[3],
	uint8_t *maskp)
{
	MSize i, slots[3], mask = 0;
	if (rootview == NULL || sources == NULL || maskp == NULL ||
	    bc_op(rootview->startins) != BC_FORL)
	  return 0;
	memset(sources, 0, 3u*sizeof(sources[0]));
	slots[0] = 1u+LJ_FR2+(MSize)bc_a(rootview->startins);
	slots[1] = slots[0]+FORL_STOP;
	slots[2] = slots[0]+FORL_STEP;
	for (i = 0; i < rootview->nent; i++) {
	  SnapEntry sn = snapentry_acq(&rootview->snapmap[rootview->mapofs+i]);
	  MSize j;
	  if ((sn & 0x00ff0000u) != SNAP_NORESTORE) continue;
	  for (j = 0; j < 3; j++) {
	    IRRef ref;
	    if (snap_slot(sn) != slots[j]) continue;
	    if ((mask & (1u<<j)) ||
		!trace_arm64_side_forl_norestore_valid(rootview->ir,
		  rootview->nins, rootview->nk, rootview->snapref,
		  rootview->startins, rootview->admission, sn))
	      return 0;
	    ref = snap_ref(sn);
	    sources[j] = ir_load_acq(&rootview->ir[ref]);
	    mask |= 1u<<j;
	  }
	}
	*maskp = (uint8_t)mask;
	return 1;
}

/* A nested continuation may execute the root loop's index update before the
** immediate parent's own update/range guard. In that case accept it only when
** the exact root entry certificate proves a constant-step FORL, its stop
** bound guard precedes the selected root snapshot, and the inherited root
** control map carries the same index/stop sources. */
static int trace_arm64_nested_forl_range_certificate(
	jit_State *J, const TraceArm64FirstSideLoopView *rootview,
	IRIns *guardp, IRIns *constantp, IRRef *guardrefp,
	IRRef *constantrefp, IRRef *stoprefp, IRRef *snaprefp,
	IRRef *ninsp)
{
	TraceArm64LoopView loopview;
	GCtrace *root;
	GCproto *pt;
	MSize i, idxslot, stopslot;
	IRRef stopref = 0, guardref = 0, constantref = 0;
	int32_t step, bound;
	int64_t bound64;
	IROp cmpop;
	if (!J || !rootview || !guardp || !constantp || !guardrefp ||
	    !constantrefp || !stoprefp || !snaprefp || !ninsp ||
	    rootview->admission != TRACE_ARM64_INT_FORL_ADMITTED ||
	    bc_op(rootview->startins) != BC_FORL || !rootview->parent ||
	    !rootview->ir || rootview->nins <= REF_FIRST ||
	    rootview->snapref <= REF_FIRST || rootview->snapref >= rootview->nins ||
	    !rootview->snapmap || rootview->mapofs > rootview->nsnapmap ||
	    rootview->nent > rootview->nsnapmap-rootview->mapofs)
	  return 0;
	root = rootview->parent;
	pt = gco2pt(rootview->startpt);
	if (!trace_root_entry_loop_view_acq(root, rootview->traceno,
	      rootview->startpc, pt, (uint32_t)BC_JFORL, &loopview) ||
	    !trace_root_entry_arm64_certificate_valid(&loopview, root))
	  return 0;
	idxslot = 1u+LJ_FR2+(MSize)bc_a(rootview->startins);
	stopslot = idxslot+FORL_STOP;
	for (i = 0; i < rootview->nent; i++) {
	  SnapEntry sn = snapentry_acq(&rootview->snapmap[rootview->mapofs+i]);
	  if (snap_slot(sn) != stopslot ||
	      (sn & 0x00ff0000u) != SNAP_NORESTORE)
	    continue;
	  if (stopref || !trace_arm64_side_forl_norestore_valid(
	      rootview->ir, rootview->nins, rootview->nk, rootview->snapref,
	      rootview->startins, rootview->admission, sn))
	    return 0;
	  stopref = snap_ref(sn);
	}
	if (!stopref) return 0;
	{
	  const BCIns *bc = proto_bc(pt);
	  MSize header;
	  if (!trace_arm64_root_loop_interval(pt, rootview->startpc,
	      rootview->startins, &header, NULL, NULL) || header == 0 ||
	      bc_op(bc[header-1u]) != BC_KSHORT ||
	      bc_a(bc[header-1u]) != bc_a(rootview->startins)+FORL_STEP)
	    return 0;
	  step = (int32_t)(int16_t)bc_d(bc[header-1u]);
	}
	if (step == 0) return 0;
	bound64 = step > 0 ? (int64_t)INT32_MAX-(int64_t)step :
	                      (int64_t)INT32_MIN-(int64_t)step;
	if (bound64 < INT32_MIN || bound64 > INT32_MAX) return 0;
	bound = (int32_t)bound64;
	cmpop = step > 0 ? IR_LE : IR_GE;
	for (i = REF_FIRST; i < rootview->snapref; i++) {
	  IRIns guard = ir_load_acq(&rootview->ir[i]);
	  IRIns constant;
	  IRRef candidate;
	  if (guard.o != cmpop || guard.t.irt != (IRT_INT|IRT_GUARD) ||
	      guard.op1 != stopref || !irref_isk(guard.op2) ||
	      guard.op2 < rootview->nk || guard.op2 >= REF_TRUE)
	    continue;
	  candidate = guard.op2;
	  constant = ir_load_acq(&rootview->ir[candidate]);
	  if (constant.o != IR_KINT || constant.t.irt != IRT_INT ||
	      constant.i != bound)
	    continue;
	  if (guardref) return 0;
	  guardref = i;
	  constantref = candidate;
	  *guardp = guard;
	  *constantp = constant;
	}
	if (!guardref) return 0;
	*guardrefp = guardref;
	*constantrefp = constantref;
	*stoprefp = stopref;
	*snaprefp = rootview->snapref;
	*ninsp = rootview->nins;
	UNUSED(idxslot);
	return 1;
}

/* The certificate is useful only while the exact recorder owner retains the
** token. Keep this predicate separate from the older START/RECORD checkpoint:
** an ASM owner has completed recording and must pin its immutable scratch
** identity, not the current incoming bytecode. */
static int trace_arm64_side_parent_asm_owner_base(jit_State *J,
    lua_State **Lp)
{
  lua_State *L;
  global_State *g;
  TGState *tg;
  uint32_t actor, tid;

  if (J == NULL)
    return 0;
  g = J2G(J);
  tg = J2TG(J);
  actor = lj_thr_actor_current();
  tid = tg ? lj_tg_tid_acq(tg) : 0;
  /* The token carries the logical TG id, while actor_id names its current
  ** physical executor. Prove both before dereferencing published J->L. */
  if (tg == NULL || tg->gl != g || !lj_thr_id_is_owner(tid) ||
      !lj_thr_id_is_owner(actor) || lj_tg_actor_acq(tg) != actor ||
      jit_token_acq(g) != tid || !lj_jit_token_held(J) ||
      lj_trace_state_load(J) != LJ_TRACE_ASM ||
      (L = jit_owner_l_acq(J)) == NULL)
    return 0;
  if (G(L) != g || L2J(L) != J || L->tg_hint != tg ||
      lj_tg_flags_test_acq(tg, TGF_DEAD) ||
      lj_tg_load_cur_L(tg) != L || !lj_tg_owns_state_acq(tg, L) ||
      lj_tg_actor_acq(tg) != actor ||
      !lj_jit_token_held_l(L, J) || lj_tg_tid_acq(tg) != tid ||
      (lj_tg_hookmask_combined_load(g, tg) & (HOOK_GC|HOOK_VMEVENT)) != 0 ||
      trace_root_entry_request_pending(tg) || !lj_jit_trace_stream_idle(g))
    return 0;
  if (jit_token_acq(g) != tid || lj_tg_actor_acq(tg) != actor ||
      lj_thr_actor_current() != actor ||
      lj_trace_state_load(J) != LJ_TRACE_ASM || jit_owner_l_acq(J) != L)
    return 0;
  if (Lp)
    *Lp = L;
  return 1;
}

static int trace_arm64_side_parent_asm_owner_exact(jit_State *J,
    TraceNo parent, ExitNo exitno, const BCIns *continuation)
{
  lua_State *L;
  GCfunc *fn;
  GCproto *pt;
  TValue *stack, *maxstack;
  uintptr_t basep, stackp, maxstackp;
  TraceNo child;

  if (parent == 0 || continuation == NULL)
    return 0;
  if (!trace_arm64_side_parent_asm_owner_base(J, &L))
    return 0;
  stack = mref_acq(L->stack, TValue);
  maxstack = mref_acq(L->maxstack, TValue);
  basep = (uintptr_t)(void *)L->base;
  stackp = (uintptr_t)(void *)stack;
  maxstackp = (uintptr_t)(void *)maxstack;
  if (stack == NULL || maxstack == NULL || maxstackp <= stackp ||
      basep < stackp+(uintptr_t)(1u+LJ_FR2)*sizeof(TValue) ||
      basep >= maxstackp || (basep-stackp) % sizeof(TValue) != 0)
    return 0;
  fn = curr_func(L);
  if (!isluafunc(fn) || (pt = funcproto(fn)) == NULL || J->fn != fn ||
      J->pt != pt || J->pc == NULL ||
      !trace_pc_in_proto_range(J->pc, proto_bc(pt), pt->sizebc) ||
      !trace_pc_in_proto_range(continuation, proto_bc(pt), pt->sizebc))
    return 0;
  child = trace_traceno_acq(&J->cur);
  {
	TraceNo link = trace_link_acq(&J->cur);
	TraceLink linktype = trace_linktype_acq(&J->cur);
	TraceNo rootno = trace_root_acq(&J->cur);
	int root_tail = rootno != 0 && link == rootno &&
	  linktype == LJ_TRLINK_ROOT;
	int natural_loop = link == child && linktype == LJ_TRLINK_LOOP &&
	  J->pc == J->startpc && J->pc == continuation;
  if (J->parent != parent || J->exitno != exitno || child == 0 ||
      child == parent || rootno == 0 || child == rootno ||
      (!root_tail && !natural_loop) ||
      trace_startptgco_acq(&J->cur) != obj2gco(pt) ||
      trace_startpc_acq(&J->cur) != continuation ||
      trace_startins_acq(&J->cur) != BCINS_AD(BC_JMP, 0, 0) ||
      J->framedepth != 0 || J->retdepth != 0 ||
      J->baseslot != (BCReg)(1+LJ_FR2))
    return 0;
  /* Asynchronous abort can clear ACTIVE without the recorder token. Recheck
  ** both that publication and every token-private selector at the boundary. */
  if (!trace_arm64_side_parent_asm_owner_base(J, NULL) ||
	  J->parent != parent || J->exitno != exitno ||
	  trace_traceno_acq(&J->cur) != child ||
	  trace_root_acq(&J->cur) != rootno ||
	  trace_link_acq(&J->cur) != link ||
	  trace_linktype_acq(&J->cur) != linktype ||
	  trace_startpc_acq(&J->cur) != continuation)
	return 0;
  return (root_tail || (natural_loop && J->pc == J->startpc &&
	J->pc == continuation)) &&
    J->parent == parent && J->exitno == exitno &&
    trace_traceno_acq(&J->cur) == child &&
	trace_root_acq(&J->cur) == rootno &&
    trace_startpc_acq(&J->cur) == continuation;
  }
}

void lj_trace_arm64_side_parent_clear(jit_State *J)
{
  /* Callers are either initializing an unpublished jit_State or still own its
  ** exact recorder token. This private payload deliberately has no atomics. */
  if (J != NULL)
    memset(&J->arm64_side_parent, 0, sizeof(J->arm64_side_parent));
}

LJTraceArm64SideParentResult
lj_trace_arm64_side_parent_capture(jit_State *J)
{
  LJTraceArm64SideParentCert local;
  TraceArm64FirstSideLoopView view;
  const BCIns *continuation;
  TraceNo parent, child;
  ExitNo exitno;
  global_State *g;
  LJTraceArm64SideParentResult result = LJ_TRACE_ARM64_SIDE_PARENT_RETRY;

  if (J == NULL)
    return result;
  if (!trace_arm64_side_parent_asm_owner_base(J, NULL))
    return result;
  /* Failed authorized capture never leaves a partial or replayable
  ** predecessor. Authenticate the private owner before clearing it. */
  lj_trace_arm64_side_parent_clear(J);
  parent = J->parent;
  child = trace_traceno_acq(&J->cur);
  exitno = J->exitno;
  continuation = trace_startpc_acq(&J->cur);
  if (!trace_arm64_side_parent_asm_owner_exact(
        J, parent, exitno, continuation))
    return result;
  g = J2G(J);
  if (!lj_gc2_smr_read_try(g))
    return LJ_TRACE_ARM64_SIDE_PARENT_SMR_RETRY;
  if (!trace_arm64_side_parent_asm_owner_exact(
        J, parent, exitno, continuation))
    goto out;
  if (!trace_arm64_first_side_metadata_view_valid(
	J, jit_owner_l_acq(J), parent, exitno, continuation,
	NULL, NULL, &view)) {
    goto out;
  }
  if (view.tracev == NULL || view.parent == NULL || view.mcode == NULL ||
      view.rootmcode == NULL ||
      view.rootno == 0 || child == 0 || child == parent ||
      child == view.rootno ||
      (MSize)child >= view.tracev->sizetrace ||
      gcref_acq(view.tracev->slot[child]) !=
	(const GCobj *)LJ_TRACE_PENDING)
    goto out;
  if (!trace_arm64_side_parent_asm_owner_exact(
        J, parent, exitno, continuation))
    goto out;
  local.tracev = view.tracev;
  local.body = view.parent;
  local.mcode = view.mcode;
  local.rootmcode = view.rootmcode;
  local.continuation = continuation;
  local.continuationins = view.continuationins;
  local.parent = parent;
  local.root = view.rootno;
  local.exitno = exitno;
  local.child = child;
  /* A side body is prepended to the current root-owned sibling list. */
  trace_nextside_rel(&J->cur, view.nextside);
  /* Sole successful publication into token-private recorder state. */
  J->arm64_side_parent = local;
  result = LJ_TRACE_ARM64_SIDE_PARENT_OK;
out:
  lj_gc2_smr_read_leave(g);
  return result;
}

/* Revalidate one certificate while the caller holds the one-shot SMR reader.
** Keeping this body separate lets the future publication seal retain the exact
** view and destination generation through its same-word state transition. */
static int trace_arm64_side_parent_revalidate_held(jit_State *J,
    const LJTraceArm64SideParentCert *local,
    TraceArm64FirstSideLoopView *viewp)
{
  TraceArm64FirstSideLoopView view;
  if (local == NULL || local->tracev == NULL || local->body == NULL ||
      local->mcode == NULL || local->rootmcode == NULL ||
      local->continuation == NULL ||
      local->parent == 0 || local->root == 0 || local->child == 0 ||
      local->child == local->parent || local->child == local->root ||
      !trace_arm64_side_parent_asm_owner_exact(
        J, local->parent, local->exitno, local->continuation))
    return 0;
  if (!trace_arm64_first_side_metadata_view_valid(
	J, jit_owner_l_acq(J), local->parent, local->exitno,
	local->continuation, NULL, NULL, &view))
    return 0;
  if (view.tracev != local->tracev || view.parent != local->body ||
      view.rootno != local->root || view.mcode != local->mcode ||
      view.rootmcode != local->rootmcode ||
      view.continuationins != local->continuationins)
    return 0;
  if ((MSize)local->child >= view.tracev->sizetrace ||
      gcref_acq(view.tracev->slot[local->child]) !=
	(const GCobj *)LJ_TRACE_PENDING)
    return 0;
  if (trace_traceno_acq(&J->cur) != local->child)
    return 0;
  if (!trace_arm64_side_parent_asm_owner_exact(
        J, local->parent, local->exitno, local->continuation))
    return 0;
  if (viewp)
    *viewp = view;
  return 1;
}

LJTraceArm64SideParentResult
lj_trace_arm64_side_parent_revalidate(jit_State *J)
{
  LJTraceArm64SideParentCert local;
  global_State *g;
  LJTraceArm64SideParentResult result = LJ_TRACE_ARM64_SIDE_PARENT_RETRY;

  if (J == NULL || !trace_arm64_side_parent_asm_owner_base(J, NULL))
    return result;
  local = J->arm64_side_parent;
  if (local.tracev == NULL || local.body == NULL || local.mcode == NULL ||
      local.rootmcode == NULL ||
      local.continuation == NULL || local.parent == 0 || local.root == 0 ||
      local.child == 0 ||
      !trace_arm64_side_parent_asm_owner_exact(
        J, local.parent, local.exitno, local.continuation))
    return result;
  g = J2G(J);
  if (!lj_gc2_smr_read_try(g))
    return LJ_TRACE_ARM64_SIDE_PARENT_SMR_RETRY;
  if (trace_arm64_side_parent_revalidate_held(J, &local, NULL))
    result = LJ_TRACE_ARM64_SIDE_PARENT_OK;
  lj_gc2_smr_read_leave(g);
  return result;
}

/* Copy the selected parent restart state while the parent trace is protected
** by an SMR reader. The assembler consumes this bounded value copy; it never
** retains parent snapshot storage across a safepoint or allocator call. */
static int trace_arm64_side_parentmap(jit_State *J, GCtrace *parent,
	ExitNo exitno, IRIns *childir, IRRef nins, uint16_t *map,
	LJArm64SideParentBinding *bindings, MSize *mapp);
static int trace_arm64_side_parent_ref_copy(const IRIns *ir, IRRef nins,
	IRRef nk, IRRef snapref, IRRef ref,
	LJArm64SideParentMapValue *value);

/* Small parent chains stay in the caller's inline snapshot. Larger chains
** use recorder-owned storage reserved before taking the capture reader. */
static int trace_arm64_side_ancestry_storage(jit_State *J,
    LJArm64SideParentSnapshot *snapshot, MSize needed)
{
  snapshot->parent_ancestry = snapshot->parent_ancestry_inline;
  snapshot->parent_ancestry_capacity = LJ_ARM64_SIDE_MAX_ANCESTRY;
  if (needed > LJ_ARM64_SIDE_MAX_ANCESTRY) {
    if (needed > UINT16_MAX || !J->arm64_side_ancestry ||
        J->arm64_side_ancestry_size < needed) return 0;
    snapshot->parent_ancestry = J->arm64_side_ancestry;
    snapshot->parent_ancestry_capacity = J->arm64_side_ancestry_size;
  }
  return 1;
}

int lj_trace_arm64_side_parent_snapshot(jit_State *J,
	LJArm64SideParentSnapshot *snapshot)
{
  LJTraceArm64SideParentCert cert;
  TraceArm64FirstSideLoopView view, rootview;
  const TraceArm64FirstSideLoopView *rootviewp = NULL;
  const SnapShot *src;
  MSize ofs, nent, extent, i, ancestry_needed;
  global_State *g;
  int ok = 0;

  if (J == NULL || snapshot == NULL ||
	!trace_arm64_side_parent_asm_owner_base(J, NULL))
    return 0;
  cert = J->arm64_side_parent;
  g = J2G(J);
  if (!lj_gc2_smr_read_try(g))
    return 0;
  if (!trace_arm64_side_parent_revalidate_held(J, &cert, &view) ||
	view.snap == NULL || view.snapmap == NULL ||
	(MSize)cert.exitno >= view.nsnap)
	{
    goto out;
	}
  ancestry_needed = view.parent == view.rootbody ? 0u :
    trace_arm64_side_certificate_depth_held(J, view.parent);
  if (ancestry_needed == 0 && view.parent != view.rootbody) goto out;
  if (ancestry_needed > LJ_ARM64_SIDE_MAX_ANCESTRY &&
      ancestry_needed > J->arm64_side_ancestry_size) {
    MSize needed = ancestry_needed;
    if (needed > UINT16_MAX) goto out;
    needed = needed <= UINT16_MAX/2u ? needed*2u : UINT16_MAX;
    lj_gc2_smr_read_leave(g);
    J->arm64_side_ancestry = (LJArm64SideAncestor *)lj_mem_realloc(J->L,
      J->arm64_side_ancestry,
      (MSize)(J->arm64_side_ancestry_size*sizeof(LJArm64SideAncestor)),
      (MSize)(needed*sizeof(LJArm64SideAncestor)));
    J->arm64_side_ancestry_size = needed;
    if (!lj_gc2_smr_read_try(g)) return 0;
    if (!trace_arm64_side_parent_revalidate_held(J, &cert, &view) ||
        view.snap == NULL || view.snapmap == NULL ||
        (MSize)cert.exitno >= view.nsnap) goto out;
    ancestry_needed = view.parent == view.rootbody ? 0u :
      trace_arm64_side_certificate_depth_held(J, view.parent);
    if ((ancestry_needed == 0 && view.parent != view.rootbody) ||
        ancestry_needed > J->arm64_side_ancestry_size) goto out;
  }
  if (view.rootbody != view.parent) {
	TraceNo directno;
	ExitNo rootexit;
	if (!trace_arm64_side_graph_direct_ancestor(J, view.rootbody,
	      view.rootno, view.nextside, view.nchild, view.traceno,
	      &directno, &rootexit) || directno == 0 ||
	    !trace_arm64_first_side_view_acq_mode(J, view.rootno,
	      rootexit, &rootview, 1) ||
	rootview.parent != view.rootbody ||
	rootview.traceno != view.rootno)
	  {
      goto out;
	  }
    rootviewp = &rootview;
  }
  if (view.nchild >= TRACE_ARM64_SIDE_GRAPH_MAX &&
      (!trace_arm64_side_graph_valid(J, view.rootbody, view.rootno,
         view.nextside, view.nchild) ||
       !trace_arm64_side_graph_extension_allowed(
         view.nchild, ancestry_needed+1u)))
    goto out;
  src = &view.snap[cert.exitno];
  ofs = snap_mapofs_acq(src);
  nent = snap_nent_acq(src);
  if (ofs > view.nsnapmap || nent > view.nsnapmap-ofs ||
	1u+LJ_FR2 > view.nsnapmap-ofs-nent)
    goto out;
  extent = nent+1u+LJ_FR2;
  if (extent > sizeof(snapshot->map)/sizeof(snapshot->map[0]))
    goto out;
  memset(snapshot, 0, sizeof(*snapshot));
  /* The immutable admission class is the result of both root semantic and
  ** post-RA FORL proofs, including their stop+step range guard. Preserve it
  ** with this selected exit so child validators can distinguish that proof
  ** from an arbitrary parent bytecode shape. */
  snapshot->admission = view.admission;
  snapshot->parent_root_nsnap = rootviewp != NULL ? rootview.nsnap : 0;
  snapshot->root_generation = rootviewp != NULL ? rootview.root_generation :
	view.root_generation;
  if (snapshot->root_generation == 0 ||
      !trace_arm64_side_ancestry_storage(J, snapshot, ancestry_needed) ||
	  !trace_arm64_side_ancestry_capture_held(J, view.traceno,
	    view.rootno, snapshot->root_generation, snapshot->parent_ancestry,
            snapshot->parent_ancestry_capacity,
	    &snapshot->parent_ancestry_count))
	goto out;
  snapshot->parent_base = ir_load_acq(&view.ir[REF_BASE]);
  snapshot->parent_link = view.link;
  snapshot->parent_root = view.root;
  snapshot->parent_linktype = view.linktype;
  snapshot->parent_num_forl_step = rootviewp != NULL ?
	rootview.num_forl_step : view.num_forl_step;
  snapshot->parent_num_forl_valid = rootviewp != NULL ?
	rootview.num_forl_valid : view.num_forl_valid;
  if (rootviewp != NULL && bc_op(view.startins) == BC_FORL &&
      !trace_arm64_nested_forl_sources(rootviewp,
	 snapshot->parent_root_forl, &snapshot->parent_root_forl_mask))
	  goto out;
  if (rootviewp != NULL && bc_op(view.startins) == BC_FORL) {
	if (!trace_arm64_nested_forl_range_certificate(J, rootviewp,
	    &snapshot->parent_root_forl_bound_guard,
	    &snapshot->parent_root_forl_bound_constant,
	    &snapshot->parent_root_forl_bound_guard_ref,
	    &snapshot->parent_root_forl_bound_constant_ref,
	    &snapshot->parent_root_forl_stop_ref,
	    &snapshot->parent_root_forl_snapref,
	    &snapshot->parent_root_forl_nins))
	  goto out;
	snapshot->parent_root_forl_range_valid = 1;
  }
  snapshot->parent_generation =
	la_load64_acq(&view.parent->arm64_generation);
  if (snapshot->parent_generation == 0) goto out;
  snapshot->parent_nins = view.nins;
  snapshot->parent_nk = view.nk;
  snapshot->parent_nsnap = view.nsnap;
  snapshot->snap.mapofs = 0;
  snapshot->snap.ref = snap_ref_acq(src);
  snapshot->snap.mcofs = 0;
  snapshot->snap.nslots = (uint8_t)snap_nslots_acq(src);
  snapshot->snap.topslot = (uint8_t)snap_topslot_acq(src);
  snapshot->snap.nent = (uint8_t)nent;
  snapshot->snap.count = 0;  /* Mutable exit hotness is not restart state. */
  for (i = 0; i < extent; i++)
	snapshot->map[i] = snapentry_acq(&view.snapmap[ofs+i]);
  snapshot->nsnapmap = extent;
  snapshot->nslots = snap_nslots_acq(src);
  snapshot->topslot = snap_topslot_acq(src);
  snapshot->continuation = snap_pc_acq(&snapshot->map[nent]);
  snapshot->nmap_values = nent;
  for (i = 0; i < nent; i++) {
	SnapEntry sn = snapshot->map[i];
	IRRef ref = snap_ref(sn);
	if (sn == SNAP(1, SNAP_FRAME|SNAP_NORESTORE, REF_NIL))
	  continue;
	if (((sn & 0x00ff0000u) &&
	     !(rootviewp != NULL ?
	       trace_arm64_nested_forl_norestore_valid(&view, rootviewp, sn) :
	       trace_arm64_side_forl_norestore_valid(trace_ir_acq(view.parent),
	         view.nins, view.nk, snap_ref_acq(src), view.startins,
	         view.admission, sn))) ||
	    !trace_arm64_side_parent_ref_copy(trace_ir_acq(view.parent),
	      view.nins, view.nk, snap_ref_acq(src), ref,
	      &snapshot->map_values[i]))
	  goto out;
	snapshot->map_values[i].slot = snap_slot(sn);
  }
	snapshot->startins = view.startins;
	if (bc_op(view.startins) == BC_FORL) {
	  if (!trace_arm64_root_loop_interval(gco2pt(view.startpt),
	      view.startpc, view.startins, &snapshot->loop_header_pc,
	      &snapshot->loop_start_pc, &snapshot->loop_end_pc) ||
	      proto_bcpos(gco2pt(view.startpt), snapshot->continuation) <
		snapshot->loop_start_pc ||
	      proto_bcpos(gco2pt(view.startpt), snapshot->continuation) >=
		snapshot->loop_end_pc)
	    goto out;
	} else {
	  int64_t end;
	  int64_t target;
	  BCIns back;
	  snapshot->loop_header_pc =
	    proto_bcpos(gco2pt(view.startpt), view.startpc);
	  snapshot->loop_start_pc = snapshot->loop_header_pc;
	  end = (int64_t)snapshot->loop_start_pc + (int64_t)bc_j(view.startins);
	  if (end < 0 || end >= (int64_t)gco2pt(view.startpt)->sizebc)
	    goto out;
	  back = (BCIns)la_load32_acq((const uint32_t *)
	    &proto_bc(gco2pt(view.startpt))[(BCPos)end]);
	  target = end + 1 + (int64_t)bc_j(back);
	  if (bc_op(back) != BC_JMP || bc_j(back) >= 0 || target < 0 ||
	      target >= end || proto_bcpos(gco2pt(view.startpt),
		snapshot->continuation) < (MSize)target ||
	      proto_bcpos(gco2pt(view.startpt), snapshot->continuation) >=
		(MSize)end)
	    goto out;
	  snapshot->loop_start_pc = (MSize)target;
	  snapshot->loop_end_pc = (MSize)end;
	}
	if (!trace_arm64_side_parentmap(J, view.parent, cert.exitno,
	J->cur.ir, J->cur.nins, snapshot->regspmap, snapshot->bindings,
	&snapshot->nregspmap))
	goto out;
  ok = trace_arm64_side_parent_revalidate_held(J, &cert, NULL);
out:
  lj_gc2_smr_read_leave(g);
  return ok;
}

#if defined(LJ_TRACE_TEST_HELPERS) && \
    defined(LJ_ARM64_FIRST_SIDE_PUBLISH_TEST)
typedef struct TraceArm64FirstSidePublishTestState {
  uint32_t state;
  uint32_t attempts;
  uint32_t publishes;
  uint32_t failure;
  jit_State *J;
  TraceNo parent;
  TraceNo child;
  ExitNo exitno;
} TraceArm64FirstSidePublishTestState;

static TraceArm64FirstSidePublishTestState
  trace_test_arm64_first_side_publish;

static int trace_arm64_first_side_publish_test_identity(jit_State *J,
	TraceNo parent, ExitNo exitno, uint32_t state)
{
  return la_load32_acq(&trace_test_arm64_first_side_publish.state) == state &&
	trace_test_arm64_first_side_publish.J == J &&
	trace_test_arm64_first_side_publish.parent == parent &&
	trace_test_arm64_first_side_publish.exitno == exitno;
}

int lj_trace_test_arm64_first_side_publish_arm(jit_State *J,
	TraceNo parent, ExitNo exitno)
{
  uint32_t old;
  if (J == NULL || parent == 0)
    return 0;
  old = la_load32_acq(&trace_test_arm64_first_side_publish.state);
  for (;;) {
    if (old != LJ_TRACE_ARM64_FIRST_SIDE_PUBLISH_IDLE)
      return 0;
    if (la_cas32(&trace_test_arm64_first_side_publish.state, &old,
	  LJ_TRACE_ARM64_FIRST_SIDE_PUBLISH_CONFIGURING,
	  LA_ACQ_REL, LA_ACQ))
      break;
  }
  trace_test_arm64_first_side_publish.J = J;
  trace_test_arm64_first_side_publish.parent = parent;
  trace_test_arm64_first_side_publish.child = 0;
  trace_test_arm64_first_side_publish.exitno = exitno;
  la_store32_rel(&trace_test_arm64_first_side_publish.attempts, 0);
  la_store32_rel(&trace_test_arm64_first_side_publish.publishes, 0);
  la_store32_rel(&trace_test_arm64_first_side_publish.failure, 0);
  la_store32_rel(&trace_test_arm64_first_side_publish.state,
	LJ_TRACE_ARM64_FIRST_SIDE_PUBLISH_ARMED);
  return 1;
}

static int trace_arm64_first_side_publish_test_armed(jit_State *J,
	TraceNo parent, ExitNo exitno)
{
  return trace_arm64_first_side_publish_test_identity(
	J, parent, exitno, LJ_TRACE_ARM64_FIRST_SIDE_PUBLISH_ARMED);
}

static int trace_arm64_first_side_publish_test_claim(jit_State *J,
	TraceNo parent, ExitNo exitno)
{
  uint32_t expect = LJ_TRACE_ARM64_FIRST_SIDE_PUBLISH_ARMED;
  if (!trace_arm64_first_side_publish_test_armed(J, parent, exitno) ||
	!la_cas32(&trace_test_arm64_first_side_publish.state, &expect,
	  LJ_TRACE_ARM64_FIRST_SIDE_PUBLISH_ACTIVE, LA_ACQ_REL, LA_ACQ))
    return 0;
  la_store32_rel(&trace_test_arm64_first_side_publish.attempts, 1);
  return trace_arm64_first_side_publish_test_identity(
	J, parent, exitno, LJ_TRACE_ARM64_FIRST_SIDE_PUBLISH_ACTIVE);
}

static int trace_arm64_first_side_publish_test_active(jit_State *J,
	TraceNo parent, ExitNo exitno)
{
  return trace_arm64_first_side_publish_test_identity(
	J, parent, exitno, LJ_TRACE_ARM64_FIRST_SIDE_PUBLISH_ACTIVE);
}

int lj_trace_test_arm64_first_side_publish_asm_authorized(jit_State *J)
{
  return J != NULL &&
	trace_arm64_first_side_publish_test_active(J, J->parent, J->exitno) &&
	trace_arm64_side_parent_asm_owner_base(J, NULL);
}

static void trace_arm64_first_side_publish_test_failure(jit_State *J,
	uint32_t failure)
{
  uint32_t expected = 0;
  if (J != NULL && failure != 0 &&
	trace_arm64_first_side_publish_test_active(J, J->parent, J->exitno))
    (void)la_cas32(&trace_test_arm64_first_side_publish.failure, &expected,
	failure, LA_ACQ_REL, LA_ACQ);
}

static void trace_arm64_first_side_publish_test_cancel(jit_State *J)
{
  uint32_t expect = LJ_TRACE_ARM64_FIRST_SIDE_PUBLISH_ACTIVE;
  if (J != NULL &&
	la_load32_acq(&trace_test_arm64_first_side_publish.state) == expect &&
	trace_test_arm64_first_side_publish.J == J)
    (void)la_cas32(&trace_test_arm64_first_side_publish.state, &expect,
	LJ_TRACE_ARM64_FIRST_SIDE_PUBLISH_ABORTED, LA_ACQ_REL, LA_ACQ);
}

static void trace_arm64_first_side_publish_test_complete(jit_State *J,
	TraceNo child)
{
  uint32_t expect = LJ_TRACE_ARM64_FIRST_SIDE_PUBLISH_ACTIVE;
  if (LJ_UNLIKELY(J == NULL || child == 0 ||
	trace_test_arm64_first_side_publish.J != J ||
	la_load32_acq(&trace_test_arm64_first_side_publish.failure) != 0))
    abort();
  trace_test_arm64_first_side_publish.child = child;
  la_store32_rel(&trace_test_arm64_first_side_publish.publishes, 1);
  if (LJ_UNLIKELY(!la_cas32(&trace_test_arm64_first_side_publish.state,
	&expect, LJ_TRACE_ARM64_FIRST_SIDE_PUBLISH_DONE,
	LA_ACQ_REL, LA_ACQ)))
    abort();
}

int lj_trace_test_arm64_first_side_publish_read(
	LJTraceArm64FirstSidePublishProbe *out)
{
  uint32_t first, second;
  if (out == NULL)
    return 0;
  memset(out, 0, sizeof(*out));
  first = la_load32_acq(&trace_test_arm64_first_side_publish.state);
  out->state = first;
  out->attempts =
    la_load32_acq(&trace_test_arm64_first_side_publish.attempts);
  out->publishes =
    la_load32_acq(&trace_test_arm64_first_side_publish.publishes);
  out->failure =
    la_load32_acq(&trace_test_arm64_first_side_publish.failure);
  /* CONFIGURING precedes the release publication of the immutable selector
  ** payload. ACTIVE permits complete() to write child before its DONE release.
  ** Never touch either set of plain fields until the corresponding acquire
  ** state makes the read data-race-free. */
  if (first >= LJ_TRACE_ARM64_FIRST_SIDE_PUBLISH_ARMED) {
    out->parent = trace_test_arm64_first_side_publish.parent;
    out->exitno = trace_test_arm64_first_side_publish.exitno;
  }
  if (first == LJ_TRACE_ARM64_FIRST_SIDE_PUBLISH_DONE)
    out->child = trace_test_arm64_first_side_publish.child;
  second = la_load32_acq(&trace_test_arm64_first_side_publish.state);
  if (first != second)
    return 0;
  out->state = second;
  return second == LJ_TRACE_ARM64_FIRST_SIDE_PUBLISH_DONE;
}
#else
#define trace_arm64_first_side_publish_test_armed(J, parent, exitno) 0
#define trace_arm64_first_side_publish_test_claim(J, parent, exitno) 0
#define trace_arm64_first_side_publish_test_active(J, parent, exitno) 0
#define trace_arm64_first_side_publish_test_failure(J, failure) ((void)0)
#define trace_arm64_first_side_publish_test_cancel(J) ((void)0)
#define trace_arm64_first_side_publish_test_complete(J, child) ((void)0)
#endif

typedef struct TraceArm64SidePublishPlan {
  TraceVec *tracev;
  GCRef *childslot;
  GCtrace *parent;
  GCtrace *root;
  GCtrace *childbody;
  SnapShot *parentsnap;
  MCode **parent_exitslot;
  MCode *parent_fallback;
  void *parent_fallback_encoding;
  uintptr_t parent_fallback_encoding_bits;
  MCode *child_mcode;
  void *child_target_encoding;
  uintptr_t child_target_encoding_bits;
  TraceNo parentno;
  TraceNo childno;
  ExitNo exitno;
  TraceNo parent_old_head;
  uint16_t parent_old_nchild;
  MSize parent_topslot;
  MSize child_topslot;
} TraceArm64SidePublishPlan;

#if defined(LJ_TRACE_TEST_HELPERS) && defined(LJ_ARM64_SIDE_ASM_TEST)
static uint32_t trace_test_arm64_side_publish_seal_failure;
static uint32_t trace_test_arm64_side_publish_raw_negative;
#endif

static void trace_arm64_side_publish_note_failure(jit_State *J,
	uint32_t failure)
{
#if defined(LJ_TRACE_TEST_HELPERS) && defined(LJ_ARM64_SIDE_ASM_TEST)
  UNUSED(J);
  la_store32_rel(&trace_test_arm64_side_publish_seal_failure, failure);
#elif defined(LJ_TRACE_TEST_HELPERS) && \
    defined(LJ_ARM64_FIRST_SIDE_PUBLISH_TEST)
  trace_arm64_first_side_publish_test_failure(J, failure);
#else
  UNUSED(J); UNUSED(failure);
#endif
}

/* Reconstruct the exact allocator contract captured by lj_trace_alloc(). The
** token-private J->curfinal identity owns this allocation, while the stored
** counts are its only byte-geometry descriptor. They must still match the
** semantic scratch which trace_save() would copy into the same body. */
static int trace_arm64_side_publish_body_alloc_valid(jit_State *J,
	GCtrace *T, GCtrace *body)
{
  GCSize size, expected;
  SnapNo nsnap;
  IRRef nins, nk;
  MSize nsnapmap;
  if (J == NULL || T == NULL || body == NULL || body != J->curfinal ||
	  body == T ||
	  trace_nins_acq(body) != trace_nins_acq(T) ||
	  trace_nk_acq(body) != trace_nk_acq(T) ||
	  trace_nsnap_acq(body) != trace_nsnap_acq(T) ||
	  trace_nsnapmap_acq(body) != trace_nsnapmap_acq(T) ||
	  !trace_size_checked(J2G(J), body, &size, &nsnap))
    return 0;
  nins = trace_nins_acq(body);
  nk = trace_nk_acq(body);
  nsnapmap = trace_nsnapmap_acq(body);
  expected = (GCSize)((sizeof(GCtrace)+7)&~7);
  expected += (GCSize)(nins-nk) * (GCSize)sizeof(IRIns);
  expected += (GCSize)nsnap * (GCSize)sizeof(SnapShot);
  expected += (GCSize)nsnapmap * (GCSize)sizeof(SnapEntry);
  return nsnap == trace_nsnap_acq(T) && size == expected;
}

static int trace_arm64_side_parentmap(jit_State *J, GCtrace *parent,
	ExitNo exitno, IRIns *childir, IRRef nins, uint16_t *map,
	LJArm64SideParentBinding *bindings, MSize *mapp);
static int trace_arm64_side_context_from_parent(
	jit_State *J, LJArm64SideIRView *side,
	LJArm64SideParentSnapshot *copy,
	const SnapShot *snaps, const SnapEntry *snapmap, MSize nsnap,
	MSize nsnapmap, const BCIns *startpc, BCIns startins,
	GCproto *pt, const IRIns *parent_ir, IRRef parent_nins, IRRef parent_nk,
	MSize parent_nsnap, const uint16_t *parent_regspmap,
	const LJArm64SideParentBinding *parent_bindings,
	MSize parent_nregspmap, ExitNo exitno, uint32_t parent_admission,
	const TraceArm64FirstSideLoopView *rootview);

/* Validate a selected parent-map ref while parent IR is protected by the
** caller's SMR lease. Constant refs must name starts in the constant pool,
** never a KNUM/KINT64 payload; dynamic refs must precede this snapshot's IR
** watermark. Return only a bounded source copy to the child-side context. */
static int trace_arm64_side_parent_ref_copy(const IRIns *ir, IRRef nins,
	IRRef nk, IRRef snapref, IRRef ref,
	LJArm64SideParentMapValue *value)
{
  IRIns source;
  IRRef k;
  if (ir == NULL || value == NULL || nins <= REF_FIRST ||
	nins >= REF_DROP || nk == 0 || nk > REF_TRUE ||
	snapref < REF_FIRST || snapref >= nins)
	return 0;
  memset(value, 0, sizeof(*value));
  value->ref = ref;
  if (irref_isk(ref)) {
	if (ref >= REF_TRUE && ref <= REF_NIL) {
	  source = ir_load_acq(&ir[ref]);
	  if (source.o != IR_KPRI || source.t.irt != REF_NIL-ref ||
	      source.op12 != 0)
		return 0;
	} else {
	  if (ref < nk || ref >= REF_TRUE)
		return 0;
	  for (k = nk; k < REF_TRUE; k++) {
		source = ir_load_acq(&ir[k]);
		if (k == ref) {
		  if (source.o != IR_KINT && source.o != IR_KNUM &&
			  source.o != IR_KGC && source.o != IR_KPTR &&
			  source.o != IR_KNULL && source.o != IR_KINT64)
			return 0;
		  value->ref_start = 1;
		  break;
		}
		if (source.o == IR_KNUM || source.o == IR_KINT64 ||
		    source.o == IR_KGC) {
		  if (k+1u == ref)
			return 0;
		  k++;
		}
	  }
	  if (k >= REF_TRUE || k != ref)
		return 0;
	}
  } else {
	if (ref < REF_FIRST || ref >= nins || ref >= snapref)
	  return 0;
	source = ir_load_acq(&ir[ref]);
  }
  value->value = source;
  return 1;
}

/* Validate the still-private compact child and every direct destination the
** future infallible suffix will consume. The assembler marker is necessary but
** not sufficient here: replay the exact semantic/post-RA policy from immutable
** scratch and prove that the reserved child slot still names PENDING. */
static int trace_arm64_side_publish_child_valid(jit_State *J, GCtrace *T,
    const LJTraceArm64SideParentCert *cert,
    const TraceArm64FirstSideLoopView *parentview,
    TraceArm64SidePublishPlan *plan)
{
  GCtrace *body = J->curfinal;
  LJArm64SidePostRAView postra;
  LJArm64SideParentSnapshot side_snapshot;
  IRRef finalnins, semantic_nins, admitted_nins;
  MCode *mcode, *exitstub, *fallback;
  MCode **exittab;
  void *fallback_encoding;
  uintptr_t fallback_encoding_bits;
  MSize szmcode, nsnap, nexits, i;
  uint16_t parentmap[LJ_MAX_JSLOTS];
  MSize parentmap_n;
  char *compact;
  int child_link_valid = 0;

  if (T != NULL && cert != NULL) {
	TraceNo childno = trace_traceno_acq(T);
	TraceNo link = trace_link_acq(T);
	TraceLink linktype = trace_linktype_acq(T);
	MSize child_loop = trace_mcloop_acq(T);
	MSize child_size = trace_szmcode_acq(T);
	int root_tail = link == cert->root &&
	  linktype == LJ_TRLINK_ROOT && child_loop == 0;
	int natural_loop = link == childno && linktype == LJ_TRLINK_LOOP &&
	  child_loop != 0 && child_loop < child_size &&
	  (child_loop & (sizeof(MCode)-1u)) == 0 &&
	  J->pc == J->startpc && J->pc == cert->continuation;
	child_link_valid = root_tail || natural_loop;
  }

  if (T == NULL || T != &J->cur || body == NULL || cert == NULL ||
      parentview == NULL || plan == NULL || cert->tracev == NULL ||
      cert->tracev != parentview->tracev || cert->body != parentview->parent ||
      parentview->rootbody == NULL ||
      cert->parent != parentview->traceno || cert->parent != J->parent ||
      cert->root != parentview->rootno ||
      cert->exitno != J->exitno || cert->child == 0 ||
      cert->child == cert->parent ||
      trace_traceno_acq(T) != cert->child ||
      trace_root_acq(T) != cert->root ||
      !child_link_valid ||
      trace_nextroot_acq(T) != 0 ||
      trace_nextside_acq(T) != parentview->nextside ||
      trace_nchild_acq(T) != 0 || trace_spadjust_acq(T) != 0 ||
      trace_topslot_acq(T) != parentview->topslot ||
      trace_startptgco_acq(T) != parentview->startpt ||
      trace_startpc_acq(T) != cert->continuation ||
      trace_startins_acq(T) != BCINS_AD(BC_JMP, 0, 0) ||
      T->sinktags != 0 ||
      trace_arm64_admission_acq(T) != TRACE_ARM64_INT_SIDE_ADMITTED ||
      la_load8_acq(&T->unused1) != 0 ||
      trace_native_pinword_acq(T) != 0 ||
      la_load64_acq(&T->retire_epoch) != 0 ||
      trace_retired_link_acq(T) != 0 ||
      tracevec_acq(J) != cert->tracev ||
      (MSize)cert->child >= cert->tracev->sizetrace ||
      gcref_acq(cert->tracev->slot[cert->child]) !=
	(const GCobj *)LJ_TRACE_PENDING)
    goto fail_current;
  /* lj_trace_alloc() owns only compact IR storage at this boundary. Snapshot,
  ** exit-table, mcode and semantic-header ownership remain in J->cur until the
  ** future post-seal transfer. */
  finalnins = trace_nins_acq(body);
  compact = (char *)body + ((sizeof(GCtrace)+7)&~7);
  if (body->gct != (uint32_t)~LJ_TTRACE ||
      trace_traceno_acq(body) != 0 || trace_link_acq(body) != 0 ||
      trace_root_acq(body) != 0 || trace_nextroot_acq(body) != 0 ||
      trace_nextside_acq(body) != 0 || trace_nchild_acq(body) != 0 ||
      trace_startptgco_acq(body) != NULL || trace_startpc_acq(body) != NULL ||
      trace_snap_acq(body) != NULL || trace_snapmap_acq(body) != NULL ||
      trace_mcode_acq(body) != NULL || trace_exittab_acq(body) != NULL ||
      trace_exitstub_acq(body) != NULL || trace_szmcode_acq(body) != 0 ||
      la_load8_acq(&body->unused1) != 0 ||
      trace_native_pinword_acq(body) != 0 ||
      la_load64_acq(&body->retire_epoch) != 0 ||
      trace_retired_link_acq(body) != TRACE_RETIRED_LINK_UNLINKED ||
      finalnins <= REF_FIRST ||
      trace_ir_acq(body) == NULL ||
      &trace_ir_acq(body)[trace_nk_acq(body)] != (IRIns *)compact ||
      !trace_arm64_side_publish_body_alloc_valid(J, T, body))
    goto fail_body;
#ifdef LUAJIT_USE_GDBJIT
  if (trace_gdbjit_entry_acq(body) != NULL)
    goto fail_body;
#endif

  nsnap = trace_nsnap_acq(T);
  mcode = trace_mcode_acq(T);
  szmcode = trace_szmcode_acq(T);
  exittab = trace_exittab_acq(T);
  exitstub = trace_exitstub_acq(T);
  nexits = trace_exittab_nslots_acq(T);

  if (nsnap == 0 || trace_nsnapmap_acq(T) == 0 ||
      mcode == NULL || szmcode <= sizeof(MCode) ||
      (szmcode & (sizeof(MCode)-1u)) != 0 ||
      ((uintptr_t)(void *)mcode & (sizeof(MCode)-1u)) != 0 ||
      exittab == NULL || exitstub == NULL || nexits != nsnap+1u ||
      ((uintptr_t)(void *)exittab & (sizeof(void *)-1u)) != 0 ||
      (uintptr_t)(void *)exitstub <
	(uintptr_t)ARM64_EXIT_FALLBACK_WORDS*sizeof(MCode))
    {  goto fail_mcode; }
  fallback = exitstub_trace_fallback_addr_(exitstub);
  if ((uintptr_t)(void *)mcode > UINTPTR_MAX-(uintptr_t)szmcode ||
      (uintptr_t)(void *)mcode+(uintptr_t)szmcode >
	(uintptr_t)(void *)fallback ||
      (uintptr_t)(void *)fallback-
	((uintptr_t)(void *)mcode+(uintptr_t)szmcode) > sizeof(MCode))
    goto fail_layout;
  fallback_encoding = trace_exittarget_arm64_encode(J2G(J), fallback);
  fallback_encoding_bits =
    trace_arm64_first_side_pointer_bits(fallback_encoding);
  for (i = 0; i < nexits; i++)
    if (trace_arm64_first_side_pointer_bits(
	  la_loadptr_acq((void *const *)&exittab[i])) !=
	fallback_encoding_bits)
      goto fail_exittab;

  memset(&postra, 0, sizeof(postra));
  semantic_nins = finalnins-1u;
  postra.semantic.ir = trace_ir_acq(body);
  postra.semantic.snap = trace_snap_acq(T);
  postra.semantic.snapmap = trace_snapmap_acq(T);
  postra.semantic.proto_bc = proto_bc(J->pt);
  postra.semantic.nins = semantic_nins;
  postra.semantic.nk = trace_nk_acq(T);
  postra.semantic.nsnap = nsnap;
  postra.semantic.nsnapmap = trace_nsnapmap_acq(T);
  postra.semantic.proto_sizebc = J->pt->sizebc;
  postra.semantic.baseslot = J->baseslot;
  postra.semantic.root_topslot = parentview->topslot;
  postra.semantic.traceno = cert->child;
  postra.semantic.parent = cert->parent;
  postra.semantic.root = trace_root_acq(T);
  postra.semantic.root_generation = parentview->root_generation;
  postra.semantic.link = trace_link_acq(T);
  postra.semantic.exitno = cert->exitno;
  postra.semantic.startins = trace_startins_acq(T);
  postra.semantic.linktype = trace_linktype_acq(T);
  postra.semantic.sinktags = T->sinktags;
  postra.semantic.base_delta = 0;
  /* Compact storage is still unpublished and has no semantic header yet;
  ** bind the proof to the recorder-owned trace that retains the real header. */
  postra.owner = T;
  semantic_nins = finalnins-1u;
	{
	  TraceArm64FirstSideLoopView parent_rootview;
	  const TraceArm64FirstSideLoopView *parent_rootviewp = NULL;
	  if (parentview->rootbody != parentview->parent) {
	    TraceNo directno;
	    ExitNo rootexit;
	    if (!trace_arm64_side_graph_direct_ancestor(J,
		  parentview->rootbody, parentview->rootno,
		  parentview->nextside, parentview->nchild,
		  parentview->traceno, &directno, &rootexit) ||
		directno == 0 ||
		!trace_arm64_first_side_view_acq_mode(J, parentview->rootno,
		  rootexit, &parent_rootview, 1))
	      goto fail_mcode;
	    parent_rootviewp = &parent_rootview;
	  }
	if (!trace_arm64_side_parentmap(J, parentview->parent, cert->exitno,
	trace_ir_acq(T), semantic_nins, parentmap, side_snapshot.bindings,
	&parentmap_n))
	  {  goto fail_mcode; }
	if (!trace_arm64_side_context_from_parent(J, &postra.semantic,
	&side_snapshot, parentview->snap, parentview->snapmap,
	parentview->nsnap, parentview->nsnapmap, parentview->startpc,
	parentview->startins, J->pt, parentview->ir, parentview->nins,
	parentview->nk, parentview->nsnap, parentmap,
	side_snapshot.bindings, parentmap_n, cert->exitno,
	parentview->admission, parent_rootviewp))
	  {  goto fail_mcode; }
	}
  postra.parentmap = parentmap;
  postra.entry = mcode;
  postra.nins = finalnins;
  postra.stopins = parentmap_n ?
	(IRRef)(REF_FIRST+parentmap_n-1u) : REF_BASE;
  postra.orignins = semantic_nins;
  postra.spadjust = trace_spadjust_acq(T);
  postra.parent_spadjust = parentview->spadjust;
  postra.topslot = trace_topslot_acq(T);
  postra.parent_topslot = parentview->topslot;
  postra.parentmap_n = parentmap_n;
  postra.entry_words = szmcode/sizeof(MCode);
  postra.loop_mcofs = trace_mcloop_acq(T);
  postra.branch_track = (uint8_t)LJ_ABI_BRANCH_TRACK;
  if (!lj_asm_arm64_side_postra_admit(&postra, &admitted_nins) ||
      admitted_nins != semantic_nins)
    goto fail_postra;

  plan->tracev = cert->tracev;
  plan->childslot = &cert->tracev->slot[cert->child];
  plan->parent = cert->body;
  plan->root = parentview->rootbody;
  plan->childbody = body;
  plan->parentsnap = &parentview->snap[cert->exitno];
  plan->parent_exitslot = &parentview->exittab[cert->exitno];
  plan->parent_fallback = parentview->fallback;
  plan->parent_fallback_encoding = parentview->fallback_encoding;
  plan->parent_fallback_encoding_bits =
    parentview->fallback_encoding_bits;
  plan->child_mcode = mcode;
  plan->child_target_encoding =
    trace_exittarget_arm64_encode(J2G(J), mcode);
  plan->child_target_encoding_bits =
    trace_arm64_first_side_pointer_bits(plan->child_target_encoding);
  plan->parentno = cert->parent;
  plan->childno = cert->child;
  plan->exitno = cert->exitno;
  plan->parent_old_head = parentview->nextside;
  plan->parent_old_nchild = (uint16_t)parentview->nchild;
  plan->parent_topslot = parentview->snaptopslot;
  plan->child_topslot = trace_topslot_acq(T);
  return 1;

fail_current:

  trace_arm64_side_publish_note_failure(J, 1);
  return 0;
fail_body:

  trace_arm64_side_publish_note_failure(J, 2);
  return 0;
fail_mcode:

  trace_arm64_side_publish_note_failure(J, 3);
  return 0;
fail_layout:

  trace_arm64_side_publish_note_failure(J, 4);
  return 0;
fail_exittab:

  trace_arm64_side_publish_note_failure(J, 5);
  return 0;
fail_postra:

  trace_arm64_side_publish_note_failure(J, 6);
  return 0;
}

/* Build the immutable child-side context from the actual selected parent
** snapshot. This is used by publication and entry revalidation; the scalar
** semantic and post-RA walkers then inspect the child independently. */
static int trace_arm64_side_context_from_parent(
	jit_State *J, LJArm64SideIRView *side,
	LJArm64SideParentSnapshot *copy,
	const SnapShot *snaps, const SnapEntry *snapmap, MSize nsnap,
	MSize nsnapmap, const BCIns *startpc, BCIns startins,
	GCproto *pt, const IRIns *parent_ir, IRRef parent_nins, IRRef parent_nk,
	MSize parent_nsnap, const uint16_t *parent_regspmap,
	const LJArm64SideParentBinding *parent_bindings,
	MSize parent_nregspmap, ExitNo exitno, uint32_t parent_admission,
	const TraceArm64FirstSideLoopView *rootview)
{
  const SnapShot *src;
  TraceArm64FirstSideLoopView nestedview;
  MSize ofs, nent, header, start, end;
  if (!side || !copy || !pt || !parent_ir || !parent_nins || !parent_nk ||
	!parent_nsnap || !snaps || !snapmap || (MSize)exitno >= nsnap ||
	parent_nsnap != nsnap || parent_nregspmap > LJ_MAX_JSLOTS ||
	(parent_nregspmap && (!parent_regspmap || !parent_bindings)))
    return 0;
  src = &snaps[exitno];
  ofs = snap_mapofs_acq(src);
  nent = snap_nent_acq(src);
	if (parent_nregspmap > nent || nent > LJ_MAX_JSLOTS ||
	    ofs > nsnapmap || nent > nsnapmap-ofs ||
	1u+LJ_FR2 > nsnapmap-ofs-nent)
    return 0;
	/* parent_bindings may alias copy->bindings: the caller just built those
	** immutable values from the actual child SLOAD references. Clear only the
	** storage this snapshot copy owns, preserving that validated input until
	** each binding has been copied into its final slot below. */
	memset(&copy->snap, 0, sizeof(copy->snap));
	memset(copy->map, 0, sizeof(copy->map));
	memset(copy->map_values, 0, sizeof(copy->map_values));
  copy->snap.mapofs = 0;
  copy->snap.ref = snap_ref_acq(src);
  copy->snap.nslots = (uint8_t)snap_nslots_acq(src);
  copy->snap.topslot = (uint8_t)snap_topslot_acq(src);
  copy->snap.nent = (uint8_t)nent;
  copy->nsnapmap = nent+1u+LJ_FR2;
  copy->nslots = snap_nslots_acq(src);
  copy->topslot = snap_topslot_acq(src);
  copy->parent_nins = parent_nins;
  copy->parent_nk = parent_nk;
  copy->parent_nsnap = parent_nsnap;
  copy->nregspmap = parent_nregspmap;
  copy->nmap_values = nent;
  copy->admission = parent_admission;
  copy->parent_base = ir_load_acq(&parent_ir[REF_BASE]);
  copy->parent_link = 0;
  copy->parent_root = 0;
  copy->parent_linktype = LJ_TRLINK_NONE;
  copy->parent_root_nsnap = 0;
  copy->parent_generation = 0;
  copy->root_generation = rootview != NULL ? rootview->root_generation :
	side->root_generation;
  copy->parent_ancestry_count = 0;
  memset(copy->parent_root_forl, 0, sizeof(copy->parent_root_forl));
  copy->parent_root_forl_mask = 0;
  memset(&copy->parent_root_forl_bound_guard, 0,
	 sizeof(copy->parent_root_forl_bound_guard));
  memset(&copy->parent_root_forl_bound_constant, 0,
	 sizeof(copy->parent_root_forl_bound_constant));
  copy->parent_root_forl_bound_guard_ref = 0;
  copy->parent_root_forl_bound_constant_ref = 0;
  copy->parent_root_forl_stop_ref = 0;
  copy->parent_root_forl_snapref = 0;
  copy->parent_root_forl_nins = 0;
  copy->parent_root_forl_range_valid = 0;
  copy->parent_num_forl_step = 0.0;
  copy->parent_num_forl_valid = 0;
  if (parent_admission == (TRACE_ARM64_NUM_FORL_ADMITTED|
			   TRACE_ARM64_NUM_FORL_ASCENDING) ||
      parent_admission == (TRACE_ARM64_NUM_FORL_ADMITTED|
			   TRACE_ARM64_NUM_FORL_DESCENDING)) {
    if (bc_op(startins) != BC_FORL) return 0;
    if (rootview != NULL) {
      if (!rootview->num_forl_valid ||
	  rootview->admission != parent_admission) return 0;
      copy->parent_num_forl_step = rootview->num_forl_step;
    } else if (!trace_arm64_num_forl_literal_step(parent_ir, parent_nins,
	parent_nk, startins, parent_admission,
	&copy->parent_num_forl_step)) {
      return 0;
    }
    copy->parent_num_forl_valid = 1;
  }
  if (rootview != NULL) {
    copy->parent_link = rootview->traceno;
    copy->parent_root = rootview->traceno;
    copy->parent_linktype = LJ_TRLINK_ROOT;
    copy->parent_root_nsnap = rootview->nsnap;
    if (bc_op(startins) == BC_FORL &&
        !trace_arm64_nested_forl_sources(rootview,
	  copy->parent_root_forl, &copy->parent_root_forl_mask))
	  return 0;
    if (bc_op(startins) == BC_FORL &&
	!trace_arm64_nested_forl_range_certificate(J, rootview,
	  &copy->parent_root_forl_bound_guard,
	  &copy->parent_root_forl_bound_constant,
	  &copy->parent_root_forl_bound_guard_ref,
	  &copy->parent_root_forl_bound_constant_ref,
	  &copy->parent_root_forl_stop_ref,
	  &copy->parent_root_forl_snapref,
	  &copy->parent_root_forl_nins))
	  return 0;
    if (bc_op(startins) == BC_FORL)
	  copy->parent_root_forl_range_valid = 1;
  }
	if (copy->root_generation == 0) {
	  TraceVec *tv = tracevec_acq(J);
	  GCtrace *rootbody;
	  if (tv == NULL || side->root == 0 ||
	      (MSize)side->root >= tv->sizetrace)
	    return 0;
	  rootbody = traceref_fromgco_safe(gcref_acq(tv->slot[side->root]));
	  if (rootbody == NULL || trace_traceno_acq(rootbody) != side->root ||
	      trace_root_acq(rootbody) != 0)
	    return 0;
	  copy->root_generation = la_load64_acq(&rootbody->arm64_generation);
	}
  {
    GCtrace *parent = traceref_safe(J, side->parent);
    MSize needed;
    if (!parent) return 0;
    needed = side->parent == side->root ? 0u :
      trace_arm64_side_certificate_depth_held(J, parent);
    if ((needed == 0 && side->parent != side->root) ||
        !trace_arm64_side_ancestry_storage(J, copy, needed)) return 0;
  }
  if (copy->root_generation == 0 ||
	  !trace_arm64_side_ancestry_capture_held(J, side->parent,
	    side->root, copy->root_generation, copy->parent_ancestry,
            copy->parent_ancestry_capacity,
	    &copy->parent_ancestry_count))
	return 0;
  {
	TraceVec *tv = tracevec_acq(J);
	GCtrace *parent = tv != NULL && (MSize)side->parent < tv->sizetrace ?
	  traceref_fromgco_safe(gcref_acq(tv->slot[side->parent])) : NULL;
	if (parent == NULL || trace_traceno_acq(parent) != side->parent)
	  return 0;
	copy->parent_generation = la_load64_acq(&parent->arm64_generation);
	if (copy->parent_generation == 0) return 0;
  }
  memset(&nestedview, 0, sizeof(nestedview));
  if (rootview != NULL) {
    nestedview.rootbody = rootview->parent;
    nestedview.startpc = rootview->startpc;
    nestedview.startins = rootview->startins;
    nestedview.rootno = rootview->traceno;
    nestedview.ir = (IRIns *)parent_ir;
    nestedview.nins = parent_nins;
    nestedview.nk = parent_nk;
    nestedview.snapref = snap_ref_acq(src);
  }
  if (copy->nslots < 1u+LJ_FR2 || copy->topslot != pt->framesize ||
	copy->nsnapmap > sizeof(copy->map)/sizeof(copy->map[0]) ||
	copy->nregspmap > sizeof(copy->regspmap)/sizeof(copy->regspmap[0]))
	return 0;
  for (MSize i = 0; i < copy->nsnapmap; i++) {
	copy->map[i] = snapentry_acq(&snapmap[ofs+i]);
	if (i < nent) {
	  SnapEntry sn = copy->map[i];
	  IRRef ref = snap_ref(sn);
	  BCReg slot = snap_slot(sn);
	  if (slot >= copy->nslots || (i && slot <= snap_slot(copy->map[i-1])))
	    return 0;
	  if (sn == SNAP(1, SNAP_FRAME|SNAP_NORESTORE, REF_NIL))
	    continue;
		  if (((sn & 0x00ff0000u) &&
		       (rootview != NULL ?
			 !trace_arm64_nested_forl_norestore_valid(
			   &nestedview, rootview, sn) :
			 !trace_arm64_side_forl_norestore_valid(parent_ir, parent_nins,
			   parent_nk, snap_ref_acq(src), startins,
			   parent_admission, sn))) ||
	      !trace_arm64_side_parent_ref_copy(parent_ir, parent_nins,
		parent_nk, snap_ref_acq(src), ref,
		&copy->map_values[i]))
	    return 0;
	  copy->map_values[i].slot = slot;
	}
  }

	for (MSize i = 0; i < copy->nregspmap; i++) {
	RegSP rs = (RegSP)parent_regspmap[i];
	const LJArm64SideParentBinding *binding = &parent_bindings[i];
	IRIns source;
	int found = 0;
	MSize j;

	if (rs > UINT16_MAX || regsp_reg(rs) >= RID_MAX ||
	    regsp_spill(rs) != 0 || !regsp_used(rs) ||
	    binding->regsp != rs || binding->slot >= copy->nslots)
	  return 0;

	for (j = 0; j < nent; j++) {
	  SnapEntry sn = copy->map[j];
	  if (snap_slot(sn) == binding->slot && snap_ref(sn) == binding->ref) {
	    found = 1;
	    break;
	  }
	}

	if (!found || (irref_isk(binding->ref) ?
	    (binding->ref < parent_nk || binding->ref >= REF_BIAS) :
	    (binding->ref < REF_FIRST || binding->ref >= parent_nins ||
	     binding->ref >= snap_ref_acq(src))))
	  return 0;
	source = ir_load_acq(&parent_ir[binding->ref]);

	if (memcmp(&source, &binding->value, sizeof(source)) != 0 ||
	    (irt_type(source.t) != IRT_INT && irt_type(source.t) != IRT_NUM) ||
	    (irt_type(source.t) == IRT_INT ?
	     (!rset_test(RSET_GPR, regsp_reg(rs))) :
	     (!rset_test(RSET_FPR, regsp_reg(rs)))) )
	  return 0;
	copy->regspmap[i] = (uint16_t)rs;
	copy->bindings[i] = *binding;
  }

  copy->continuation = snap_pc_acq(&copy->map[nent]);
	if (bc_op(startins) == BC_FORL) {
	  if (!trace_arm64_root_loop_interval(pt, startpc, startins, &header,
	      &start, &end) || proto_bcpos(pt, copy->continuation) < start ||
	      proto_bcpos(pt, copy->continuation) >= end)
	    return 0;
	} else {
	  int64_t end64 = (int64_t)proto_bcpos(pt, startpc) +
	    (int64_t)bc_j(startins);
	  int64_t target;
	  BCIns back;
	  if (end64 < 0 || end64 >= (int64_t)pt->sizebc)
	    return 0;
	  end = (MSize)end64;
	  back = (BCIns)la_load32_acq((const uint32_t *)&proto_bc(pt)[end]);
	  target = end64 + 1 + (int64_t)bc_j(back);
	  if (bc_op(back) != BC_JMP || bc_j(back) >= 0 || target < 0 ||
	      (MSize)target >= end ||
	      proto_bcpos(pt, copy->continuation) < (MSize)target ||
	      proto_bcpos(pt, copy->continuation) >= end)
	    return 0;
	  header = proto_bcpos(pt, startpc);
	  start = (MSize)target;
	}

  copy->startins = startins;
  copy->loop_header_pc = header;
	copy->loop_start_pc = start;
  copy->loop_end_pc = end;
  side->parent_snap = &copy->snap;
  side->parent_snapmap = copy->map;
	side->parent_map_values = copy->map_values;
	side->parent_bindings = copy->bindings;
  side->parent_regspmap = copy->regspmap;
  side->parent_nins = copy->parent_nins;
  side->parent_nk = copy->parent_nk;
  side->parent_nsnap = copy->parent_nsnap;
  side->parent_nsnapmap = copy->nsnapmap;
	side->parent_nmap_values = copy->nmap_values;
  side->parent_nregspmap = copy->nregspmap;
  side->parent_nslots = copy->nslots;
  side->parent_topslot = copy->topslot;
  side->parent_continuation = copy->continuation;
  side->parent_startins = startins;
  side->parent_admission = copy->admission;
  side->parent_base = copy->parent_base;
  side->parent_link = copy->parent_link;
  side->parent_root = copy->parent_root;
  side->parent_linktype = copy->parent_linktype;
  side->parent_root_nsnap = copy->parent_root_nsnap;
  side->parent_ancestry = copy->parent_ancestry;
  side->parent_generation = copy->parent_generation;
  side->root_generation = copy->root_generation;
  side->parent_ancestry_count = copy->parent_ancestry_count;
  side->parent_ancestry_capacity = copy->parent_ancestry_capacity;
  memcpy(side->parent_root_forl, copy->parent_root_forl,
	 sizeof(side->parent_root_forl));
  side->parent_root_forl_mask = copy->parent_root_forl_mask;
  side->parent_root_forl_bound_guard =
	copy->parent_root_forl_bound_guard;
  side->parent_root_forl_bound_constant =
	copy->parent_root_forl_bound_constant;
  side->parent_root_forl_bound_guard_ref =
	copy->parent_root_forl_bound_guard_ref;
  side->parent_root_forl_bound_constant_ref =
	copy->parent_root_forl_bound_constant_ref;
  side->parent_root_forl_stop_ref = copy->parent_root_forl_stop_ref;
  side->parent_root_forl_snapref = copy->parent_root_forl_snapref;
  side->parent_root_forl_nins = copy->parent_root_forl_nins;
  side->parent_root_forl_range_valid =
	copy->parent_root_forl_range_valid;
  side->parent_num_forl_step = copy->parent_num_forl_step;
  side->parent_num_forl_valid = copy->parent_num_forl_valid;
  side->loop_header_pc = header;
	side->loop_start_pc = start;
  side->loop_end_pc = end;
  return 1;
}

/* Capture every direct destination while a short-lived SMR reader protects
** the parent generation. This remains rollback-capable and leaves no reader
** on either result. */
static LJTraceArm64SideParentResult trace_arm64_side_publish_plan_prepare(
	jit_State *J, GCtrace *T, TraceArm64SidePublishPlan *plan)
{
  LJTraceArm64SideParentCert cert;
  TraceArm64FirstSideLoopView parentview;
  global_State *g;
  LJTraceArm64SideParentResult result = LJ_TRACE_ARM64_SIDE_PARENT_RETRY;

  if (J == NULL || T == NULL || plan == NULL ||
	!trace_arm64_side_parent_asm_owner_base(J, NULL))
    return result;
  cert = J->arm64_side_parent;
  g = J2G(J);
  memset(plan, 0, sizeof(*plan));
  if (!lj_gc2_smr_read_try(g))
    return LJ_TRACE_ARM64_SIDE_PARENT_SMR_RETRY;
  if (!trace_arm64_side_parent_revalidate_held(J, &cert, &parentview)) {
    trace_arm64_side_publish_note_failure(J, 7);
  } else if (trace_arm64_side_publish_child_valid(
	J, T, &cert, &parentview, plan)) {
    result = LJ_TRACE_ARM64_SIDE_PARENT_OK;
  }
  lj_gc2_smr_read_leave(g);
  return result;
}

#if defined(LJ_TRACE_TEST_HELPERS) && defined(LJ_ARM64_SIDE_ASM_TEST)
/* Final one-shot lifetime/topology seal. Success leaves state=PUBLISH and the
** one-shot SMR reader held: the future infallible suffix must retain it through
** the final parent-exit CAS. Failure leaves no reader. The unchanged low
** recorder token plus non-abortable state prevent logical retirement while
** the reader protects every direct plan pointer from physical reclamation. */
static LJTraceArm64SideParentResult trace_arm64_side_publish_seal(
    jit_State *J, GCtrace *T, TraceArm64SidePublishPlan *plan)
{
  LJTraceArm64SideParentCert cert;
  TraceArm64FirstSideLoopView parentview;
  global_State *g;
  LJTraceArm64SideParentResult result = LJ_TRACE_ARM64_SIDE_PARENT_RETRY;
  if (J == NULL || T == NULL || plan == NULL ||
      !trace_arm64_side_parent_asm_owner_base(J, NULL))
    return result;
  la_store32_rel(&trace_test_arm64_side_publish_seal_failure, 0);
  cert = J->arm64_side_parent;
  g = J2G(J);
  memset(plan, 0, sizeof(*plan));
  if (!lj_gc2_smr_read_try(g))
    return LJ_TRACE_ARM64_SIDE_PARENT_SMR_RETRY;
  if (!trace_arm64_side_parent_revalidate_held(J, &cert, &parentview)) {
    la_store32_rel(&trace_test_arm64_side_publish_seal_failure, 7);
  } else if (trace_arm64_side_publish_child_valid(
      J, T, &cert, &parentview, plan)) {
    if (!trace_arm64_side_parent_asm_owner_exact(
          J, cert.parent, cert.exitno, cert.continuation)) {
      la_store32_rel(&trace_test_arm64_side_publish_seal_failure, 8);
    } else if (!lj_trace_state_publish_try(J)) {
      la_store32_rel(&trace_test_arm64_side_publish_seal_failure, 9);
    } else {
      result = LJ_TRACE_ARM64_SIDE_PARENT_OK;
    }
  }
  if (result != LJ_TRACE_ARM64_SIDE_PARENT_OK)
    lj_gc2_smr_read_leave(g);
  return result;
}

#if LJ_ABI_PAUTH
/* Substitute the stripped fallback address with a signature produced from a
** deliberately different discriminator. The raw child-slot check must reject
** it before PUBLISH, release its reader, and leave every private owner intact. */
static int trace_arm64_side_publish_raw_negative_test(jit_State *J, GCtrace *T)
{
  TraceArm64SidePublishPlan plan;
  LJTraceArm64SideParentResult result;
  MCode **exittab = trace_exittab_acq(T);
  MCode *fallback;
  void *saved, *wrong = NULL;
  MSize nexits = trace_exittab_nslots_acq(T);
  uintptr_t saved_bits, wrong_bits = 0, expected_bits;
  uint32_t readers, salt;
  int ok;

  if (J == NULL || T == NULL || exittab == NULL || nexits == 0 ||
	  trace_exitstub_acq(T) == NULL)
    return 0;
  fallback = exitstub_trace_fallback_addr_(trace_exitstub_acq(T));
  saved = la_loadptr_acq((void *const *)&exittab[0]);
  saved_bits = trace_arm64_first_side_pointer_bits(saved);
  expected_bits = trace_arm64_first_side_pointer_bits(
    trace_exittarget_arm64_encode(J2G(J), fallback));
  if (saved_bits != expected_bits)
    return 0;
  for (salt = 1; salt <= 64u; salt++) {
    uintptr_t discriminator =
	  ptrauth_blend_discriminator((void *)J, (uintptr_t)salt);
    ASMFunction signedtarget = ptrauth_sign_unauthenticated(
	  ptrauth_nop_cast(ASMFunction, fallback),
	  ptrauth_key_function_pointer, discriminator);
    wrong = ptrauth_nop_cast(void *, signedtarget);
    wrong_bits = trace_arm64_first_side_pointer_bits(wrong);
    if (wrong_bits != saved_bits)
      break;
  }
  if (salt > 64u || wrong_bits == saved_bits) return 0;
  {
    ASMFunction signedwrong = ptrauth_nop_cast(ASMFunction, wrong);
    if (ptrauth_nop_cast(MCode *, lj_ptr_strip(signedwrong)) != fallback)
      return 0;
  }

  readers = gc2_smr_readers_acq(J2G(J));
  la_storeptr_rel((void **)&exittab[0], wrong);
  result = trace_arm64_side_publish_seal(J, T, &plan);
  ok = result != LJ_TRACE_ARM64_SIDE_PARENT_OK &&
	la_load32_acq(&trace_test_arm64_side_publish_seal_failure) == 5u &&
	lj_trace_state_load(J) == LJ_TRACE_ASM &&
	gc2_smr_readers_acq(J2G(J)) == readers &&
	J->curfinal != NULL &&
	tracevec_acq(J) == J->arm64_side_parent.tracev &&
	gcref_acq(J->arm64_side_parent.tracev->slot[
	  J->arm64_side_parent.child]) == (const GCobj *)LJ_TRACE_PENDING;
  if (result == LJ_TRACE_ARM64_SIDE_PARENT_OK) {
    uint32_t expect = (uint32_t)LJ_TRACE_PUBLISH;
    if (!la_cas32((uint32_t *)&J->state, &expect, (uint32_t)LJ_TRACE_ASM,
		  LA_ACQ_REL, LA_ACQ))
      abort();
    lj_gc2_smr_read_leave(J2G(J));
    ok = 0;
  }
  la_storeptr_rel((void **)&exittab[0], saved);
  if (trace_arm64_first_side_pointer_bits(
	la_loadptr_acq((void *const *)&exittab[0])) != saved_bits ||
	  gc2_smr_readers_acq(J2G(J)) != readers ||
	  lj_trace_state_load(J) != LJ_TRACE_ASM)
    ok = 0;
  return ok;
}
#endif

int lj_trace_test_arm64_side_publish_seal(jit_State *J, GCtrace *T)
{
  TraceArm64SidePublishPlan plan;
  LJTraceArm64SideParentResult result;
  uint32_t expect;
  int ok;
  la_store32_rel(&trace_test_arm64_side_publish_raw_negative, 0);
  result = trace_arm64_side_publish_seal(J, T, &plan);
  if (result != LJ_TRACE_ARM64_SIDE_PARENT_OK)
    return 0;
  ok = lj_trace_state_load(J) == LJ_TRACE_PUBLISH &&
    plan.tracev == J->arm64_side_parent.tracev &&
    plan.parent == J->arm64_side_parent.body &&
    plan.childbody == J->curfinal &&
    plan.childno == trace_traceno_acq(T) &&
    plan.parentno == J->parent && plan.exitno == J->exitno &&
    plan.childslot == &plan.tracev->slot[plan.childno] &&
    gcref_acq(*plan.childslot) == (const GCobj *)LJ_TRACE_PENDING &&
    plan.parentsnap == &trace_snap_acq(plan.parent)[plan.exitno] &&
    plan.parent_exitslot == &trace_exittab_acq(plan.parent)[plan.exitno] &&
    trace_arm64_first_side_pointer_bits(
	la_loadptr_acq((void *const *)plan.parent_exitslot)) ==
      plan.parent_fallback_encoding_bits &&
    plan.parent_fallback_encoding_bits ==
      trace_arm64_first_side_pointer_bits(
	trace_exittarget_arm64_encode(J2G(J), plan.parent_fallback)) &&
    plan.child_mcode == trace_mcode_acq(T) &&
    plan.child_target_encoding_bits ==
      trace_arm64_first_side_pointer_bits(
	trace_exittarget_arm64_encode(J2G(J), trace_mcode_acq(T))) &&
    gc2_smr_readers_acq(J2G(J)) == 1;
  if (!ok)
    la_store32_rel(&trace_test_arm64_side_publish_seal_failure, 10);
  /* Exercise the post-CAS half of the same-word race: an asynchronous abort
  ** after the seal must leave PUBLISH intact. No irreversible action has run in
  ** this test-only checkpoint, so restore ASM with an exact CAS before the
  ** mandatory pre-trace_stop abort discards the scratch. */
  lj_trace_state_abort(J);
  if (lj_trace_state_load(J) != LJ_TRACE_PUBLISH)
    ok = 0;
  expect = (uint32_t)LJ_TRACE_PUBLISH;
  if (!la_cas32((uint32_t *)&J->state, &expect, (uint32_t)LJ_TRACE_ASM,
		LA_ACQ_REL, LA_ACQ)) {
    lj_assertJ(0, "test-only ARM64 publication seal restore lost");
    abort();
  }
  lj_gc2_smr_read_leave(J2G(J));
  ok = ok && lj_trace_state_load(J) == LJ_TRACE_ASM &&
    gc2_smr_readers_acq(J2G(J)) == 0;
#if LJ_ABI_PAUTH
  if (ok && trace_arm64_side_publish_raw_negative_test(J, T)) {
    la_store32_rel(&trace_test_arm64_side_publish_raw_negative, 1);
    la_store32_rel(&trace_test_arm64_side_publish_seal_failure, 0);
  } else {
    la_store32_rel(&trace_test_arm64_side_publish_seal_failure, 11);
    ok = 0;
  }
#endif
  return ok;
}

uint32_t lj_trace_test_arm64_side_publish_seal_failure(void)
{
  return la_load32_acq(&trace_test_arm64_side_publish_seal_failure);
}

uint32_t lj_trace_test_arm64_side_publish_raw_negative(void)
{
  return la_load32_acq(&trace_test_arm64_side_publish_raw_negative);
}
#endif

typedef struct TraceArm64FirstChildEntryView {
  TraceVec *tracev;
  GCtrace *body;
  GCobj *startpt;
  const BCIns *startpc;
  IRIns *ir;
  SnapShot *snap;
  SnapEntry *snapmap;
  MCode *mcode;
  MCode **exittab;
  MCode *exitstub;
  void *parent_target;
  uintptr_t parent_target_bits;
  uint64_t retire_epoch;
  MSize szmcode;
  MSize topslot;
  MSize spadjust;
  MSize nsnap;
  MSize nsnapmap;
  IRRef nins;
  IRRef nk;
  TraceNo traceno;
  TraceNo root;
  TraceNo link;
  TraceNo nextroot;
  TraceNo nextside;
  MSize nchild;
  TraceLink linktype;
  uint32_t admission;
  uint8_t flags;
  uint8_t parent_snap_topslot;
  uint8_t parent_snap_count;
  ExitNo parent_exitno;
#if LJ_ABI_PAUTH
  uintptr_t mcauth_bits;
#endif
} TraceArm64FirstChildEntryView;

static int trace_arm64_side_certificate_valid_held(jit_State *J,
	GCtrace *T);
static int trace_arm64_side_certificate_sealed_valid_held(jit_State *J,
	GCtrace *T);
static int trace_arm64_side_certificate_local_valid_held(jit_State *J,
	GCtrace *T);
static int trace_arm64_side_parent_edge_valid_held(jit_State *J,
	GCtrace *child, TraceNo parentno, int allow_pending);

/* A direct side may itself have nested exits patched to nested children.
** The root owns those children in its flattened side list, but each child's
** IR_BASE still names this direct side and its selected exit. */
static int trace_root_entry_nested_exit_target_valid(jit_State *J,
	GCtrace *root, TraceNo rootno, TraceNo parentno, ExitNo exitno,
	const TraceArm64LoopView *rootview, uintptr_t target_bits)
{
  TraceVec *tv = tracevec_acq(J);
  TraceNo childno = rootview->nextside;
  MSize i, found = 0;
  if (tv == NULL || root == NULL || rootno == 0 || parentno == 0 ||
	(MSize)rootno >= tv->sizetrace ||
	rootview->nchild == 0 || rootview->nchild > tv->sizetrace ||
	gcref_acq(tv->slot[rootno]) != obj2gco(root))
    return 0;
  for (i = 0; i < rootview->nchild; i++) {
    GCtrace *child;
    IRIns base;
    if (childno == 0 || childno == rootno ||
	(MSize)childno >= tv->sizetrace)
      return 0;
    child = traceref_fromgco_safe(gcref_acq(tv->slot[childno]));
    if (!trace_runnable_acq(child, childno) ||
	trace_root_acq(child) != rootno || trace_ir_acq(child) == NULL ||
	trace_nins_acq(child) <= REF_BASE ||
	trace_nins_acq(child) >= REF_DROP)
      return 0;
    base = ir_load_acq(&trace_ir_acq(child)[REF_BASE]);
    if (base.o != IR_BASE || base.t.irt != IRT_PGC)
      return 0;
    if ((TraceNo)base.op1 == parentno && (ExitNo)base.op2 == exitno) {
	if (!trace_arm64_side_certificate_valid_held(J, child) ||
	    child->arm64_side_cert.parentno != parentno ||
	    child->arm64_side_cert.rootno != rootno ||
	    child->arm64_side_cert.exitno != exitno ||
	    trace_arm64_first_side_pointer_bits(
	      trace_exittarget_arm64_encode(J2G(J), trace_mcode_acq(child))) !=
	      target_bits || ++found != 1)
	  return 0;
    }
    childno = trace_nextside_acq(child);
  }
  return found == 1 && childno == 0 &&
	tracevec_acq(J) == tv &&
	gcref_acq(tv->slot[rootno]) == obj2gco(root) &&
	trace_nchild_acq(root) == rootview->nchild &&
	trace_nextside_acq(root) == rootview->nextside;
}
#if defined(LJ_TRACE_TEST_HELPERS) && \
    (defined(LJ_ARM64_SIDE_ASM_TEST) || \
     defined(LJ_ARM64_FIRST_SIDE_PUBLISH_TEST))
static int trace_arm64_side_certificate_mutation_test_held(jit_State *J,
	GCtrace *T);
#endif

static int trace_root_entry_first_child_view_equal(
	const TraceArm64FirstChildEntryView *a,
	const TraceArm64FirstChildEntryView *b)
{
  return a->tracev == b->tracev && a->body == b->body &&
	a->startpt == b->startpt && a->startpc == b->startpc &&
	a->ir == b->ir && a->snap == b->snap && a->snapmap == b->snapmap &&
	a->mcode == b->mcode && a->exittab == b->exittab &&
	a->exitstub == b->exitstub &&
	a->parent_target_bits == b->parent_target_bits &&
	a->retire_epoch == b->retire_epoch && a->szmcode == b->szmcode &&
	a->topslot == b->topslot && a->spadjust == b->spadjust &&
	a->nsnap == b->nsnap && a->nsnapmap == b->nsnapmap &&
	a->nins == b->nins && a->nk == b->nk &&
	a->traceno == b->traceno && a->root == b->root &&
	a->link == b->link && a->nextroot == b->nextroot &&
	a->nextside == b->nextside && a->nchild == b->nchild &&
	a->linktype == b->linktype && a->admission == b->admission &&
	a->flags == b->flags &&
	a->parent_snap_topslot == b->parent_snap_topslot &&
	a->parent_snap_count == b->parent_snap_count &&
	a->parent_exitno == b->parent_exitno
#if LJ_ABI_PAUTH
	&& a->mcauth_bits == b->mcauth_bits
#endif
	;
}

/* Recompute the child's inherited register map from the selected parent
** snapshot. Validate all child slots before calling lj_snap_regspmap(), whose
** assertions assume each requested slot exists in that snapshot. */
static int trace_arm64_side_parentmap(jit_State *J, GCtrace *parent,
	ExitNo exitno, IRIns *childir, IRRef nins, uint16_t *map,
	LJArm64SideParentBinding *bindings, MSize *mapp)
{
  IRIns temp[LJ_MAX_JSLOTS+1];
  SnapShot *snap;
  SnapEntry *snapmap;
  MSize nsnap, nsnapmap, ofs, nent, i, n = 0;
  IRRef ref;
  IRIns *end;
  IRIns *parent_ir;
  if (J == NULL || parent == NULL || childir == NULL || map == NULL ||
	bindings == NULL || mapp == NULL || nins <= REF_FIRST ||
	(parent_ir = trace_ir_acq(parent)) == NULL ||
	trace_nins_acq(parent) <= REF_FIRST ||
	trace_nins_acq(parent) >= REF_DROP ||
	trace_nk_acq(parent) == 0 || trace_nk_acq(parent) > REF_TRUE)
    return 0;
  nsnap = trace_nsnap_acq(parent);
  nsnapmap = trace_nsnapmap_acq(parent);
  if ((MSize)exitno >= nsnap || nsnapmap == 0 ||
	(snap = trace_snap_acq(parent)) == NULL ||
	(snapmap = trace_snapmap_acq(parent)) == NULL)
    return 0;
  snap += exitno;
  ofs = snap_mapofs_acq(snap);
  nent = snap_nent_acq(snap);
  if (ofs > nsnapmap || nent > nsnapmap-ofs ||
	1u+LJ_FR2 > nsnapmap-ofs-nent || nent > LJ_MAX_JSLOTS)
    return 0;
  for (ref = REF_FIRST; ref < nins; ref++) {
    IRIns p = ir_load_acq(&childir[ref]);
    if (p.o != IR_SLOAD || !(p.op2 & IRSLOAD_PARENT))
	break;
    if (n >= LJ_MAX_JSLOTS)
	return 0;
    for (i = 0; i < nent; i++) {
	SnapEntry sn = snapentry_acq(&snapmap[ofs+i]);
	if (snap_slot(sn) == p.op1)
	  break;
    }
	  if (i == nent)
	return 0;
	{
	  SnapEntry sn = snapentry_acq(&snapmap[ofs+i]);
	  IRRef value = snap_ref(sn);
	  IRIns source;
	  IRRef k;
	  if (irref_isk(value)) {
	    int valid = 0;
	    if (value >= REF_TRUE && value <= REF_NIL) {
	      source = ir_load_acq(&parent_ir[value]);
	      valid = source.o == IR_KPRI && source.t.irt == REF_NIL-value &&
		      source.op12 == 0;
	    } else if (value >= trace_nk_acq(parent) && value < REF_TRUE) {
	      for (k = trace_nk_acq(parent); k < REF_TRUE; k++) {
		source = ir_load_acq(&parent_ir[k]);
		if (k == value) {
		  valid = source.o == IR_KINT || source.o == IR_KNUM ||
			  source.o == IR_KGC || source.o == IR_KPTR ||
			  source.o == IR_KNULL || source.o == IR_KINT64;
		  break;
		}
		if (source.o == IR_KNUM || source.o == IR_KINT64 ||
		    source.o == IR_KGC) {
		  if (k+1u == value) break;
		  k++;
		}
	      }
	    }
	    if (!valid) return 0;
	  } else {
	    if (value < REF_FIRST || value >= trace_nins_acq(parent) ||
		value >= snap_ref_acq(snap))
	      return 0;
	    source = ir_load_acq(&parent_ir[value]);
	  }
	  bindings[n].slot = p.op1;
	  bindings[n].ref = value;
	  bindings[n].value = source;
	}
    temp[n++] = p;
  }
  /* A side may not need every value represented by the parent exit map. */
  if (!n) {
    *mapp = 0;
    return 1;
  }
  memset(&temp[n], 0, sizeof(temp[n]));
  end = lj_snap_regspmap(J, parent, exitno, temp);
  if (end != &temp[n])
    return 0;
  for (i = 0; i < n; i++) {
    RegSP rs = temp[i].prev;
    if (!regsp_used(rs))
	return 0;
    map[i] = (uint16_t)rs;
	bindings[i].regsp = (uint16_t)rs;
  }
  *mapp = n;
  return 1;
}

#if defined(LJ_TRACE_TEST_HELPERS)
/* Test copied real side traces through both validators independently. The
** semantic copy ends at the pre-RA extent returned by the post-RA parser; the
** complete allocator view remains intact for post-RA validation. */
static int trace_test_side_knum_boundary(const IRIns *ir, IRRef nk,
    IRRef nins, IRRef target)
{
  IRRef ref;
  if (!ir || nins <= REF_FIRST || target < nk || target >= REF_TRUE ||
      target >= nins-1u)
    return 0;
  for (ref = nk; ref < REF_TRUE && ref < nins; ref++) {
    IRIns constant = ir_load_acq(&ir[ref]);
    if (ref == target)
      return constant.o == IR_KNUM && constant.t.irt == IRT_NUM;
    if (constant.o == IR_KNUM || constant.o == IR_KGC ||
	constant.o == IR_KKPTR)
      ref++;
  }
  return 0;
}

static int trace_test_side_scalar_copy(jit_State *J, GCtrace *child,
    unsigned mutation, int *sem_ok, int *post_ok)
{
  TraceArm64FirstSideLoopView parentview;
  TraceArm64FirstSideLoopView rootview;
  const TraceArm64FirstSideLoopView *rootviewp = NULL;
  LJArm64SideParentSnapshot parentcopy;
  LJArm64SideIRView side, semside;
  LJArm64PostRAView postra;
  LJArm64IRReject reject;
  GCtrace childcopy, postowner;
  jit_State jcopy;
  IRIns *source, *ir;
  SnapShot *snap;
  SnapEntry *snapmap;
  LJArm64SideAncestor *ancestry_copy = NULL;
  uint16_t parentmap[LJ_MAX_JSLOTS];
  LJArm64SideParentBinding bindings[LJ_MAX_JSLOTS];
  MSize nins, nk, nsnap, nsnapmap, parentmap_n = 0, i;
  IRRef semantic_nins = 0, loopref = 0, arith = 0, sloadref = 0;
  IRRef forladd = 0, forlcmp = 0, forlguard = 0, badstepref = 0, conststop = 0;
  IRRef numforladd = 0, numforlcmp = 0, numforlstepref = 0;
  int32_t forlstep = 0, forlbound = 0;
  lua_Number numforlstep = 0.0;
  GCproto *pt;
  int sem_base, post_base;

  if (!J || !child || !sem_ok || !post_ok ||
      !(source = trace_ir_acq(child)) ||
      (nins = trace_nins_acq(child)) <= REF_FIRST || nins >= REF_DROP ||
      (nk = trace_nk_acq(child)) == 0 || nk > REF_TRUE || nk >= nins ||
      (nsnap = trace_nsnap_acq(child)) == 0 ||
      (nsnapmap = trace_nsnapmap_acq(child)) == 0 ||
      nsnap > 4096 || nsnapmap > 65536 || nins > REF_BASE+8192 ||
      !(pt = trace_startpt_acq(child)))
    return 0;
  if (!lj_gc2_smr_read_try(J2G(J)))
    return 0;
	{
	  TraceNo parentno = (TraceNo)ir_load_acq(&source[REF_BASE]).op1;
	  ExitNo parentexit = (ExitNo)ir_load_acq(&source[REF_BASE]).op2;
	  GCtrace *parentbody = traceref_safe(J, parentno);
	  int parentview_ok = 0;
	  if (parentbody != NULL && trace_root_acq(parentbody) == 0) {
	    parentview_ok = trace_arm64_first_side_view_acq_mode(J, parentno,
	      parentexit, &parentview, 1);
	  } else if (parentbody != NULL &&
		 trace_arm64_side_certificate_valid_held(J, child)) {
	    TraceVec *tv = tracevec_acq(J);
	    TraceNo rootno = trace_root_acq(child), directno;
	    ExitNo rootexit;
	    GCtrace *rootbody = tv != NULL && (MSize)rootno < tv->sizetrace ?
	      traceref_safe(J, rootno) : NULL;
	    int direct_ok = rootbody != NULL &&
	      trace_arm64_side_graph_direct_ancestor(J, rootbody, rootno,
	        trace_nextside_acq(rootbody), trace_nchild_acq(rootbody), parentno,
	        &directno, &rootexit) && directno != 0;
	    int rootview_ok = 0;
	    if (direct_ok) {
	      memset(&rootview, 0, sizeof(rootview));
	      rootview.tracev = tv;
	      rootview.parent = rootbody;
	      rootview.rootbody = rootbody;
	      rootview.startpt = trace_startptgco_acq(rootbody);
	      rootview.startpc = trace_startpc_acq(rootbody);
	      rootview.startins = trace_startins_acq(rootbody);
	      rootview.ir = trace_ir_acq(rootbody);
	      rootview.nins = trace_nins_acq(rootbody);
	      rootview.nk = trace_nk_acq(rootbody);
	      rootview.snap = trace_snap_acq(rootbody);
	      rootview.snapmap = trace_snapmap_acq(rootbody);
	      rootview.mcode = trace_mcode_acq(rootbody);
	      rootview.exittab = trace_exittab_acq(rootbody);
	      rootview.exitstub = trace_exitstub_acq(rootbody);
	      rootview.szmcode = trace_szmcode_acq(rootbody);
	      rootview.topslot = trace_topslot_acq(rootbody);
	      rootview.spadjust = trace_spadjust_acq(rootbody);
	      rootview.nsnap = trace_nsnap_acq(rootbody);
	      rootview.nsnapmap = trace_nsnapmap_acq(rootbody);
	      rootview.traceno = rootno;
	      rootview.rootno = rootno;
	      rootview.root = 0;
	      rootview.link = trace_link_acq(rootbody);
	      rootview.nextside = trace_nextside_acq(rootbody);
	      rootview.nchild = trace_nchild_acq(rootbody);
	      rootview.linktype = trace_linktype_acq(rootbody);
	      rootview.root_generation = la_load64_acq(&rootbody->arm64_generation);
	      rootview.admission = trace_arm64_admission_acq(rootbody);
	      rootview.exitno = rootexit;
	      if (rootview.snap != NULL && rootexit < rootview.nsnap) {
		SnapShot *rootsnap = &rootview.snap[rootexit];
		rootview.mapofs = snap_mapofs_acq(rootsnap);
		rootview.nent = snap_nent_acq(rootsnap);
		rootview.snapref = snap_ref_acq(rootsnap);
		rootview.nslots = snap_nslots_acq(rootsnap);
		rootview.snaptopslot = snap_topslot_acq(rootsnap);
		rootview.continuationins = (BCIns)la_load32_acq(
		  (const uint32_t *)rootview.startpc);
	      }
	      rootview_ok = rootview.snap != NULL && rootview.exittab != NULL &&
		rootview.exitno < rootview.nsnap &&
		rootview.root_generation != 0;
	      if (rootview_ok) rootviewp = &rootview;
	    }
	    parentview_ok = rootview_ok;
	    if (parentview_ok) {
	      memset(&parentview, 0, sizeof(parentview));
	      parentview.tracev = tv;
	      parentview.parent = parentbody;
	      parentview.rootbody = rootbody;
	      parentview.startpt = rootview.startpt;
	      parentview.startpc = rootview.startpc;
	      parentview.startins = rootview.startins;
	      parentview.ir = trace_ir_acq(parentbody);
	      parentview.nins = trace_nins_acq(parentbody);
	      parentview.nk = trace_nk_acq(parentbody);
	      parentview.snap = trace_snap_acq(parentbody);
	      parentview.snapmap = trace_snapmap_acq(parentbody);
	      parentview.mcode = trace_mcode_acq(parentbody);
	      parentview.exittab = trace_exittab_acq(parentbody);
	      parentview.exitstub = trace_exitstub_acq(parentbody);
	      parentview.szmcode = trace_szmcode_acq(parentbody);
	      parentview.topslot = trace_topslot_acq(parentbody);
	      parentview.nsnap = trace_nsnap_acq(parentbody);
	      parentview.nsnapmap = trace_nsnapmap_acq(parentbody);
	      parentview.traceno = parentno;
	      parentview.root = rootno;
	      parentview.rootno = rootno;
	      parentview.link = trace_link_acq(parentbody);
	      parentview.nextside = rootview.nextside;
	      parentview.nchild = rootview.nchild;
	      parentview.linktype = trace_linktype_acq(parentbody);
	      parentview.root_generation = rootview.root_generation;
	      parentview.admission = rootview.admission;
	      parentview.parent_admission = trace_arm64_admission_acq(parentbody);
	      parentview.flags = la_load8_acq(&parentbody->unused1);
	      parentview.sinktags = parentbody->sinktags;
	      parentview.exitno = parentexit;
	    }
	  }
	  if (!parentview_ok) {
    lj_gc2_smr_read_leave(J2G(J));
    return 0;
  }
	}
  if (parentview.rootbody != parentview.parent && rootviewp == NULL) {
    TraceNo directno;
    ExitNo rootexit;
    if (!trace_arm64_side_graph_direct_ancestor(J, parentview.rootbody,
	  parentview.rootno, parentview.nextside, parentview.nchild,
	  parentview.traceno, &directno, &rootexit) || directno == 0 ||
	!trace_arm64_first_side_view_acq_mode(J, parentview.rootno, rootexit,
	  &rootview, 1)) {
	  lj_gc2_smr_read_leave(J2G(J));
	  return 0;
	}
	rootviewp = &rootview;
  }
  memset(&side, 0, sizeof(side));
  side.parent = (TraceNo)ir_load_acq(&source[REF_BASE]).op1;
  side.root = trace_root_acq(child);
  side.traceno = trace_traceno_acq(child);
  side.exitno = (ExitNo)ir_load_acq(&source[REF_BASE]).op2;
  side.root_generation = parentview.root_generation;
  ir = (IRIns *)calloc(nins, sizeof(*ir));
  snap = (SnapShot *)malloc(nsnap*sizeof(*snap));
  snapmap = (SnapEntry *)malloc(nsnapmap*sizeof(*snapmap));
  if (!ir || !snap || !snapmap) {
    free(ir); free(snap); free(snapmap);
    lj_gc2_smr_read_leave(J2G(J));
    return 0;
  }
  memcpy(&ir[nk], &source[nk], (nins-nk)*sizeof(*ir));
  memcpy(snap, trace_snap_acq(child), nsnap*sizeof(*snap));
  memcpy(snapmap, trace_snapmap_acq(child), nsnapmap*sizeof(*snapmap));
  for (i = REF_FIRST; i < nins; i++) {
    IRIns p = ir_load_acq(&ir[i]);
    if (p.o == IR_ADD || p.o == IR_ADDOV || p.o == IR_SUB ||
	p.o == IR_SUBOV || p.o == IR_MUL || p.o == IR_MULOV) {
      arith = (IRRef)i;
      break;
    }
  }
  for (i = REF_FIRST; i < nins; i++) {
    IRIns p = ir_load_acq(&ir[i]);
    if (p.o == IR_SLOAD) {
      sloadref = (IRRef)i;
      break;
    }
  }
  { int mapok = arith && trace_arm64_side_parentmap(J, parentview.parent,
	  (ExitNo)ir_load_acq(&source[REF_BASE]).op2, ir, nins,
	  parentmap, bindings, &parentmap_n);
	int ctxok = mapok && trace_arm64_side_context_from_parent(J, &side, &parentcopy,
	  parentview.snap, parentview.snapmap, parentview.nsnap,
	  parentview.nsnapmap, parentview.startpc, parentview.startins,
	  pt, parentview.ir, parentview.nins, parentview.nk,
	  parentview.nsnap, parentmap, bindings, parentmap_n,
	  (ExitNo)ir_load_acq(&source[REF_BASE]).op2, parentview.admission,
	  rootviewp);
    if (!ctxok) {
    free(ir); free(snap); free(snapmap);
    lj_gc2_smr_read_leave(J2G(J));
    return 0;
    }
  }
  if (parentcopy.parent_ancestry_count > LJ_ARM64_SIDE_MAX_ANCESTRY) {
    size_t bytes = parentcopy.parent_ancestry_count*sizeof(LJArm64SideAncestor);
    ancestry_copy = (LJArm64SideAncestor *)malloc(bytes);
    if (!ancestry_copy) {
      free(ir); free(snap); free(snapmap);
      lj_gc2_smr_read_leave(J2G(J));
      return 0;
    }
    memcpy(ancestry_copy, parentcopy.parent_ancestry, bytes);
    side.parent_ancestry = ancestry_copy;
    side.parent_ancestry_capacity = parentcopy.parent_ancestry_count;
  }
  side.ir = ir;
  side.snap = snap;
  side.snapmap = snapmap;
  side.proto_bc = proto_bc(pt);
  side.nins = nins;
  side.nk = nk;
  side.nsnap = nsnap;
  side.nsnapmap = nsnapmap;
  side.proto_sizebc = pt->sizebc;
  side.baseslot = 1u+LJ_FR2;
  side.root_topslot = parentview.topslot;
  side.traceno = trace_traceno_acq(child);
  side.parent = (TraceNo)ir_load_acq(&source[REF_BASE]).op1;
  side.root = trace_root_acq(child);
  side.link = trace_link_acq(child);
  side.exitno = (ExitNo)ir_load_acq(&source[REF_BASE]).op2;
  side.startins = trace_startins_acq(child);
  side.linktype = trace_linktype_acq(child);
  side.sinktags = child->sinktags;
  side.base_delta = 0;

  memcpy(&childcopy, child, sizeof(childcopy));
  childcopy.ir = ir;
  childcopy.snap = snap;
  childcopy.snapmap = snapmap;
  postowner = childcopy;
  memcpy(&jcopy, J, sizeof(jcopy));
  jcopy.pt = pt;
  jcopy.parent = side.parent;
  jcopy.exitno = side.exitno;
  jcopy.pc = (BCIns *)side.parent_continuation;
  jcopy.startpc = (BCIns *)side.parent_continuation;
  jcopy.baseslot = side.baseslot;
  jcopy.framedepth = 0;
  jcopy.retdepth = 0;

  memset(&postra, 0, sizeof(postra));
  postra.ir = ir;
  postra.owner = &postowner;
  postra.snap = snap;
  postra.snapmap = snapmap;
  postra.proto_bc = proto_bc(pt);
  postra.nins = nins;
  postra.nk = nk;
  postra.nsnap = nsnap;
  postra.nsnapmap = nsnapmap;
  postra.spadjust = trace_spadjust_acq(child);
  postra.proto_sizebc = pt->sizebc;
  postra.root_topslot = trace_topslot_acq(child);
  postra.startins = trace_startins_acq(child);
  post_base = lj_asm_arm64_side_scalar_postra_admit(&postra, &side,
	&semantic_nins);
  childcopy.nins = semantic_nins;
  semside = side;
  semside.nins = semantic_nins;
  for (i = REF_FIRST; i < semantic_nins; i++)
    if (ir_load_acq(&ir[i]).o == IR_LOOP)
      loopref = (IRRef)i;
  jcopy.loopref = loopref;
  sem_base = lj_asm_arm64_side_scalar_ir_admit(&jcopy, &childcopy,
	&semside, &reject);
  *sem_ok = sem_base;
  *post_ok = post_base;
  if (!sem_base || !post_base)
    goto done;
  if (mutation >= 28 && mutation <= 38) {
	LJArm64SideAncestor *row;
	if (side.parent_ancestry_count < 2) goto done;
	row = (LJArm64SideAncestor *)side.parent_ancestry;
	if (mutation == 28) {
	  row[0].parentno = side.root;
	  row[0].base.op1 = (IRRef1)side.root;
	  row[0].parent_generation = side.root_generation;
	} else if (mutation == 29) {
	  row[0].rootno = (TraceNo)(side.root == 1 ? 2 : 1);
	} else if (mutation == 30) {
	  row[0].parent_generation ^= UINT64_C(1);
	  if (row[0].parent_generation == 0) row[0].parent_generation = 1;
	} else if (mutation == 31) {
	  row[0].generation ^= UINT64_C(1);
	  if (row[0].generation == 0) row[0].generation = 1;
	} else if (mutation == 32) {
	  row[0].traceno = side.traceno;
	} else if (mutation == 33) {
	  row[1].traceno = row[0].traceno;
	  row[0].parentno = row[1].traceno;
	  row[0].base.op1 = (IRRef1)row[0].parentno;
	  row[0].parent_generation = row[1].generation;
	} else if (mutation == 34) {
	  row[side.parent_ancestry_count-1u].parent_nsnap++;
        } else if (mutation == 35) {
          row[side.parent_ancestry_count-1u].generation ^= UINT64_C(1);
          if (row[side.parent_ancestry_count-1u].generation == 0)
            row[side.parent_ancestry_count-1u].generation = 1;
        } else if (mutation == 36) {
          side.parent_ancestry_capacity = semside.parent_ancestry_capacity =
            side.parent_ancestry_count-1u;
        } else if (mutation == 37) {
          side.parent_ancestry_capacity = semside.parent_ancestry_capacity =
            (MSize)UINT16_MAX+1u;
        } else {
          MSize badslots = side.parent_topslot+2u+LJ_FR2;
          if (badslots > UINT8_MAX) goto done;
          parentcopy.snap.nslots = (uint8_t)badslots;
          side.parent_nslots = semside.parent_nslots = badslots;
	}
	goto validate;
  }

  if (bc_op(semside.parent_startins) == BC_FORL &&
      !semside.parent_num_forl_valid) {
    MSize idxslot = 1u+LJ_FR2+(MSize)bc_a(semside.parent_startins);
    MSize stopslot = idxslot+FORL_STOP;
    MSize stepslot = idxslot+FORL_STEP;
    MSize header = semside.loop_header_pc;
    BCIns fori, stepins;
    int64_t bound64;
    MSize stepmatches = 0;
    if (semside.parent_admission != TRACE_ARM64_INT_FORL_ADMITTED ||
        header == 0 || header >= semside.proto_sizebc)
      goto done;
    fori = (BCIns)la_load32_acq((const uint32_t *)&semside.proto_bc[header]);
    stepins = (BCIns)la_load32_acq(
      (const uint32_t *)&semside.proto_bc[header-1u]);
    forlstep = (int32_t)(int16_t)bc_d(stepins);
    if (bc_op(fori) != BC_FORI || bc_a(fori) != bc_a(semside.parent_startins) ||
        bc_op(stepins) != BC_KSHORT || bc_a(stepins) != bc_a(fori)+FORL_STEP ||
        forlstep == 0 ||
        idxslot+FORL_STEP >= semside.parent_topslot)
      goto done;
    for (i = 0; i < semside.parent_nmap_values; i++) {
      const LJArm64SideParentMapValue *mv = &semside.parent_map_values[i];
      if (mv->slot == stepslot) {
        if (++stepmatches != 1 || mv->value.o != IR_KINT ||
            mv->value.t.irt != IRT_INT || mv->value.i != forlstep)
          goto done;
      }
    }
    if (stepmatches != 1) goto done;
    bound64 = forlstep > 0 ? (int64_t)INT32_MAX-forlstep :
                             (int64_t)INT32_MIN-forlstep;
    if (bound64 < INT32_MIN || bound64 > INT32_MAX)
      goto done;
    forlbound = (int32_t)bound64;
    for (i = REF_FIRST; i < semantic_nins; i++) {
      IRIns p = ir_load_acq(&ir[i]);
      int exact = 0;
      if (p.o == IR_ADD && p.t.irt == IRT_INT &&
          irref_isk(p.op2) && p.op2 < REF_TRUE &&
          ir_load_acq(&ir[p.op2]).o == IR_KINT &&
          ir_load_acq(&ir[p.op2]).i == forlstep) {
        IRIns idx;
        for (MSize m = 0; m < semside.parent_nmap_values; m++)
          if (semside.parent_map_values[m].slot == stepslot &&
              semside.parent_map_values[m].ref == p.op2)
            exact++;
        idx = p.op1 >= REF_FIRST && p.op1 < i ?
          ir_load_acq(&ir[p.op1]) : (IRIns){0};
        exact = exact == 1 && idx.o == IR_SLOAD && idx.op1 == idxslot &&
          idx.t.irt == IRT_INT &&
          idx.op2 == (IRSLOAD_PARENT|IRSLOAD_INHERIT);
      }
      if (exact) {
        if (forladd) goto done;
        forladd = (IRRef)i;
      }
    }
    if (!forladd) goto done;
    for (i = forladd+1u; i < semantic_nins; i++) {
      IRIns cmp = ir_load_acq(&ir[i]);
      if (cmp.o != (forlstep > 0 ? IR_LE : IR_GE) ||
          cmp.t.irt != (IRT_INT|IRT_GUARD) || cmp.op1 != forladd ||
          cmp.op2 >= i)
        continue;
      if (cmp.op2 >= nk && cmp.op2 < REF_TRUE &&
          ir_load_acq(&ir[cmp.op2]).o == IR_KINT) {
        if (forlcmp) goto done;
        forlcmp = (IRRef)i;
        conststop = cmp.op2;
        continue;
      }
      if (cmp.op2 < REF_FIRST) continue;
      {
        IRIns stop = ir_load_acq(&ir[cmp.op2]);
        if (stop.o != IR_SLOAD || stop.op1 != stopslot ||
            (stop.t.irt & ~IRT_ISPHI) != IRT_INT ||
            stop.op2 != (IRSLOAD_PARENT|IRSLOAD_READONLY|IRSLOAD_INHERIT))
          continue;
      }
      if (forlcmp) goto done;
      forlcmp = (IRRef)i;
      for (IRRef q = forladd+1u; q < forlcmp; q++) {
        IRIns guard = ir_load_acq(&ir[q]);
        if (guard.o != (forlstep > 0 ? IR_LE : IR_GE) ||
            guard.t.irt != (IRT_INT|IRT_GUARD) ||
            guard.op1 != cmp.op2 ||
            !irref_isk(guard.op2) || guard.op2 >= REF_TRUE)
          continue;
        {
          IRIns constant = ir_load_acq(&ir[guard.op2]);
          if (constant.o != IR_KINT || constant.i != forlbound)
            continue;
        }
        if (forlguard) goto done;
        forlguard = q;
      }
    }
    if (!forlcmp || (!forlguard && !conststop)) goto done;
    for (i = nk; i < REF_TRUE; i++) {
      int32_t value;
      if (i != (IRRef)ir[forladd].op2 &&
          ir_load_acq(&ir[i]).o == IR_KINT &&
          ((value = ir_load_acq(&ir[i]).i), 1) &&
          value != forlstep) {
        badstepref = (IRRef)i;
        break;
      }
    }
    if (!badstepref) goto done;
  } else if (bc_op(semside.parent_startins) == BC_FORL &&
             semside.parent_num_forl_valid) {
    IROp cmpop;
    MSize idxslot = 1u+LJ_FR2+bc_a(semside.parent_startins);
    MSize stopslot = idxslot+FORL_STOP;
    if (!(semside.parent_num_forl_step > 0.0 ||
	  semside.parent_num_forl_step < 0.0))
      goto done;
    numforlstep = semside.parent_num_forl_step;
    for (i = REF_FIRST; i < semantic_nins; i++) {
      IRIns add = ir_load_acq(&ir[i]);
      IRIns idx;
      if (add.o != IR_ADD || add.t.irt != IRT_NUM ||
          add.op1 < REF_FIRST || add.op1 >= i || add.op2 < nk ||
          add.op2 >= REF_TRUE || ir_load_acq(&ir[add.op2]).o != IR_KNUM ||
          ir_knum(&ir[add.op2])->n != numforlstep)
        continue;
      idx = ir_load_acq(&ir[add.op1]);
      if (idx.o == IR_SLOAD && idx.op1 == idxslot &&
	  idx.t.irt == IRT_NUM &&
	  idx.op2 == (IRSLOAD_PARENT|IRSLOAD_INHERIT)) {
        if (numforladd) goto done;
        numforladd = (IRRef)i;
      }
    }
    if (!numforladd) goto done;
    cmpop = numforlstep > 0.0 ? IR_LE : IR_GE;
    for (i = numforladd+1u; i < semantic_nins; i++) {
      IRIns cmp = ir_load_acq(&ir[i]);
      IRIns stop;
      if (cmp.o != cmpop || cmp.t.irt != (IRT_NUM|IRT_GUARD) ||
          cmp.op1 != numforladd || cmp.op2 < REF_FIRST || cmp.op2 >= i)
        continue;
      stop = ir_load_acq(&ir[cmp.op2]);
      if (stop.o != IR_SLOAD || stop.op1 != stopslot ||
          stop.t.irt != IRT_NUM ||
          stop.op2 != (IRSLOAD_PARENT|IRSLOAD_READONLY|IRSLOAD_INHERIT))
        continue;
      if (numforlcmp) goto done;
      numforlcmp = (IRRef)i;
    }
    if (!numforlcmp) goto done;
  }

  if (mutation == 1) {
    IRIns bad = ir_load_acq(&ir[arith]);
    bad.o = IR_TNEW; bad.t.irt = IRT_TAB; bad.op1 = 0; bad.op2 = 0;
    ir[arith] = bad;
  } else if (mutation == 2) {
    IRIns bad = ir_load_acq(&ir[arith]);
    bad.r = RID_NONE;
    ir[arith] = bad;
  } else if (mutation == 3) {
    IRIns bad = ir_load_acq(&ir[sloadref]);
    bad.op2 = IRSLOAD_PARENT|IRSLOAD_INHERIT;
    ir[sloadref] = bad;
  } else if (mutation == 4) {
    IRIns bad = ir_load_acq(&ir[arith]);
    bad.op1 = (IRRef1)arith;
    ir[arith] = bad;
  } else if (mutation == 5) {
    for (i = REF_FIRST; i < semantic_nins; i++) {
      IRIns bad = ir_load_acq(&ir[i]);
      if (bad.o == IR_XPOLL) {
	bad.o = IR_NOP; bad.t.irt = IRT_NIL; bad.op1 = 0; bad.op2 = 0;
	ir[i] = bad;
	break;
      }
    }
  } else if (mutation == 6) {
    const BCIns *other = side.proto_bc + side.loop_start_pc + 1u;
    if (other < side.proto_bc + side.loop_end_pc)
	semside.parent_continuation = other, side.parent_continuation = other;
    else goto done;
  } else if (mutation == 7) {
    SnapShot *ss = &snap[0];
    MSize pos = snap_mapofs_acq(ss)+snap_nent_acq(ss);
    uint64_t badpc = ((uint64_t)(uintptr_t)(proto_bc(pt)+pt->sizebc+1u)<<8);
    memcpy(&snapmap[pos], &badpc, sizeof(badpc));
  } else if (mutation == 8) {
    side.link = side.parent;
    side.linktype = LJ_TRLINK_ROOT;
    semside.link = side.parent;
    semside.linktype = LJ_TRLINK_ROOT;
  } else if (mutation == 9) {
    SnapEntry sn = snapentry_acq(&snapmap[snap_mapofs_acq(&snap[0])]);
    snapmap[snap_mapofs_acq(&snap[0])] =
	SNAP(snap_slot(sn), 0, (IRRef)(nins+1u));
  } else if (mutation == 10) {
    IRIns bad = ir_load_acq(&ir[sloadref]);
    bad.t.irt = (irt_type(bad.t) == IRT_INT ? IRT_NUM : IRT_INT) |
	(bad.t.irt & ~IRT_TYPE);
    ir[sloadref] = bad;
  } else if (mutation == 11) {
    IRIns bad = ir_load_acq(&ir[sloadref]);
    bad.r = RID_NONE;
    ir[sloadref] = bad;
  } else if (mutation == 12 && forlguard) {
    IRIns bad = ir_load_acq(&ir[forlguard]);
    bad.i += forlstep > 0 ? 1 : -1;
    ir[forlguard] = bad;
  } else if (mutation == 13 && forlguard) {
    IRIns bad = ir_load_acq(&ir[forlguard]);
    bad.o = IR_NOP; bad.t.irt = IRT_NIL; bad.op1 = 0; bad.op2 = 0;
    ir[forlguard] = bad;
  } else if (mutation == 14 && forladd && badstepref) {
    IRIns bad = ir_load_acq(&ir[forladd]);
    bad.op2 = (IRRef1)badstepref;
    ir[forladd] = bad;
  } else if (mutation == 15 && forlguard && forlcmp) {
    IRIns tmp = ir_load_acq(&ir[forlguard]);
    ir[forlguard] = ir_load_acq(&ir[forlcmp]);
    ir[forlcmp] = tmp;
  } else if ((mutation == 16 || mutation == 17) && forlguard && forladd) {
    MSize s, selected = (MSize)-1, idxslot =
	1u+LJ_FR2+bc_a(semside.parent_startins);
    for (s = 0; s < nsnap; s++) {
	if (snap[s].ref > forlguard) break;
	selected = s;
    }
    if (selected == (MSize)-1) goto done;
    if (mutation == 16) {
	MSize ofs = snap_mapofs_acq(&snap[selected]);
	MSize nent = snap_nent_acq(&snap[selected]);
	int found = 0;
	if (ofs > nsnapmap || nent > nsnapmap-ofs) goto done;
	for (i = 0; i < nent; i++) {
	  SnapEntry sn = snapmap[ofs+i];
	  if (snap_slot(sn) == idxslot) {
	    snapmap[ofs+i] = snap_setref(sn, forladd);
	    found++;
	  }
	}
	if (found != 1) goto done;
    } else {
	MSize ofs = snap_mapofs_acq(&snap[selected]);
	MSize nent = snap_nent_acq(&snap[selected]);
	uint64_t badpc;
	if (ofs > nsnapmap || nent > nsnapmap-ofs ||
	    nsnapmap-ofs-nent < 1u+LJ_FR2 ||
	    (const BCIns *)semside.parent_continuation + 1 >=
	      proto_bc(pt)+pt->sizebc)
	  goto done;
	badpc = (uint64_t)(uintptr_t)
	  ((const BCIns *)semside.parent_continuation + 1) << 8;
	memcpy(&snapmap[ofs+nent], &badpc, sizeof(badpc));
    }
  }
  if (mutation == 39 && numforladd && numforlcmp) {
    ir[numforladd].op2 = ir[numforlcmp].op2;
  } else if (mutation == 40 && numforlcmp) {
    ir[numforlcmp].o = numforlstep > 0.0 ? IR_GE : IR_LE;
  } else if (mutation == 41 && sloadref) {
    ir[sloadref].op2 = IRSLOAD_INHERIT;
  } else if (mutation == 42 && numforladd && numforlcmp) {
    MSize selected = (MSize)-1, at = (MSize)-1, idxslot =
	1u+LJ_FR2+bc_a(semside.parent_startins);
    for (i = 0; i < nsnap; i++) {
	MSize ofs, nent, j;
	if (snap[i].ref > numforlcmp) break;
	ofs = snap_mapofs_acq(&snap[i]);
	nent = snap_nent_acq(&snap[i]);
	if (ofs > nsnapmap || nent > nsnapmap-ofs) goto done;
	for (j = 0; j < nent; j++) {
	  if (snap_slot(snapmap[ofs+j]) == idxslot) {
	    selected = i;
	    at = ofs+j;
	    break;
	  }
	}
	if (selected != (MSize)-1) break;
    }
    if (selected == (MSize)-1 || at == (MSize)-1) goto done;
    snapmap[at] = snap_setref(snapmap[at], numforladd);
  } else if (mutation == 43 && numforladd && numforlcmp) {
    MSize idxslot = 1u+LJ_FR2+bc_a(semside.parent_startins);
    MSize stop_slot = idxslot+FORL_STOP, step_slot = idxslot+FORL_STEP;
    MSize ext_slot = idxslot+FORL_EXT, i;
    IRRef idxref = ir[numforladd].op1;
    IRRef stopref = ir[numforlcmp].op2;
    SnapShot witness;
    SnapEntry saved[4];
    int boundary_result;
    numforlstepref = ir[numforladd].op2;
    if (!trace_test_side_knum_boundary(ir, nk, nins, numforlstepref) ||
	 ir_knum(&ir[numforlstepref])->n != numforlstep || nsnapmap < 4u)
	  goto done;
    for (i = 0; i < 4u; i++) saved[i] = snapmap[i];
    memset(&witness, 0, sizeof(witness));
    witness.ref = numforlcmp;
    witness.nent = 4;
    witness.mapofs = 0;
    snapmap[0] = SNAP(idxslot, 0, idxref);
    snapmap[1] = SNAP(stop_slot, 0, stopref);
    snapmap[2] = SNAP(step_slot, 0, numforlstepref);
    snapmap[3] = SNAP(ext_slot, 0, idxref);
    boundary_result = lj_asm_arm64_test_side_forl_boundary(
	&semside, &childcopy, &postra, &witness);
    if (boundary_result != 3) {
      for (i = 0; i < 4u; i++) snapmap[i] = saved[i];
      goto done;
    }
    /* Exercise the exact semantic and allocated boundary checks with a valid
    ** synthetic loop-end map, then corrupt only the KNUM payload. The live
    ** child has no such footer, so this targets the cold-boundary proof
    ** directly without changing its runtime map. */
    ir_knum(&ir[numforlstepref])->u64 ^= UINT64_C(1);
    boundary_result = lj_asm_arm64_test_side_forl_boundary(
	&semside, &childcopy, &postra, &witness);
    ir_knum(&ir[numforlstepref])->u64 ^= UINT64_C(1);
    if (boundary_result == 0) {
	*sem_ok = 0;
	*post_ok = 0;
    }
    for (i = 0; i < 4u; i++) snapmap[i] = saved[i];
    if (boundary_result != 0) goto done;
    *sem_ok = 0;
    *post_ok = 0;
	goto done;
  }

  /* Private-copy mutations for direct FORL retry snapshots. They preserve
  ** the control instruction and mutate only the cold map being admitted. */
  if (mutation >= 18 && mutation <= 22 && forlguard && forladd) {
    MSize selected = (MSize)-1, ofs, nent, at = (MSize)-1;
    MSize idxslot = 1u+LJ_FR2+bc_a(semside.parent_startins);
    MSize role = mutation == 19 ? FORL_STOP :
                 mutation == 20 ? FORL_STEP : FORL_EXT;
    for (MSize s = 1; s < nsnap; s++) {
      uint64_t pcbase;
      ofs = snap[s].mapofs; nent = snap[s].nent;
      if (ofs > nsnapmap || nent > nsnapmap-ofs ||
          nsnapmap-ofs-nent < 1u+LJ_FR2) goto done;
      memcpy(&pcbase, &snapmap[ofs+nent], sizeof(pcbase));
      if ((pcbase >> 8) == (uintptr_t)(proto_bc(pt)+semside.loop_end_pc)) {
        selected = s;
        break;
      }
    }
    if (selected == (MSize)-1) goto done;
    ofs = snap[selected].mapofs; nent = snap[selected].nent;
    for (i = 0; i < nent; i++)
      if (snap_slot(snapmap[ofs+i]) == idxslot+role) at = ofs+i;
    if (at == (MSize)-1) goto done;
    if (mutation == 18) {
      snapmap[at] = snap_setref(snapmap[at], forladd);
    } else if (mutation == 19) {
      snapmap[at] = snap_setref(snapmap[at], ir[forladd].op1);
    } else if (mutation == 20) {
      snapmap[at] = snap_setref(snapmap[at], badstepref);
    } else if (mutation == 21) {
      memmove(&snapmap[at], &snapmap[at+1u],
              (nsnapmap-at-1u)*sizeof(*snapmap));
      snap[selected].nent--;
      for (MSize s = selected+1u; s < nsnap; s++) snap[s].mapofs--;
      childcopy.nsnapmap--;
      postowner.nsnapmap--;
      postra.nsnapmap--;
      semside.nsnapmap--;
      side.nsnapmap--;
    } else {
      snapmap[at] |= SNAP_NORESTORE;
    }
  }
  if (mutation >= 23 && mutation <= 27 && conststop && forlcmp) {
    if (mutation == 23) {
      ir[forlcmp].op2 = ir[forladd].op2;
    } else if (mutation == 24) {
      ir[forlcmp].o = IR_NOP;
      ir[forlcmp].t.irt = IRT_NIL;
      ir[forlcmp].op12 = 0;
    } else if (mutation == 25) {
      int32_t unsafe = forlstep > 0 ? INT32_MAX : INT32_MIN;
      MSize stopslot = 1u+LJ_FR2+bc_a(semside.parent_startins)+FORL_STOP;
      ir[conststop].i = unsafe;
      /* Keep the private parent's value consistent so the independently
      ** evaluated compile-time overflow bound must still reject it. */
      for (i = 0; i < parentcopy.nmap_values; i++)
        if (parentcopy.map_values[i].slot == stopslot)
          parentcopy.map_values[i].value.i = unsafe;
    } else if (mutation == 26) {
      MSize selected = (MSize)-1, ofs, nent;
      uint64_t badpc;
      for (i = 0; i < nsnap; i++) {
        if (snap[i].ref > forlcmp) break;
        selected = i;
      }
      if (selected == (MSize)-1) goto done;
      ofs = snap[selected].mapofs; nent = snap[selected].nent;
      if (ofs > nsnapmap || nent > nsnapmap-ofs ||
          nsnapmap-ofs-nent < 1u+LJ_FR2) goto done;
      badpc = (uint64_t)(uintptr_t)(proto_bc(pt)+semside.loop_start_pc) << 8;
      memcpy(&snapmap[ofs+nent], &badpc, sizeof(badpc));
    } else {
      MSize stopslot = 1u+LJ_FR2+bc_a(semside.parent_startins)+FORL_STOP;
      for (i = 0; i < parentcopy.nmap_values; i++)
        if (parentcopy.map_values[i].slot == stopslot)
          parentcopy.map_values[i].ref = ir[forladd].op2;
    }
  }
validate:
  *sem_ok = lj_asm_arm64_side_scalar_ir_admit(&jcopy, &childcopy,
	&semside, &reject);
  *post_ok = lj_asm_arm64_side_scalar_postra_admit(&postra, &side, NULL);
done:
  free(ancestry_copy);
  free(ir); free(snap); free(snapmap);
  lj_gc2_smr_read_leave(J2G(J));
  return 1;
}

static int trace_test_side_graph_reorder_rejected(jit_State *J,
	GCtrace *child)
{
  TraceArm64SideGraphIndex graph;
  TraceVec *tv;
  TraceNo rootno, childno, parentno;
  GCtrace *root;
  MSize count;
  int child_index, parent_index;
  TraceNo tmpno;
  uint64_t tmpgen;
  uint32_t slot, probes;
  if (J == NULL || child == NULL ||
	  (rootno = trace_root_acq(child)) == 0 ||
	  (tv = tracevec_acq(J)) == NULL || (MSize)rootno >= tv->sizetrace ||
	  (root = traceref_fromgco_safe(gcref_acq(tv->slot[rootno]))) == NULL ||
	  (count = trace_nchild_acq(root)) < 3)
	return 0;
  childno = trace_traceno_acq(child);
  parentno = child->arm64_side_cert.parentno;
  if (count > TRACE_ARM64_SIDE_GRAPH_MAX) {
    TraceNo current = trace_nextside_acq(root);
    MSize i, parentpos = count, childpos = count;
    GCtrace *parent = NULL;
    if (!trace_arm64_side_graph_large_valid(
          J, root, rootno, current, count, NULL)) return 0;
    for (i = 0; i < count; i++) {
      GCtrace *member = traceref_safe(J, current);
      if (!member) return 0;
      if (current == childno) childpos = i;
      if (current == parentno) parentpos = i, parent = member;
      current = trace_nextside_acq(member);
    }
    /* The production predicate must accept the actual parent in the child's
    ** suffix, and reject the inverse edge with the ancestor before its child.
    ** No published list or body is modified. */
    return parent && childpos < parentpos &&
      trace_arm64_side_list_contains(tv, rootno, trace_nextside_acq(child),
        count-childpos-1u, parentno) &&
      !trace_arm64_side_list_contains(tv, rootno, trace_nextside_acq(parent),
        count-parentpos-1u, childno);
  }
  if (!trace_arm64_side_graph_capture(J, root, rootno,
        trace_nextside_acq(root), count, &graph)) return 0;
  child_index = trace_arm64_side_graph_find(&graph, childno);
  parent_index = trace_arm64_side_graph_find(&graph, parentno);
  if (child_index < 0 || parent_index <= child_index ||
	  !trace_arm64_side_graph_path_valid(J, &graph, childno, NULL, NULL))
	return 0;
  /* Reorder the private captured view so an immediate ancestor precedes the
  ** descendant. Update only the private index; the live root list is untouched. */
  tmpno = graph.member[child_index];
  graph.member[child_index] = graph.member[parent_index];
  graph.member[parent_index] = tmpno;
  tmpgen = graph.generation[child_index];
  graph.generation[child_index] = graph.generation[parent_index];
  graph.generation[parent_index] = tmpgen;
  for (slot = trace_arm64_side_graph_hash(childno), probes = 0;
	probes < TRACE_ARM64_SIDE_GRAPH_HASH; probes++,
	  slot = (slot+1u) & (TRACE_ARM64_SIDE_GRAPH_HASH-1u))
	if (graph.hashkey[slot] == childno) break;
  if (probes == TRACE_ARM64_SIDE_GRAPH_HASH) return 0;
  graph.hashindex[slot] = (uint8_t)(parent_index+1);
  for (slot = trace_arm64_side_graph_hash(parentno), probes = 0;
	probes < TRACE_ARM64_SIDE_GRAPH_HASH; probes++,
	  slot = (slot+1u) & (TRACE_ARM64_SIDE_GRAPH_HASH-1u))
	if (graph.hashkey[slot] == parentno) break;
  if (probes == TRACE_ARM64_SIDE_GRAPH_HASH) return 0;
  graph.hashindex[slot] = (uint8_t)(child_index+1);
  return !trace_arm64_side_graph_path_valid(J, &graph, childno, NULL, NULL);
}

uint32_t lj_trace_test_arm64_side_scalar_copy_contract(jit_State *J,
    TraceNo childno)
{
  GCtrace *child = J ? traceref_safe(J, childno) : NULL;
  uint32_t result = 0;
  int sem, post;
	MSize depth;
  unsigned mutation;
	if (!child || !trace_runnable_acq(child, childno))
	return 0;
	if (!trace_test_side_scalar_copy(J, child, 0, &sem, &post) || !sem || !post)
	return 0;
	if (child->arm64_side_cert.parent_admission ==
	    (TRACE_ARM64_NUM_FORL_ADMITTED|TRACE_ARM64_NUM_FORL_ASCENDING) ||
	    child->arm64_side_cert.parent_admission ==
	    (TRACE_ARM64_NUM_FORL_ADMITTED|TRACE_ARM64_NUM_FORL_DESCENDING)) {
	  result = 3u;
	  for (mutation = 1u; mutation <= 11u; mutation++) {
	    if (!trace_test_side_scalar_copy(J, child, mutation, &sem, &post))
	      return result;
	    if (((mutation == 2u || mutation == 11u) && sem && !post) ||
	        ((mutation != 2u && mutation != 11u) && !sem && !post))
	      result |= 1u << (mutation+1u);
	  }
    for (mutation = 39u; mutation <= 43u; mutation++) {
	    if (!trace_test_side_scalar_copy(J, child, mutation, &sem, &post))
	      return result;
	    if (!sem && !post)
	      result |= 1u << (mutation-26u);
	  }
	  return result;
	}
	if (!lj_gc2_smr_read_try(J2G(J))) return 0;
	depth = trace_arm64_side_certificate_depth_held(J, child);
	lj_gc2_smr_read_leave(J2G(J));
  result = 3u;
	if (depth >= 3u &&
	    trace_arm64_side_graph_extension_allowed(63u, 4u) &&
	    trace_arm64_side_graph_extension_allowed(64u, 65u) &&
	    trace_arm64_side_graph_extension_allowed(65u, 66u) &&
	    trace_arm64_side_graph_extension_allowed(100u, 3u) &&
	    !trace_arm64_side_graph_extension_allowed(64u, 0u) &&
	    !trace_arm64_side_graph_extension_allowed(64u, 66u) &&
	    !trace_arm64_side_graph_extension_allowed(UINT16_MAX, 1u))
	  result |= 1u << 27;
	if (depth >= 3u && trace_test_side_graph_reorder_rejected(J, child))
	  result |= 1u << 28;
	for (mutation = depth >= 3 ? 28u : 1u;
	     mutation <= (depth >= 3 ? 38u : 27u); mutation++) {
    if (!trace_test_side_scalar_copy(J, child, mutation, &sem, &post))
	return result;
    if (((mutation == 2 || mutation == 11) && sem && !post) ||
	((mutation != 2 && mutation != 11) && !sem && !post))
	    result |= 1u << (mutation >= 31u ? mutation-15u : mutation+1u);
  }
  return result;
}

uint32_t lj_trace_test_arm64_side_graph_summary(jit_State *J, TraceNo rootno)
{
  GCtrace *root;
  MSize count, depth;
  uint32_t result = 0;
  if (J == NULL || rootno == 0 || !lj_gc2_smr_read_try(J2G(J))) return 0;
  root = traceref_safe(J, rootno);
  if (root != NULL && trace_traceno_acq(root) == rootno &&
	  trace_root_acq(root) == 0 && (count = trace_nchild_acq(root)) != 0) {
	depth = trace_arm64_side_graph_max_depth(J, root, rootno,
	  trace_nextside_acq(root), count);
	if (depth != 0 &&
	    trace_arm64_side_graph_retire_valid(J, root, rootno,
	      trace_nextside_acq(root), count))
	  result = (uint32_t)(count & 0xffffu) |
	    ((uint32_t)(depth & 0xffffu) << 16);
  }
  lj_gc2_smr_read_leave(J2G(J));
  return result;
}
#endif

/* Validate the published scalar side selected by a root. A childless root
** remains the fast case; every listed child must match its sealed body
** identity, live parent edge, GC membership and arm64/arm64e target. */
static int trace_arm64_side_semantic_extent(const IRIns *ir, IRRef nins,
	IRRef *semantic_ninsp)
{
  IRRef n = nins;
  IRIns last;
  if (ir == NULL || semantic_ninsp == NULL || n <= REF_FIRST || n >= REF_DROP)
    return 0;
  last = ir_load_acq(&ir[n-1u]);
  if (last.o == IR_NOP) {
    n--;
  } else {
    while (n > REF_FIRST && ir_load_acq(&ir[n-1u]).o == IR_RENAME)
      n--;
    if (n == nins || nins-n > LJ_MAX_PHI)
      return 0;
  }
  if (n <= REF_FIRST)
    return 0;
  *semantic_ninsp = n;
  return 1;
}

static int trace_root_entry_side_view_acq(jit_State *J,
	GCtrace *parent, TraceNo parentno, uint32_t sourceop, TraceNo childno,
	const TraceArm64LoopView *rootview,
	TraceArm64FirstChildEntryView *view, int full_audit)
{
  global_State *g = J2G(J);
  TraceVec *tv;
  GCtrace *child;
  GCobj *o;
  GCproto *pt;
  SnapShot *parentsnap;
  SnapEntry *parentmap_entry;
  const BCIns *continuation;
  IRIns base;
  LJArm64SidePostRAView postra;
  LJArm64SideParentSnapshot side_snapshot;
  GCArena *arena;
  GCSize size;
  SnapNo checked_nsnap;
  IRRef semantic_nins, admitted_nins;
  MCode *fallback;
  MSize nexits, parent_nexits, i;
  ExitNo parent_exitno;
  uint16_t parentmap[LJ_MAX_JSLOTS];
  MSize parentmap_n;
  uintptr_t mcodep, fallbackp, fallback_encoding_bits;
  int root_forl = sourceop == (uint32_t)BC_JFORL;

  memset(view, 0, sizeof(*view));
  if ((sourceop != (uint32_t)BC_JLOOP && !root_forl) ||
      childno == 0 || childno == parentno ||
	rootview->traceno != parentno ||
	(root_forl ?
	 (rootview->admission != TRACE_ARM64_INT_FORL_ADMITTED &&
	  rootview->admission != (TRACE_ARM64_NUM_FORL_ADMITTED|
				  TRACE_ARM64_NUM_FORL_ASCENDING) &&
	  rootview->admission != (TRACE_ARM64_NUM_FORL_ADMITTED|
				  TRACE_ARM64_NUM_FORL_DESCENDING)) :
	 rootview->admission != TRACE_ARM64_INT_LOOP_ADMITTED) ||
	bc_op(rootview->startins) != (root_forl ? BC_FORL : BC_LOOP) ||
	rootview->startpt == NULL)
    return 0;
  pt = gco2pt(rootview->startpt);
	if (rootview->topslot != pt->framesize ||
	rootview->snap == NULL || rootview->snapmap == NULL ||
	rootview->nsnapmap == 0 || rootview->exittab == NULL)
    return 0;

  tv = tracevec_acq(J);
  if (tv == NULL || tv != tracevec_acq(J) ||
	(MSize)parentno >= tv->sizetrace ||
	(MSize)childno >= tv->sizetrace ||
	gcref_acq(tv->slot[parentno]) != obj2gco(parent))
    return 0;
  o = gcref_acq(tv->slot[childno]);
  child = traceref_fromgco_safe(o);
  if (!trace_runnable_acq(child, childno))
    return 0;

  view->tracev = tv;
  view->body = child;
  view->startpt = trace_startptgco_acq(child);
  view->startpc = trace_startpc_acq(child);
  view->ir = trace_ir_acq(child);
  view->snap = trace_snap_acq(child);
  view->snapmap = trace_snapmap_acq(child);
  view->mcode = trace_mcode_acq(child);
  view->exittab = trace_exittab_acq(child);
  view->exitstub = trace_exitstub_acq(child);
  view->retire_epoch = la_load64_acq(&child->retire_epoch);
  view->szmcode = trace_szmcode_acq(child);
  view->topslot = trace_topslot_acq(child);
  view->spadjust = trace_spadjust_acq(child);
  view->nsnap = trace_nsnap_acq(child);
  view->nsnapmap = trace_nsnapmap_acq(child);
  view->nins = trace_nins_acq(child);
  view->nk = trace_nk_acq(child);
  view->traceno = trace_traceno_acq(child);
  view->root = trace_root_acq(child);
  view->link = trace_link_acq(child);
  view->nextroot = trace_nextroot_acq(child);
  view->nextside = trace_nextside_acq(child);
  view->nchild = trace_nchild_acq(child);
  view->linktype = trace_linktype_acq(child);
  view->admission = trace_arm64_admission_acq(child);
  view->flags = la_load8_acq(&child->unused1);
#if LJ_ABI_PAUTH
  view->mcauth_bits =
	trace_arm64_first_side_function_bits(trace_mcauth_acq(child));
#endif

  if (view->retire_epoch != 0 || view->traceno != childno ||
	view->root != parentno ||
	view->nextroot != 0 || view->nchild != 0 ||
	(MSize)view->nextside >= tv->sizetrace || view->nextside == childno ||
	!((view->link == parentno && view->linktype == LJ_TRLINK_ROOT &&
	   trace_mcloop_acq(child) == 0) ||
	  (view->link == view->traceno &&
	   view->linktype == LJ_TRLINK_LOOP &&
	   trace_mcloop_acq(child) != 0 &&
	   trace_mcloop_acq(child) < view->szmcode &&
	   (trace_mcloop_acq(child) & (sizeof(MCode)-1u)) == 0)) ||
	view->startpt != rootview->startpt || view->startpc == NULL ||
	trace_startins_acq(child) != BCINS_AD(BC_JMP, 0, 0) ||
	view->admission != TRACE_ARM64_INT_SIDE_ADMITTED || view->flags != 0 ||
	view->spadjust != 0 || view->topslot != rootview->topslot ||
	view->nsnap == 0 || view->nsnapmap == 0 ||
	view->ir == NULL || view->snap == NULL || view->snapmap == NULL ||
	view->nins <= REF_FIRST || view->nk == 0 || view->nk > REF_TRUE ||
	view->mcode == NULL || view->szmcode <= sizeof(MCode) ||
	(view->szmcode & (sizeof(MCode)-1u)) != 0 ||
	view->exittab == NULL || view->exitstub == NULL ||
	(trace_native_pinword_acq(child) & TRACE_NATIVE_PIN_CLOSED) != 0 ||
	trace_retired_link_acq(child) != TRACE_RETIRED_LINK_UNLINKED ||
	!trace_size_checked(g, child, &size, &checked_nsnap) ||
	checked_nsnap != view->nsnap || !trace_body_refs_valid(g, child, NULL) ||
	!trace_arm64_side_certificate_valid_held(J, child))
    return 0;
  UNUSED(size);

  arena = lj_arena_of(child);
  if (arena == NULL || lj_arena_ishuge(arena) ||
	lj_arena_lifetime_state_acq(arena, lj_arena_cellof(child)) !=
	  LJ_ARENA_LIFETIME_LIVE ||
	lj_arena_root_state_acq(arena, lj_arena_cellof(child)) !=
	  LJ_ARENA_ROOT_MEMBER)
    return 0;

  mcodep = (uintptr_t)(void *)view->mcode;
  if ((uintptr_t)(void *)view->exitstub <
	  (uintptr_t)ARM64_EXIT_FALLBACK_WORDS*sizeof(MCode))
    return 0;
  fallbackp = (uintptr_t)(void *)view->exitstub-
	(uintptr_t)ARM64_EXIT_FALLBACK_WORDS*sizeof(MCode);
  if (mcodep > UINTPTR_MAX-(uintptr_t)view->szmcode ||
	mcodep+(uintptr_t)view->szmcode > fallbackp ||
	fallbackp-(mcodep+(uintptr_t)view->szmcode) > sizeof(MCode))
    return 0;
  fallback = (MCode *)(void *)fallbackp;
  fallback_encoding_bits = trace_arm64_first_side_pointer_bits(
    trace_exittarget_arm64_encode(g, fallback));
  nexits = trace_exittab_nslots_acq(child);
  if (nexits != view->nsnap+1u)
    return 0;
  for (i = 0; i < nexits; i++) {
    uintptr_t target_bits = trace_arm64_first_side_pointer_bits(
	la_loadptr_acq((void *const *)&view->exittab[i]));
    if (target_bits != fallback_encoding_bits &&
	!trace_root_entry_nested_exit_target_valid(J, parent, parentno,
	  childno, (ExitNo)i, rootview, target_bits))
      return 0;
  }

#if LJ_ABI_PAUTH
  {
    ASMFunction expected = lj_ptr_sign(
	  ptrauth_nop_cast(ASMFunction, view->mcode), child);
    if (view->mcauth_bits !=
	  trace_arm64_first_side_function_bits(expected))
      return 0;
  }
#endif

  /* The compact child is now geometrically and referentially valid. Derive
  ** its selected parent exit from immutable IR_BASE, then bound that value
  ** against both parent arrays before forming either selected pointer. */
  base = ir_load_acq(&view->ir[REF_BASE]);
  if (base.o != IR_BASE || base.t.irt != IRT_PGC ||
	(TraceNo)base.op1 != parentno ||
	(ExitNo)base.op2 != child->arm64_side_cert.exitno)
    return 0;
  parent_exitno = (ExitNo)base.op2;
  parent_nexits = trace_exittab_nslots_acq(parent);
	if ((MSize)base.op2 >= rootview->nsnap ||
	(MSize)base.op2 >= parent_nexits ||
	parent_nexits != rootview->nsnap)
    return 0;
  view->parent_exitno = parent_exitno;
  parentsnap = &rootview->snap[parent_exitno];
  if (snap_mapofs_acq(parentsnap) > rootview->nsnapmap ||
	snap_nent_acq(parentsnap) >
	  rootview->nsnapmap-snap_mapofs_acq(parentsnap) ||
	(1u+LJ_FR2) > rootview->nsnapmap-snap_mapofs_acq(parentsnap)-
	  snap_nent_acq(parentsnap))
    return 0;
  parentmap_entry = &rootview->snapmap[snap_mapofs_acq(parentsnap)];
  continuation = snap_pc_acq(&parentmap_entry[snap_nent_acq(parentsnap)]);
  view->parent_target = la_loadptr_acq(
    (void *const *)&rootview->exittab[parent_exitno]);
  view->parent_target_bits =
	trace_arm64_first_side_pointer_bits(view->parent_target);
  view->parent_snap_topslot = (uint8_t)snap_topslot_acq(parentsnap);
  view->parent_snap_count = (uint8_t)snap_count_acq(parentsnap);
	if (continuation != view->startpc ||
	continuation < proto_bc(pt) ||
	continuation >= proto_bc(pt)+pt->sizebc ||
	view->parent_snap_topslot != view->topslot ||
	view->parent_snap_count != SNAPCOUNT_DONE ||
	view->parent_target_bits != trace_arm64_first_side_pointer_bits(
	  trace_exittarget_arm64_encode(g, view->mcode)))
    return 0;
  {
	BCIns live_continuation;
	if (!trace_arm64_loop_generation_valid(pt, rootview->startpc,
		rootview->startins, parentno, continuation,
		&live_continuation) ||
	    live_continuation != child->arm64_side_cert.continuationins)
	  return 0;
  }

  /* Admission and sealing run unconditionally before the edge is published.
  ** In release builds the immutable child IR/snapshot layout is represented by
  ** that generation-bound certificate, so reacquisition below checks the
  ** current ownership, parent snapshot/edge, body generation and target
  ** without repeating the full scalar walk. Assert builds retain the complete
  ** post-RA integrity audit at both entry checkpoints. */
  if (full_audit) {
	memset(&postra, 0, sizeof(postra));
	if (!trace_arm64_side_semantic_extent(view->ir, view->nins,
		&semantic_nins))
		return 0;
	postra.semantic.ir = view->ir;
	postra.semantic.snap = view->snap;
	postra.semantic.snapmap = view->snapmap;
	postra.semantic.proto_bc = proto_bc(pt);
	postra.semantic.nins = semantic_nins;
	postra.semantic.nk = view->nk;
	postra.semantic.nsnap = view->nsnap;
	postra.semantic.nsnapmap = view->nsnapmap;
	postra.semantic.proto_sizebc = pt->sizebc;
	postra.semantic.baseslot = 1u+LJ_FR2;
	postra.semantic.root_topslot = rootview->topslot;
	postra.semantic.traceno = view->traceno;
	postra.semantic.parent = parentno;
	postra.semantic.root = view->root;
	postra.semantic.link = view->link;
	postra.semantic.exitno = parent_exitno;
	postra.semantic.startins = trace_startins_acq(child);
	postra.semantic.linktype = view->linktype;
	postra.semantic.sinktags = child->sinktags;
	postra.semantic.base_delta = 0;
	postra.owner = child;
	if (!trace_arm64_side_parentmap(J, parent, parent_exitno, view->ir,
		semantic_nins, parentmap, side_snapshot.bindings, &parentmap_n))
		return 0;
	if (!trace_arm64_side_context_from_parent(J, &postra.semantic,
		&side_snapshot, rootview->snap, rootview->snapmap,
		rootview->nsnap, rootview->nsnapmap, rootview->startpc,
		rootview->startins, pt, rootview->ir, rootview->nins,
		rootview->nk, rootview->nsnap, parentmap, side_snapshot.bindings,
		parentmap_n, parent_exitno, rootview->admission, NULL))
		return 0;
	postra.parentmap = parentmap;
	postra.entry = view->mcode;
	postra.nins = view->nins;
	postra.stopins = parentmap_n ?
		(IRRef)(REF_FIRST+parentmap_n-1u) : REF_BASE;
	postra.orignins = semantic_nins;
	postra.spadjust = view->spadjust;
	postra.parent_spadjust = rootview->spadjust;
	postra.topslot = view->topslot;
	postra.parent_topslot = rootview->topslot;
	postra.parentmap_n = parentmap_n;
	postra.entry_words = view->szmcode/sizeof(MCode);
	postra.loop_mcofs = trace_mcloop_acq(child);
	postra.branch_track = (uint8_t)LJ_ABI_BRANCH_TRACK;
	if (!lj_asm_arm64_side_postra_admit(&postra, &admitted_nins) ||
		admitted_nins != semantic_nins)
		return 0;
  }

  return tracevec_acq(J) == tv &&
	gcref_acq(tv->slot[parentno]) == obj2gco(parent) &&
	gcref_acq(tv->slot[view->traceno]) == obj2gco(child) &&
	trace_runnable_acq(parent, parentno) &&
	trace_runnable_acq(child, view->traceno) &&
	trace_nchild_acq(parent) == rootview->nchild &&
	trace_nextside_acq(parent) == rootview->nextside &&
	trace_arm64_first_side_pointer_bits(
	  la_loadptr_acq(
	    (void *const *)&rootview->exittab[parent_exitno])) ==
	  view->parent_target_bits;
}

/* The root owns a flattened sibling list: a nested side is linked beside
** its direct parent, while IR_BASE names that immediate parent. This pass
** checks the nested member's sealed edge and its direct parent. The direct
** parent's complete entry view is checked separately when its own list node
** is visited. */
static int trace_root_entry_nested_side_member_valid(jit_State *J,
	GCtrace *root, TraceNo rootno, TraceNo childno,
	const TraceArm64LoopView *rootview, int deep_graph_valid)
{
  TraceVec *tv;
  GCtrace *child, *parent;
  TraceNo parentno;
  IRIns base, parentbase;
  GCArena *arena;
  MCode **exittab;
  MCode *fallback;
  MSize nexits, i;

  if (J == NULL || root == NULL || rootview == NULL || childno == 0 ||
	childno == rootno)
    return 0;
  tv = tracevec_acq(J);
  if (tv == NULL || (MSize)rootno >= tv->sizetrace ||
	(MSize)childno >= tv->sizetrace ||
	gcref_acq(tv->slot[rootno]) != obj2gco(root))
    return 0;
  child = traceref_fromgco_safe(gcref_acq(tv->slot[childno]));
  if (!trace_runnable_acq(child, childno) ||
	trace_traceno_acq(child) != childno ||
	trace_root_acq(child) != rootno ||
	trace_nextroot_acq(child) != 0 || trace_nchild_acq(child) != 0 ||
	trace_arm64_admission_acq(child) != TRACE_ARM64_INT_SIDE_ADMITTED ||
	la_load8_acq(&child->unused1) != 0 || trace_spadjust_acq(child) != 0 ||
	trace_topslot_acq(child) != rootview->topslot ||
	trace_startptgco_acq(child) != rootview->startpt ||
	!trace_arm64_side_certificate_valid_held(J, child)) {
    return 0;
  }
  if (trace_ir_acq(child) == NULL || trace_nins_acq(child) <= REF_BASE ||
	trace_nins_acq(child) >= REF_DROP ||
	!trace_arm64_side_certificate_sealed_valid_held(J, child))
    return 0;
  base = ir_load_acq(&trace_ir_acq(child)[REF_BASE]);
  if (base.o != IR_BASE || base.t.irt != IRT_PGC ||
	(TraceNo)base.op1 == 0 || (TraceNo)base.op1 == rootno ||
	(TraceNo)base.op1 == childno ||
	(TraceNo)base.op1 >= tv->sizetrace ||
	(TraceNo)child->arm64_side_cert.parentno != (TraceNo)base.op1 ||
	child->arm64_side_cert.rootno != rootno ||
	(ExitNo)base.op2 != child->arm64_side_cert.exitno) {
    return 0;
  }
  parentno = (TraceNo)base.op1;
  if (!((trace_link_acq(child) == rootno ||
	 trace_link_acq(child) == parentno) &&
	 trace_linktype_acq(child) == LJ_TRLINK_ROOT &&
	 trace_mcloop_acq(child) == 0) &&
	!(trace_link_acq(child) == childno &&
	  trace_linktype_acq(child) == LJ_TRLINK_LOOP &&
	  trace_mcloop_acq(child) != 0 &&
	  trace_mcloop_acq(child) < trace_szmcode_acq(child) &&
	  (trace_mcloop_acq(child) & (sizeof(MCode)-1u)) == 0)) {
    return 0;
  }
  parent = traceref_fromgco_safe(gcref_acq(tv->slot[parentno]));
  if (!trace_runnable_acq(parent, parentno) ||
	trace_traceno_acq(parent) != parentno ||
	trace_root_acq(parent) != rootno ||
	parent->arm64_side_cert.rootno != rootno ||
	!trace_arm64_side_certificate_valid_held(J, parent) ||
	(!deep_graph_valid &&
	 (parent->arm64_side_cert.parentno != rootno ||
	  !trace_arm64_root_direct_side_present(J, tv, root, rootno, parentno)))) {
    return 0;
  }
  if (trace_ir_acq(parent) == NULL || trace_nins_acq(parent) <= REF_BASE ||
	trace_nins_acq(parent) >= REF_DROP)
    return 0;
  parentbase = ir_load_acq(&trace_ir_acq(parent)[REF_BASE]);
  if (parentbase.o != IR_BASE || parentbase.t.irt != IRT_PGC ||
	(ExitNo)parentbase.op2 != parent->arm64_side_cert.exitno ||
	(!deep_graph_valid && (TraceNo)parentbase.op1 != rootno)) {
    return 0;
  }
  exittab = trace_exittab_acq(child);
  nexits = trace_exittab_nslots_acq(child);
  if (exittab == NULL || trace_exitstub_acq(child) == NULL ||
	  trace_nsnap_acq(child) == 0 ||
	  trace_nsnap_acq(child) == ~(MSize)0 ||
	  nexits != trace_nsnap_acq(child)+1u ||
	  (uintptr_t)(void *)trace_exitstub_acq(child) <
	    (uintptr_t)ARM64_EXIT_FALLBACK_WORDS*sizeof(MCode))
	return 0;
  fallback = exitstub_trace_fallback_addr_(trace_exitstub_acq(child));
  for (i = 0; i < nexits; i++) {
	uintptr_t target_bits = trace_arm64_first_side_pointer_bits(
	  la_loadptr_acq((void *const *)&exittab[i]));
	uintptr_t fallback_bits = trace_arm64_first_side_pointer_bits(
	  trace_exittarget_arm64_encode(J2G(J), fallback));
	if (target_bits != fallback_bits &&
	    !trace_root_entry_nested_exit_target_valid(J, root, rootno,
	      childno, (ExitNo)i, rootview, target_bits))
	  return 0;
  }
  arena = lj_arena_of(child);
  return arena != NULL && !lj_arena_ishuge(arena) &&
	lj_arena_lifetime_state_acq(arena, lj_arena_cellof(child)) ==
	  LJ_ARENA_LIFETIME_LIVE &&
	lj_arena_root_state_acq(arena, lj_arena_cellof(child)) ==
	  LJ_ARENA_ROOT_MEMBER &&
	tracevec_acq(J) == tv &&
	gcref_acq(tv->slot[rootno]) == obj2gco(root) &&
	gcref_acq(tv->slot[parentno]) == obj2gco(parent) &&
	gcref_acq(tv->slot[childno]) == obj2gco(child) &&
	trace_runnable_acq(root, rootno) &&
	trace_runnable_acq(parent, parentno) &&
	trace_runnable_acq(child, childno) &&
	trace_root_acq(child) == rootno &&
	trace_nextside_acq(root) == rootview->nextside &&
	trace_nchild_acq(root) == rootview->nchild;
}


static int trace_root_entry_first_child_view_acq(jit_State *J,
	GCtrace *parent, TraceNo parentno, uint32_t sourceop,
	const TraceArm64LoopView *rootview,
	TraceArm64FirstChildEntryView *view, int full_audit)
{
  TraceArm64FirstChildEntryView current;
  TraceVec *tv = tracevec_acq(J);
  TraceNo childno = rootview->nextside;
  int found_direct = 0;
  int deep_graph_valid = 0;
  MSize i;
  memset(view, 0, sizeof(*view));
  if (rootview->nchild == 0)
    return childno == 0;
  if (tv == NULL || rootview->nchild > tv->sizetrace || childno == 0)
    return 0;
  for (i = 0; i < rootview->nchild; i++) {
    GCtrace *child;
    IRIns base;
    if (childno == 0 || childno == parentno ||
        (MSize)childno >= tv->sizetrace ||
        (child = traceref_fromgco_safe(gcref_acq(tv->slot[childno]))) == NULL ||
        !trace_runnable_acq(child, childno) ||
        trace_ir_acq(child) == NULL || trace_nins_acq(child) <= REF_BASE ||
        trace_nins_acq(child) >= REF_DROP)
      return 0;
    base = ir_load_acq(&trace_ir_acq(child)[REF_BASE]);
    if (base.o != IR_BASE || base.t.irt != IRT_PGC)
      return 0;
    if ((TraceNo)base.op1 == parentno) {
      if (!trace_root_entry_side_view_acq(J, parent, parentno, sourceop,
	    childno, rootview, &current, full_audit)) {
	return 0;
      }
      if (!found_direct) {
	*view = current;
	found_direct = 1;
      }
    } else {
      TraceNo immediate = (TraceNo)base.op1;
      GCtrace *mid = (MSize)immediate < tv->sizetrace ?
	traceref_fromgco_safe(gcref_acq(tv->slot[immediate])) : NULL;
      IRIns midbase;
      if (mid == NULL || trace_ir_acq(mid) == NULL ||
	  trace_nins_acq(mid) <= REF_BASE ||
	  trace_nins_acq(mid) >= REF_DROP)
	return 0;
      midbase = ir_load_acq(&trace_ir_acq(mid)[REF_BASE]);
      if (midbase.o != IR_BASE || midbase.t.irt != IRT_PGC)
	return 0;
      if ((TraceNo)midbase.op1 != parentno && !deep_graph_valid) {
	if (!trace_arm64_side_graph_valid(J, parent, parentno,
	      rootview->nextside, rootview->nchild))
	  return 0;
	deep_graph_valid = 1;
      }
      if (!trace_root_entry_nested_side_member_valid(
	    J, parent, parentno, childno, rootview, deep_graph_valid))
	return 0;
    }
    childno = trace_nextside_acq(child);
  }
  return found_direct && childno == 0 && tracevec_acq(J) == tv &&
    trace_nchild_acq(parent) == rootview->nchild &&
    trace_nextside_acq(parent) == rootview->nextside;
}

#if defined(LUA_USE_ASSERT)
#define TRACE_ROOT_ENTRY_SIDE_FULL_AUDIT 1
#else
#define TRACE_ROOT_ENTRY_SIDE_FULL_AUDIT 0
#endif

/* Validate and publish one root-trace entry intent without allocating,
** waiting, entering SMR, invoking callbacks or raising an error. The gate
** close/recheck handshake makes the published TG-local jit_base the lifetime
** lease for every metadata and mcode load below. Rejection never repairs stale
** bytecode: a fresh root may reload and redispatch, while a post-update JFORL
** must recover the branch from its preserved consumed instruction. */
LJTraceRootEntry LJ_FASTCALL
lj_trace_enter_root(jit_State *J, const BCIns *pc, TraceNo traceno,
		    lua_State *L, TValue *base, BCIns sourceins,
		    TValue *frame_top, uint32_t entry_mode)
{
  LJTraceRootEntry result = { NULL, NULL };
  global_State *g;
  TGState *tg;
  TValue *stack, *maxstack, *top;
  uintptr_t basep, stackp, maxstackp, topp, frame_topp, mcodep;
  TraceVec *tv, *tv2;
  GCtrace *T, *T2;
  GCfunc *fn;
  GCproto *pt;
  TraceArm64LoopView view, view2;
  TraceArm64FirstChildEntryView childview, childview2;
  MCode *mcode;
  MSize szmcode;
  ASMFunction target;
#if LJ_ABI_PAUTH
  uintptr_t target_bits;
#endif
  uint32_t sourceop = (uint32_t)bc_op(sourceins);

  if (J == NULL || pc == NULL || L == NULL || base == NULL || traceno == 0 ||
      (TraceNo)bc_d(sourceins) != traceno ||
      (sourceop == (uint32_t)BC_JFORL ? entry_mode > 2u : entry_mode != 0u) ||
      !trace_root_entry_source_valid(sourceop) ||
      !trace_root_entry_source_admitted(sourceop) ||
      ((uintptr_t)(const void *)pc & (sizeof(BCIns)-1u)) != 0)
    return result;
  g = G(L);
  if (g == NULL || J != G2J(g) || (tg = L->tg_hint) == NULL || tg->gl != g ||
      G2TG(g) != tg || lj_tg_flags_test_acq(tg, TGF_DEAD) ||
      lj_tg_load_cur_L(tg) != L || !lj_tg_owns_state_acq(tg, L) ||
      lj_tg_actor_acq(tg) != lj_thr_actor_current() || L->base != base)
    return result;
  stack = mref_acq(L->stack, TValue);
  maxstack = mref_acq(L->maxstack, TValue);
  top = L->top;
  basep = (uintptr_t)(void *)base;
  stackp = (uintptr_t)(void *)stack;
  maxstackp = (uintptr_t)(void *)maxstack;
  topp = (uintptr_t)(void *)top;
  frame_topp = (uintptr_t)(void *)frame_top;
  if (stack == NULL || maxstack == NULL || maxstackp <= stackp ||
      basep < stackp ||
      basep - stackp < (uintptr_t)(1 + LJ_FR2) * sizeof(TValue) ||
      basep >= maxstackp ||
      top == NULL || topp < stackp || topp > maxstackp ||
      (basep-stackp) % sizeof(TValue) != 0 ||
      (topp-stackp) % sizeof(TValue) != 0 ||
      (sourceop != (uint32_t)BC_JFUNCF &&
       (topp < basep || frame_top != NULL)) ||
      lj_tg_load_jit_base(tg) != NULL ||
      lj_tg_vmstate_load_acq(tg) != (int32_t)~LJ_VMST_INTERP ||
      lj_tg_in_native_acq(tg) != 0 || trace_root_entry_request_pending(tg))
    return result;
  fn = curr_func(L);
  if (!isluafunc(fn))
    return result;
  pt = funcproto(fn);
  if ((uintptr_t)pt->framesize >
	(maxstackp - basep) / (uintptr_t)sizeof(TValue))
    return result;
  if (sourceop == (uint32_t)BC_JFUNCF) {
    uintptr_t expected_top = basep +
	(uintptr_t)pt->framesize * (uintptr_t)sizeof(TValue);
    BCIns expected_ins = BCINS_AD(BC_JFUNCF, pt->framesize, traceno);
    if (frame_top == NULL || frame_topp != expected_top ||
	frame_topp > maxstackp || (frame_topp-stackp) % sizeof(TValue) != 0 ||
	pc != proto_bc(pt) || sourceins != expected_ins ||
	(BCIns)la_load32_acq((const uint32_t *)pc) != sourceins)
      return result;
  }

  if (sourceop == BC_JITERL) {
    BCReg a = bc_a(sourceins);
    TValue key;
    if (a < 3u || a >= pt->framesize) return result;
    key.u64 = tv_rawload_acq(&base[a]);
    if (tvisnil(&key) || key.u64 != tv_rawload_acq(&base[a-1u])) return result;
  }

  if (!lj_gc2_jit_entry_open(g)) {
    gc2_jit_sweep_displaced_rel(g, 1);
    return result;
  }
  if (gc2_jit_mark_auto_yield_acq(g) != 0)
    gc2_jit_mark_auto_yield_rel(g, 0);
  trace_test_root_entry_pause_for(LJ_TRACE_ROOT_ENTRY_PAUSE_PREPUBLISH, traceno);
  lj_tg_store_jit_base(tg, base);
  trace_test_root_entry_published();
  la_fence_seq();
  trace_test_root_entry_pause_for(LJ_TRACE_ROOT_ENTRY_PAUSE_POSTPUBLISH, traceno);
  if (!lj_gc2_jit_entry_open(g)) {
    gc2_jit_sweep_displaced_rel(g, 1);
    goto reject_published;
  }
  if (trace_root_entry_request_pending(tg))
    goto reject_published;

  T = trace_root_entry_slot_acq(J, traceno, &tv);
  if (!trace_runnable_acq(T, traceno) ||
      !trace_root_entry_start_valid(sourceop, trace_startins_acq(T)) ||
      !trace_root_entry_loop_view_acq(T, traceno, pc, pt, sourceop, &view) ||
      (sourceop == (uint32_t)BC_JFORL &&
       ((entry_mode == 0u &&
	 view.admission != TRACE_ARM64_INT_FORL_ADMITTED) ||
	(entry_mode == 1u &&
	 view.admission != (TRACE_ARM64_NUM_FORL_ADMITTED |
			    TRACE_ARM64_NUM_FORL_ASCENDING)) ||
	(entry_mode == 2u &&
	 view.admission != (TRACE_ARM64_NUM_FORL_ADMITTED |
			    TRACE_ARM64_NUM_FORL_DESCENDING)))) ||
      !trace_root_entry_arm64_layout_valid(
	&view, T, trace_arm64_cts(g), sourceins) ||
      !trace_root_entry_first_child_view_acq(
	J, T, traceno, sourceop, &view, &childview,
	TRACE_ROOT_ENTRY_SIDE_FULL_AUDIT) ||
      !trace_root_entry_bytecode_valid(pc, pt, traceno, sourceop,
				       view.startins, sourceins))
    goto reject_published;
  mcode = view.mcode;
  szmcode = view.szmcode;
  mcodep = (uintptr_t)(void *)mcode;
  if (mcode == NULL || szmcode == 0 ||
      ((uintptr_t)szmcode & (sizeof(MCode)-1u)) != 0 ||
      (mcodep & (sizeof(MCode)-1u)) != 0 ||
      mcodep > ~(uintptr_t)0-(uintptr_t)szmcode)
    goto reject_published;
#if LJ_ABI_PAUTH
  target = trace_mcauth_acq(T);
  target_bits = trace_arm64_first_side_function_bits(target);
  if (target == NULL || (uintptr_t)lj_ptr_strip(target) != mcodep)
    goto reject_published;
#else
  target = (ASMFunction)(void *)mcode;
#endif

  /* Reacquire the publication and every field that grants entry after the
  ** target loads. This catches slot replacement, retirement, repatching and a
  ** torn body view without extending authority beyond the TG lifetime lease. */
  T2 = trace_root_entry_slot_acq(J, traceno, &tv2);
  /* The publication certificate binds immutable layout to this allocation.
  ** Reacquire every body pointer/extent and mutable authority after the target
  ** load. Parent snapshot state and exact exit targets remain live checks even
  ** though the immutable body layout is bound by the publication seal. */
  if (tv2 != tv || T2 != T || !trace_runnable_acq(T2, traceno) ||
      !trace_root_entry_loop_view_acq(T2, traceno, pc, pt, sourceop,
				      &view2) ||
      !trace_root_entry_loop_view_equal(&view, &view2) ||
      !trace_root_entry_first_child_view_acq(
	J, T2, traceno, sourceop, &view2, &childview2,
	TRACE_ROOT_ENTRY_SIDE_FULL_AUDIT) ||
      !trace_root_entry_first_child_view_equal(&childview, &childview2) ||
      !trace_root_entry_start_valid(sourceop, view2.startins) ||
      !trace_root_entry_bytecode_valid(pc, pt, traceno, sourceop,
				       view2.startins, sourceins))
    goto reject_published;
#if LJ_ABI_PAUTH
  if (trace_arm64_first_side_function_bits(trace_mcauth_acq(T2)) !=
	target_bits ||
      (uintptr_t)lj_ptr_strip(target) != mcodep)
    goto reject_published;
#endif
  trace_test_root_entry_pause_for(LJ_TRACE_ROOT_ENTRY_PAUSE_POSTMETADATA, traceno);
  if (trace_root_entry_request_pending(tg) ||
      (sourceop == BC_JFUNCF &&
       !trace_arm64_entrybc_matches(&T2->arm64_root_cert, pt)) ||
      !trace_root_entry_bytecode_valid(pc, pt, traceno, sourceop,
				       view2.startins, sourceins))
    goto reject_published;
  /* Test-only boundary after the final admission recheck. A request published
  ** here must be observed by native XPOLL, not retroactively rejected by this
  ** helper before the VM branches to the already validated target. */
  trace_test_root_entry_pause_for(LJ_TRACE_ROOT_ENTRY_PAUSE_POSTADMISSION, traceno);
  setsbufL(&tg->tmpbuf, L);
  trace_test_root_entry_succeeded();
  result.trace = T;
  result.target = target;
  return result;

reject_published:
  lj_tg_store_jit_base(tg, NULL);
  trace_test_root_entry_cleaned();
  return result;
}
#endif

static void trace_preserve_proto_for_pc(global_State *g, const BCIns *pc)
{
  if (!pc || gc2_phase_acq(g) == LJ_GC2_IDLE)
    return;
  /* proto_bc() starts immediately after GCproto, so allocator coverage can
  ** resolve this interior pointer to its exact allocation in bounded time.
  ** This avoids an O(root-spine) search per PC and, critically, has no shared
  ** walk budget that can silently drop an owner edge. */
  (void)lj_gc2_mark_proto_for_pc(g, pc);
}

static void trace_preserve_snapshot_pcs(global_State *g, GCtrace *T)
{
  LJGC2Lease startlease;
  SnapShot *snap = trace_snap_acq(T);
  SnapEntry *snapmap = trace_snapmap_acq(T);
  GCobj *startpt = trace_startptgco_acq(T);
  const BCIns *startbc = NULL, *startend = NULL;
  MSize nsnapmap = trace_nsnapmap_acq(T);
  SnapNo i, nsnap = trace_nsnap_acq(T);
  if (!snap || !snapmap)
    return;
  /* Every trace directly owns its starting prototype, which
  ** trace_preservebody_inner() has already preserved. Most snapshot PCs name
  ** that same bytecode body. Resolve its interval once and avoid restarting a
  ** potentially long ownership-spine walk for every such snapshot/requeue. */
  (void)trace_proto_pc_candidate(g, startpt, &startbc, &startend,
				 &startlease);
  (void)lj_gc_flush_root_pending(g);
  for (i = 0; i < nsnap; i++) {
    SnapShot *s = &snap[i];
    MSize ofs = snap_mapofs_acq(s);
    MSize nent = snap_nent_acq(s);
    SnapEntry *map;
    if (ofs >= nsnapmap || nent >= nsnapmap - ofs) {
      lj_gc2_lease_release(&startlease);
      return;
    }
    map = &snapmap[ofs];
    {
      const BCIns *pc = snap_pc_acq(&map[nent]);
      if (startbc && trace_pc_in_proto_range(
	    pc, startbc, (MSize)(startend - startbc)))
	continue;
      trace_preserve_proto_for_pc(g, pc);
    }
  }
  lj_gc2_lease_release(&startlease);
}

static void trace_preserve_kgc(global_State *g, GCtrace *T)
{
  IRIns *irbase = trace_ir_acq(T);
  IRRef ref;
  if (!irbase)
    return;
  for (ref = trace_nk_acq(T); ref < REF_TRUE; ref++) {
    IRIns *ir = &irbase[ref];
    IRIns irs = ir_load_acq(ir);
    if (irs.o == IR_KGC) {
      GCobj *o = ir_kgc_load_acq(ir);
      trace_preserve_body_obj(g, o);
    }
    if (irt_is64(irs.t) && irs.o != IR_KNULL)
      ref++;
  }
}

/* Checked preservation is reserved for a certified parked native frame. The
** ordinary retired-body walk above remains best-effort and preserves every
** edge it can; this variant instead rejects the frame snapshot when any exact
** child cannot be admitted, so GC2 never counts a partial graph as stable. */
static int trace_preserve_kgc_checked(global_State *g, GCtrace *T)
{
  IRIns *irbase = trace_ir_acq(T);
  IRRef ref;
  if (!irbase)
    return 0;
  for (ref = trace_nk_acq(T); ref < REF_TRUE; ref++) {
    IRIns *ir = &irbase[ref];
    IRIns irs = ir_load_acq(ir);
    if (irs.o == IR_KGC) {
      GCobj *o = ir_kgc_load_acq(ir);
      if (!o || lj_gc2_markobj_status(g, o, NULL) < 0)
	return 0;
    }
    if (irt_is64(irs.t) && irs.o != IR_KNULL)
      ref++;
  }
  return 1;
}

static int trace_preserve_snapshot_pcs_checked(global_State *g, GCtrace *T)
{
  LJGC2Lease startlease;
  SnapShot *snap = trace_snap_acq(T);
  SnapEntry *snapmap = trace_snapmap_acq(T);
  GCobj *startpt = trace_startptgco_acq(T);
  const BCIns *startbc, *startend;
  MSize nsnapmap = trace_nsnapmap_acq(T);
  SnapNo i, nsnap = trace_nsnap_acq(T);
  GCproto *pt;
  int status;

  memset(&startlease, 0, sizeof(startlease));
  if (!snap || !snapmap || !startpt)
    return 0;
  status = lj_gc2_obj_lease_acquire(g, startpt, (uint32_t)~LJ_TPROTO,
				     NULL, &startlease);
  if (status < 0)
    return 0;
  pt = gco2pt(startpt);
  if (!lj_gc2_valid_proto_for_traverse_held(g, pt, &startlease)) {
    lj_gc2_lease_release(&startlease);
    return 0;
  }
  startbc = proto_bc(pt);
  startend = startbc + pt->sizebc;
  (void)lj_gc_flush_root_pending(g);
  for (i = 0; i < nsnap; i++) {
    SnapShot *s = &snap[i];
    MSize ofs = snap_mapofs_acq(s);
    MSize nent = snap_nent_acq(s);
    MSize nextofs = snap_nextofs_acq(T, s);
    MSize remaining;
    SnapEntry *map;
    const BCIns *pc;
    if (ofs >= nsnapmap || nextofs < ofs || nextofs > nsnapmap) {
      lj_gc2_lease_release(&startlease);
      return 0;
    }
    remaining = nextofs - ofs;
    if (nent > remaining || remaining - nent < (MSize)(1 + LJ_FR2)) {
      lj_gc2_lease_release(&startlease);
      return 0;
    }
    map = &snapmap[ofs];
    pc = snap_pc_acq(&map[nent]);
    if (!trace_pc_in_proto_range(pc, startbc,
				 (MSize)(startend - startbc)) &&
	!lj_gc2_mark_proto_for_pc(g, pc)) {
      lj_gc2_lease_release(&startlease);
      return 0;
    }
  }
  lj_gc2_lease_release(&startlease);
  return 1;
}

static int trace_preservebody_inner_checked(global_State *g, GCtrace *T)
{
  LJGC2Lease bodylease, exitlease;
  GCobj *startpt;
  MCode **exittab;
  int status;

  memset(&bodylease, 0, sizeof(bodylease));
  memset(&exitlease, 0, sizeof(exitlease));
  status = lj_gc2_mem_lease_acquire(g, T, &bodylease);
  if (status < 0)
    return 0;
  if (LJ_UNLIKELY(!trace_body_refs_valid(g, T, NULL)) ||
      !trace_preserve_kgc_checked(g, T))
    goto fail;
  startpt = trace_startptgco_acq(T);
  if (!startpt || lj_gc2_markobj_expected_status(
	      g, startpt, (uint32_t)~LJ_TPROTO, NULL) < 0)
    goto fail;
  if (!trace_preserve_snapshot_pcs_checked(g, T))
    goto fail;
  if (!lj_gc2_mark_trace_slot_status(g, trace_link_acq(T)) ||
      !lj_gc2_mark_trace_slot_status(g, trace_nextroot_acq(T)) ||
      !lj_gc2_mark_trace_slot_status(g, trace_nextside_acq(T)))
    goto fail;
  exittab = trace_exittab_acq(T);
  if (exittab && !trace_exittab_ismcode(T)) {
    status = lj_gc2_mem_lease_acquire(g, exittab, &exitlease);
    if (status < 0)
      goto fail;
  }
  lj_gc2_lease_release(&exitlease);
  lj_gc2_lease_release(&bodylease);
  return 1;

fail:
  lj_gc2_lease_release(&exitlease);
  lj_gc2_lease_release(&bodylease);
  return 0;
}

static void trace_preservebody_inner(global_State *g, GCtrace *T)
{
  /* Retired traces are SMR-protected bodies, but stale bytecode readers can
  ** still redispatch through their start/snapshot PCs until the grace period
  ** completes. Preserve those prototype owners along with the body and
  ** auxiliary exit table. The compact body can also contain GC operands that
  ** stale machine-code readers/snapshot restorers may still load, so preserve
  ** those object bodies without treating the retired trace as a live trace slot.
  ** Published live traces mark the same graph through traversal.
  */
  (void)lj_gc2_markmem(g, T);
  if (LJ_UNLIKELY(!trace_body_refs_valid(g, T, NULL)))
    return;
  trace_preserve_kgc(g, T);
  trace_preserve_proto_obj(g, trace_startptgco_acq(T));
  trace_preserve_snapshot_pcs(g, T);
  /* A retire publisher can overlap the last semantic traversal that would have
  ** followed these direct trace links. Raw-marking T must not make that later
  ** traversal see ALREADY while silently dropping the targets. */
  lj_gc2_mark_trace_slot(g, trace_link_acq(T));
  lj_gc2_mark_trace_slot(g, trace_nextroot_acq(T));
  lj_gc2_mark_trace_slot(g, trace_nextside_acq(T));
  {
    MCode **exittab = trace_exittab_acq(T);
    if (exittab && !trace_exittab_ismcode(T))
      (void)lj_gc2_markmem(g, exittab);
  }
}

static void trace_preservebody(global_State *g, GCtrace *T)
{
  lj_gc2_smr_read_enter(g);
  trace_preservebody_inner(g, T);
  lj_gc2_smr_read_leave(g);
}

/* Preserve the complete semantic graph of an exact native-pinned body. A
** normal GC2 trace traversal deliberately ignores traceno==0, but retirement
** may clear that field while a generated native frame still owns the body.
** Validate through the reserved public slot before the first T dereference;
** the caller's frame pin keeps its IR/snapshot payload and allocation resident.
** Outgoing routing fields remain retirement-owned until post-call activation
** supplies the separate FLUSHJ/JIT-base exclusion documented for that path. */
int lj_trace_native_mark_pinned(global_State *g, GCtrace *T, TraceNo traceno)
{
  jit_State *J;
  GCtrace *slot;
  int valid = 0;
  if (!g || !T || traceno == 0)
    return 0;
  J = G2J(g);
  if (!lj_gc2_smr_read_try(g))
    return 0;
  slot = traceref_safe(J, traceno);
  if (slot != T || trace_native_pins_acq(slot) == 0 ||
      !trace_body_refs_valid(g, slot, NULL))
    goto out;
  if (!trace_preservebody_inner_checked(g, slot))
    goto out;
  slot = traceref_safe(J, traceno);
  valid = slot == T && trace_native_pins_acq(slot) != 0;
out:
  lj_gc2_smr_read_leave(g);
  return valid;
}

static int trace_retired_slot_clear(jit_State *J, TraceVec *tv, TraceNo traceno,
				    GCtrace *T)
{
  GCobj *slot;
  if (traceno == 0 || tv == NULL || (MSize)traceno >= tv->sizetrace)
    return 0;
  slot = gcref_acq(tv->slot[traceno]);
  if (slot == obj2gco(T)) {
    setgcrefrel(tv->slot[traceno], NULL);
    if (J->freetrace == 0 || traceno < J->freetrace)
      J->freetrace = traceno;
    return 1;
  }
  return 0;
}

static void trace_retired_slot_release(jit_State *J, GCtrace *T)
{
  TraceNo traceno = trace_traceno_acq(T);
  int cleared = 0;
  TraceVec *tv;
  lj_assertJ(lj_jit_token_held(J),
	     "trace slot release without recorder-token ownership");
  if (LJ_UNLIKELY(trace_native_pins_acq(T) != 0)) {
    lj_assertJ(0, "trace slot released with native execution pin");
    abort();
  }
  if (traceno == 0 && la_load64_acq(&T->retire_epoch) != 0)
    traceno = trace_nextroot_acq(T);
  tv = tracevec_acq(J);
  cleared = trace_retired_slot_clear(J, tv, traceno, T);
  if (!cleared && tv) {
    TraceNo i;
    /*
    ** Retired traces normally reserve their public slot number in nextroot.
    ** Reclaim runs outside the recorder token, while trace-vector growth and
    ** root-chain unlinking are independent publications. If that compact
    ** metadata no longer names the current slot, release by exact body identity
    ** before the body is freed; this is a cold SMR cleanup path, not a semantic
    ** trace root walk.
    */
    for (i = 1; i < tv->sizetrace; i++) {
      if (i != traceno && trace_retired_slot_clear(J, tv, i, T)) {
	traceno = i;
	cleared = 1;
	break;
      }
    }
  }
  trace_test_note_slot_release(traceno, cleared);
  trace_nextroot_rel(T, 0);
  trace_traceno_rel(T, 0);
}

static void trace_slot_retire(jit_State *J, GCtrace *T, TraceNo traceno)
{
  global_State *g = J2G(J);
  lj_assertJ(lj_jit_token_held(J),
	     "trace slot retirement without recorder-token ownership");
  if (mt_active_or_entering_acq(g) || gc2_n_threads_acq(g) > 1 ||
      trace_native_pins_acq(T) != 0) {
    /*
    ** Keep the public trace slot reserved with the retired body until stale
    ** bytecode readers and in-flight exits have aged out. T->traceno and
    ** retire_epoch remain the runnable gate, so VM/recorder/assembler entry
    ** paths reject this body, but snapshot restore can still resolve the
    ** exiting trace after its live root/side links have been unlinked. Sticky MT
    ** mode keeps the same reservation between worker generations, but only until
    ** LJ_FLUSH_EPOCHS completed safepoint generations prove that every stale
    ** reader has quiesced. While retire_epoch is non-zero, nextroot is private
    ** slot-reservation metadata; normal root chains were unlinked before retiring
    ** the trace.
    */
    trace_nextroot_rel(T, traceno);
    trace_traceno_rel(T, 0);
    traceslot_publish(J, traceno, T);
  } else {
    trace_retired_slot_release(J, T);
  }
}

/* Complete the JIT-state half of a previously published retirement claim.
** GC2 may publish the claim while another TG records, but only the token
** owner may disconnect the public slot or update J->freetrace. */
static int trace_finish_slot_retire(jit_State *J, GCtrace *T)
{
  TraceNo traceno;
  int debug_done;
  lj_assertJ(lj_jit_token_held(J),
	     "trace destructor without recorder-token ownership");
  /* Optional GDB descriptor mutation is process-global. It is deliberately
  ** nonwaiting; the body stays on the retire list and a later grace pass retries
  ** before physical free if another universe currently owns that descriptor.
  */
  debug_done = lj_gdbjit_deltrace(J, T);
  traceno = trace_traceno_acq(T);
  if (traceno != 0) {
    trace_slot_retire(J, T, traceno);
  }
  return debug_done;
}

#if defined(EXITSTATE_PCREG) || (LJ_UNWIND_JIT && !EXITTRACE_VMSTATE) || \
    defined(LUA_USE_ASSERT)
static LJ_AINLINE int trace_exit_body_match(const GCtrace *T, TraceNo traceno)
{
  if (T == NULL || traceno == 0)
    return 0;
  if (trace_traceno_acq(T) == traceno)
    return 1;
  /*
  ** Retired traces stay published in their public slot until the SMR epoch
  ** expires. They are not runnable because traceno is cleared, but in-flight
  ** machine-code exits may still carry the public trace number and need the
  ** preserved snapshot body to restore interpreter state.
  */
  return trace_traceno_acq(T) == 0 &&
	 la_load64_acq(&T->retire_epoch) != 0 &&
	 trace_nextroot_acq(T) == traceno;
}
#endif

uint32_t lj_trace_reclaim_retired(global_State *g, uint64_t completed_epoch)
{
  jit_State *J;
  TraceVec *tv;
  GCtrace *rt;
  uint64_t pin_release_seq;
  uint32_t reclaimed = 0;
  int token = 0, retry_same_epoch = 0;
  if (!g || completed_epoch == 0)
    return 0;
  J = G2J(g);
  /*
  ** Slot release updates J->freetrace and must serialize with the sole recorder.
  ** Reclamation is opportunistic: never wait for a peer that owns the token,
  ** because that recorder may itself be waiting for the outer SMR reclaim pass to
  ** finish. The caller will retry at a later completed epoch.
  */
  if (!lj_jit_token_held(J)) {
    if (!lj_jit_token_try(J))
      return 0;
    token = 1;
  }
  if (!lj_gc2_jit_reclaim_context_acq(g) || !lj_jit_token_held(J)) {
    if (token)
      lj_jit_token_release(J);
    return 0;
  }
  pin_release_seq = la_load64_acq(&J->trace_pin_release_seq);
  /* The previous scan records this epoch only when every requeue is stable
  ** until either the epoch advances or a final native unpin changes the paired
  ** sequence. Sweep otherwise calls this routine once per 64-cell quarantine
  ** slice and repeatedly detaches the same list, turning bounded arena progress
  ** into quadratic work. A trace retired after that scan cannot be ready in
  ** this same epoch and its publisher preserves both sides of list publication. */
  if (J->trace_reclaim_epoch == completed_epoch &&
      J->trace_reclaim_pin_seq == pin_release_seq) {
    if (token)
      lj_jit_token_release(J);
    return 0;
  }
  lj_assertG(lj_gc2_jit_reclaim_context_acq(g) && lj_jit_token_held(J),
	     "trace retire-list detach without exclusive reclaim gate");
  tv = tracevec_retired_head_xchg_acqrel(J, NULL);
  while (tv) {
    if (LJ_UNLIKELY(
	!lj_gc2_mem_registered_known_reclaim_held(g, tv))) {
      /* xchg transferred the complete list to this exclusive owner. Losing an
      ** unvalidated head would also lose every successor, while reading next
      ** without a certificate would be a UAF. Fail before either action. */
      lj_assertG(0, "invalid detached retired TraceVec identity");
      abort();
    }
    TraceVec *next = tracevec_retired_next_acq(tv);
    tracevec_retired_next_rel(tv, NULL);
    if (la_load64_acq(&tv->retire_epoch) < completed_epoch) {
      tracevec_free(g, tv);
      reclaimed++;
    } else {
      tracevec_retired_push(J, tv);
    }
    tv = next;
  }
  rt = trace_retired_head_xchg_acqrel(J, NULL);
  while (rt) {
    if (LJ_UNLIKELY(
	!lj_gc2_mem_registered_known_reclaim_held(g, rt))) {
      lj_assertG(0, "invalid detached retired trace identity");
      abort();
    }
    GCtrace *next = trace_retired_next_acq(rt);
    trace_retired_link_unlinked_rel(rt);
    if (trace_body_retire_ready(rt, completed_epoch)) {
      if (trace_native_pins_acq(rt) != 0) {
	/* A final unpin publishes trace_pin_release_seq. Memoize this stable
	** blocked scan instead of detaching the same mature list on every bounded
	** reclaim quantum during a long foreign call. */
	trace_retired_push_preserved_reclaim(J, rt);
	rt = next;
	continue;
      }
      if (trace_retired_unpublished_acq(rt)) {
	/* Scratch bodies never had a trace slot, prototype/root-spine edge,
	** debugger registration or executable mcode publication. The completed
	** epoch plus this exclusive owner is sufficient for exact destruction;
	** running public-trace unlink logic would manufacture semantic meaning
	** from deliberately NULL compact fields. */
	if (!trace_freebody_(g, rt, 1, 0)) {
	  retry_same_epoch = 1;
	  trace_retired_push_preserved_reclaim(J, rt);
	  rt = next;
	  continue;
	}
	reclaimed++;
	rt = next;
	continue;
      }
      if (trace_has_runnable_inbound_link(J, rt)) {
	retry_same_epoch = 1;
	trace_retired_push_preserved_reclaim(J, rt);
	rt = next;
	continue;
      }
      /*
      ** The completed generation and the outer zero-reader SMR gate jointly prove
      ** that no stale bytecode entry or native exit can still require this public
      ** trace number. Clear the exact body identity before making the number free;
      ** a replacement trace may publish the same number immediately afterward.
      */
      if (!trace_finish_slot_retire(J, rt)) {
	retry_same_epoch = 1;
	trace_retired_push_preserved_reclaim(J, rt);
	rt = next;
	continue;
      }
      if (trace_traceno_acq(rt) != 0 || trace_nextroot_acq(rt) != 0)
	trace_retired_slot_release(J, rt);
      /* The sweep-owner reclaim gate runs only after its bounded bridge/root
      ** prune detached every old object. Avoid a redundant unbounded spine walk
      ** while the world is otherwise ready for bounded quarantine progress.
      ** IDLE reclaim still needs the compatibility unlink for traces retired by
      ** an ordinary jit.flush() before another sweep has detached their root.
      */
      if (gc2_phase_acq(g) != LJ_GC2_SWEEP &&
	  lj_gc_unlink_root_obj(g, obj2gco(rt)) ==
	    LJ_GC_ROOT_UNLINK_UNPROVEN) {
	/* An invalid ownership entry was severed without reading its foreign
	** successor, or the bounded scan could not prove target absence. Keep the
	** exact retired body list-owned: freeing it while a hidden root edge may
	** still name it would turn fail-closed spine damage into an arena UAF. */
	retry_same_epoch = 1;
	trace_retired_push_preserved_reclaim(J, rt);
	rt = next;
	continue;
      }
      if (!trace_freebody_(g, rt, 1, 0)) {
	/* A malformed/stale compact header is not an allocator contract. Keep the
	** exact body and its mcode references discoverable instead of turning a
	** validation failure into an unbounded-size free or executable UAF.
	*/
	retry_same_epoch = 1;
	trace_retired_push_preserved_reclaim(J, rt);
	rt = next;
	continue;
      }
      reclaimed++;
    } else {
      trace_retired_push_preserved_reclaim(J, rt);
    }
    rt = next;
  }
  /* Epoch-young and native-pin-blocked bodies are stable until the paired epoch
  ** or release sequence changes. Ready bodies with transient inbound, debugger,
  ** or validation failures remain eligible for a same-epoch retry: another body
  ** later in this batch may remove their last inbound link, and quarantine
  ** progress can depend on that retry. */
  if (!retry_same_epoch) {
    J->trace_reclaim_pin_seq = pin_release_seq;
    J->trace_reclaim_epoch = completed_epoch;
  }
  if (token)
    lj_jit_token_release(J);
  return reclaimed;
}

static int trace_ptr_in_mcode_span(const void *ptr, uintptr_t lo, uintptr_t hi)
{
  uintptr_t p = (uintptr_t)ptr;
  return p >= lo && p < hi;
}

static int trace_ptr_in_mcode_area(const void *ptr, uintptr_t rxlo,
				   uintptr_t rxhi, uintptr_t rwlo,
				   uintptr_t rwhi)
{
  return trace_ptr_in_mcode_span(ptr, rxlo, rxhi) ||
	 trace_ptr_in_mcode_span(ptr, rwlo, rwhi);
}

static int trace_mcode_area_refs(global_State *g, GCtrace *T, uintptr_t rxlo,
				 uintptr_t rxhi, uintptr_t rwlo,
				 uintptr_t rwhi)
{
  MCode *mcode;
  MCode *exitstub;
  MCode **exittab;
  MSize i, nexits;
  SnapNo nsnap;
  if (!T)
    return 0;
  /* Partial assembler output is never committed, linked or registered with a
  ** debugger. Its active mcode area has independent list ownership, so the
  ** raw scratch retire node contributes no executable-area reference. */
  if (trace_retired_unpublished_acq(T))
    return 0;
  if (LJ_UNLIKELY(!trace_body_refs_valid(g, T, &nsnap)))
    return 1;  /* Keep mcode if a stale retired body cannot be decoded safely. */
  mcode = trace_mcode_acq(T);
  exitstub = trace_exitstub_acq(T);
  exittab = trace_exittab_acq(T);
  if (trace_ptr_in_mcode_area(mcode, rxlo, rxhi, rwlo, rwhi) ||
      trace_ptr_in_mcode_area(exitstub, rxlo, rxhi, rwlo, rwhi))
    return 1;
  if (!exittab)
    return 0;
  if (trace_exittab_ismcode(T))
    return trace_ptr_in_mcode_area(exittab, rxlo, rxhi, rwlo, rwhi);
  nexits = (MSize)nsnap;
#if LJ_ARM64_JIT_EXIT_TARGET_SLOTS
  if (trace_root_acq(T) != 0)
    nexits++;
#endif
  for (i = 0; i < nexits; i++)
    if (trace_ptr_in_mcode_area(
#if LJ_ARM64_JIT_EXIT_TARGET_SLOTS
		trace_exittarget_arm64_acq(T, (ExitNo)i),
#else
		la_loadptr_acq((void *const *)&exittab[i]),
#endif
		rxlo, rxhi, rwlo, rwhi))
      return 1;
  return 0;
}

#ifdef LJ_TRACE_TEST_HELPERS
int lj_trace_test_body_mcode_refs(global_State *g, GCtrace *T, MCode *area,
				  size_t size)
{
  uintptr_t lo = (uintptr_t)(void *)area;
  if (!g || !T || !area || size == 0 || lo > UINTPTR_MAX-size)
    return 0;
  return trace_mcode_area_refs(g, T, lo, lo+size, lo, lo+size);
}
#endif

int lj_trace_retired_mcode_refs(global_State *g, MCode *area, size_t size)
{
  jit_State *J;
  GCtrace *T;
  MCode *rwarea;
  uintptr_t rxlo, rxhi, rwlo, rwhi;
  int pinned_ref = 0;
  if (!g || !area || size == 0)
    return 0;
  J = G2J(g);
  rwarea = lj_mcode_area_rw(area);
  rxlo = (uintptr_t)area;
  rxhi = rxlo + size;
  rwlo = (uintptr_t)rwarea;
  rwhi = rwlo + size;
  {
    TraceNo i, sizetrace = trace_sizetrace_acq(J);
    for (i = 1; i < sizetrace; i++) {
      GCtrace *slot = traceref_safe(J, i);
      if (trace_mcode_area_refs(g, slot, rxlo, rxhi, rwlo, rwhi)) {
	if (trace_native_pins_acq(slot) == 0)
	  return LJ_TRACE_MCODE_REF_ACTIVE;
	pinned_ref = 1;
      }
    }
  }
  for (T = trace_retired_head_acq(J); T != NULL;) {
    GCtrace *next;
    if (LJ_UNLIKELY(
	!lj_gc2_mem_registered_known_reclaim_held(g, T))) {
      /* The recorder token and exact-thread SMR writer pin this live retire
      ** list. Treat an invalid head as structural corruption; stopping early
      ** would falsely prove the candidate mcode area unreferenced. */
      lj_assertG(0, "invalid retired trace during mcode reference scan");
      abort();
    }
    next = trace_retired_next_acq(T);
    if (trace_mcode_area_refs(g, T, rxlo, rxhi, rwlo, rwhi)) {
      if (trace_native_pins_acq(T) == 0)
	return LJ_TRACE_MCODE_REF_ACTIVE;
      pinned_ref = 1;
    }
    T = next;
  }
  return pinned_ref ? LJ_TRACE_MCODE_REF_PINNED_ONLY :
	 LJ_TRACE_MCODE_REF_NONE;
}

void lj_trace_freeretired(global_State *g)
{
  jit_State *J = G2J(g);
  TraceVec *tv = tracevec_retired_head_xchg_acqrel(J, NULL);
  GCtrace *rt;
  while (tv) {
    if (LJ_UNLIKELY(!lj_gc2_mem_registered(g, tv))) {
      lj_assertG(0, "invalid terminal detached retired TraceVec");
      abort();
    }
    TraceVec *next = tracevec_retired_next_acq(tv);
    tracevec_free(g, tv);
    tv = next;
  }
  rt = trace_retired_head_xchg_acqrel(J, NULL);
  while (rt) {
    if (LJ_UNLIKELY(!lj_gc2_mem_registered(g, rt))) {
      lj_assertG(0, "invalid terminal detached retired trace");
      abort();
    }
    GCtrace *next = trace_retired_next_acq(rt);
    int freed;
    /* lj_trace_freestate() has already verified and freed the active trace
    ** vector. Do not route close-time body draining through the runtime slot
    ** release helper: there is no slot left to clear and no token-free write to
    ** J->freetrace is permitted. */
    if (!trace_retired_unpublished_acq(rt))
      lj_gdbjit_deltrace_close(g, rt);
    freed = trace_freebody_(g, rt, 0, 1);
    lj_assertG(freed, "invalid retired trace body at VM close");
    UNUSED(freed);
    rt = next;
  }
}

typedef struct TraceRootCycleGuard {
  const void *anchor;
  uint64_t power;
  uint64_t length;
} TraceRootCycleGuard;

static LJ_AINLINE void trace_root_cycle_init(TraceRootCycleGuard *guard,
					     const void *head)
{
  guard->anchor = head;
  guard->power = 1;
  guard->length = 0;
}

static LJ_AINLINE int trace_root_cycle_step(TraceRootCycleGuard *guard,
					    const void *next)
{
  if (next && next == guard->anchor)
    return 0;
  guard->length++;
  if (guard->length == guard->power) {
    guard->anchor = next;
    guard->length = 0;
    if (guard->power <= ~(uint64_t)0 / 2u)
      guard->power *= 2u;
  }
  return 1;
}

/* The caller retains an outer SMR reader through this complete transaction.
** Normal preservation/disconnection may nest readers, but a nested reader
** reuses that admitted thread depth and cannot wait behind a later closer.
** A pending ABORT must remain inspectable until its active recorder finishes;
** token/recorder refusal preserves the graph and asks the root pass to retry. */
static int trace_retire_pending_consume(jit_State *J, TraceNo traceno,
					GCtrace *T)
{
  int token = 0;
  if (lj_trace_state_load(J) != LJ_TRACE_IDLE)
    return 0;
  if (!lj_jit_token_held(J)) {
    if (!lj_jit_token_try(J))
      return 0;
    token = 1;
  }
  if (lj_trace_state_load(J) != LJ_TRACE_IDLE) {
    if (token)
      lj_jit_token_release(J);
    return 0;
  }
  /* A peer flush may have completed the request before token admission.
  ** Neither a stale body nor a replacement at the same number is ours. */
  if (traceref_safe(J, traceno) == T && trace_retire_pending_acq(T)) {
    lj_assertJ(trace_traceno_acq(T) == traceno &&
	       trace_root_acq(T) == 0 &&
	       !trace_runnable_acq(T, traceno) &&
	       la_load64_acq(&T->retire_epoch) == 0,
	       "invalid deferred root-abort retirement");
    trace_scope_clear_slot(J, traceno, T, lj_gc2_retire_epoch(J2G(J)), 0);
  }
  if (token)
    lj_jit_token_release(J);
  return 1;
}

int lj_trace_markvecs(global_State *g, int gc2)
{
  jit_State *J = G2J(g);
  TraceVec *tv;
  GCtrace *rt, *nextrt;
  TraceVec *nexttv;
  TraceRootCycleGuard guard;
  int complete = 1;
  UNUSED(gc2);  /* Compatibility argument: GC2 is the sole runtime collector. */
  /* Production root scans already own a reader. Require tracked same-universe
  ** depth as well: an independent-universe fallback count does not authorize
  ** the nested reader elision used by preservation and disconnection. */
  if (!lj_gc2_smr_read_tracked_try(g))
    return 0;
  tv = tracevec_acq(J);
  if (tv) {
    (void)lj_gc2_markmem(g, tv);
    /*
    ** The trace vector is raw VM metadata and must survive concurrent readers,
    ** but its slots are not semantic roots. Stock LuaJIT lets a dead prototype
    ** and its root traces die together: live prototypes, active TG vmstates and
    ** live trace links mark the needed trace bodies. Marking every published
    ** slot here creates a trace->prototype cycle and keeps throwaway compiled
    ** chunks alive indefinitely.
    */
    {
      TraceNo i, sizetrace = trace_sizetrace_acq(J);
      /*
      ** A nonzero encoded retirement claim gates new entry before semantic links
      ** are removed. Preserve any such slot body; ordinary unretired live traces
      ** still derive reachability from prototypes, links and TG vmstates.
      */
      for (i = 1; i < sizetrace; i++) {
	GCtrace *T = traceref_safe(J, i);
	if (T) {
	  /* Pending loads precede epoch loads: clearing the request after its
	  ** epoch claim must not leave a root-preservation handoff gap. */
	  int pending = trace_retire_pending_acq(T);
	  if (pending || la_load64_acq(&T->retire_epoch) != 0)
	    trace_preserve_retired_body(g, T);
	  if (pending && !trace_retire_pending_consume(J, i, T))
	    complete = 0;
	}
      }
    }
  }
  tv = tracevec_retired_head_acq(J);
  trace_root_cycle_init(&guard, tv);
  while (tv != NULL && lj_gc2_mem_registered(g, tv)) {
    nexttv = tracevec_retired_next_acq(tv);
    (void)lj_gc2_markmem_registered(g, tv);
    tv = nexttv;
    if (LJ_UNLIKELY(!trace_root_cycle_step(&guard, tv)))
      goto incomplete;
  }
  if (LJ_UNLIKELY(tv != NULL))
    goto incomplete;
  rt = trace_retired_head_acq(J);
  trace_root_cycle_init(&guard, rt);
  while (rt != NULL && lj_gc2_mem_registered(g, rt)) {
    nextrt = trace_retired_next_acq(rt);
    trace_preserve_retired_body(g, rt);
    rt = nextrt;
    if (LJ_UNLIKELY(!trace_root_cycle_step(&guard, rt)))
      goto incomplete;
  }
  if (rt != NULL)
    goto incomplete;
  lj_gc2_smr_read_leave(g);
  return complete;
incomplete:
  lj_gc2_smr_read_leave(g);
  return 0;
}

/* Find a free trace number. */
static TraceNo trace_findfree(jit_State *J)
{
  MSize osz, lim;
  TraceVec *oldtv, *newtv;
#ifdef LJ_TRACE_TEST_HELPERS
  (void)la_add32_acqrel(&trace_test_findfree_calls, 1);
#endif
  if (J->freetrace == 0)
    J->freetrace = 1;
  for (; J->freetrace < trace_sizetrace_acq(J); J->freetrace++)
    if (gcref_acq(*traceslot_ref_acq(J, J->freetrace)) == NULL) {
      trace_test_note_findfree_reuse(J->freetrace);
      return J->freetrace++;
    }
  /* Need to grow trace array. */
  lim = (MSize)jit_param_acq(J, JIT_P_maxtrace) + 1;
  if (lim < 2) lim = 2; else if (lim > 65535) lim = 65535;
  osz = trace_sizetrace_acq(J);
  if (osz >= lim)
    return 0;  /* Too many traces. */
  newtv = tracevec_new(J->L, lim);
  /*
  ** Trace-body reclaim clears public slots and frees retired bodies after the
  ** SMR grace period. Hold an SMR read section while copying and publishing the
  ** replacement vector so reclaim cannot clear/free a copied retired slot before
  ** the new vector becomes the current publication.
  */
  lj_gc2_smr_read_enter(J2G(J));
  oldtv = tracevec_acq(J);
  osz = trace_sizetrace_acq(J);
  if (oldtv)
    memcpy(newtv->slot, oldtv->slot, osz*sizeof(GCRef));
  tracevec_publish(J, newtv);
  tracevec_retire(J, oldtv);
  lj_gc2_smr_read_leave(J2G(J));
  trace_test_note_findfree_grow(J->freetrace);
  return J->freetrace;
}

#ifdef LUAJIT_USE_PERFTOOLS
/*
** Create symbol table of JIT-compiled code. For use with Linux perf tools.
** Example usage:
**   perf record -f -e cycles luajit test.lua
**   perf report -s symbol
**   rm perf.data /tmp/perf-*.map
*/
#include <stdio.h>
#include <unistd.h>

static FILE *perftools_native_fopen(lua_State *L, const char *fname)
{
  FILE *fp;
  lj_native_enter(L2TG(L));
  fp = fopen(fname, "w");
  (void)lj_native_leave(L);
  return fp;
}

static void perftools_native_fprintf(lua_State *L, FILE *fp, uintptr_t mcode,
				     MSize szmcode, TraceNo traceno,
				     const char *name, BCLine lineno)
{
  lj_native_enter(L2TG(L));
  fprintf(fp, "%lx %x TRACE_%d::%s:%u\n",
	  (long)mcode, szmcode, traceno, name, lineno);
  (void)lj_native_leave(L);
}

static void perftools_addtrace(jit_State *J, GCtrace *T)
{
  static FILE *fp;
  lua_State *L = J->L;
  GCproto *pt = trace_startpt_acq(T);
  const BCIns *startpc = trace_startpc_acq(T);
  MCode *mcode = trace_mcode_acq(T);
  MSize szmcode = trace_szmcode_acq(T);
  TraceNo traceno = trace_traceno_acq(T);
  const char *name = proto_chunknamestr_acq(pt);
  BCLine lineno;
  if (name[0] == '@' || name[0] == '=')
    name++;
  else
    name = "(string)";
  lj_assertX(startpc >= proto_bc(pt) && startpc < proto_bc(pt) + pt->sizebc,
	     "trace PC out of range");
  lineno = lj_debug_line(pt, proto_bcpos(pt, startpc));
  if (!fp) {
    char fname[40];
    sprintf(fname, "/tmp/perf-%d.map", getpid());
    if (!(fp = perftools_native_fopen(L, fname))) return;
    setlinebuf(fp);
  }
  perftools_native_fprintf(L, fp, (uintptr_t)mcode, szmcode, traceno,
			   name, lineno);
}
#endif

typedef struct TraceCompactBodyPlan {
  GCtrace *body;
  GCtrace *source;
  IRIns *ir;
  SnapShot *snap;
  SnapEntry *snapmap;
  const SnapShot *source_snap;
  const SnapEntry *source_snapmap;
  IRRef nins;
  IRRef nk;
  SnapNo nsnap;
  MSize nsnapmap;
  GCSize size;
#if LJ_TARGET_ARM64
  uint64_t arm64_generation;
  MSize arm64_nentrybc;
#endif
} TraceCompactBodyPlan;

/* Restore the exact semantic constructor header for a compact trace body.
** The reserved snapshot tail stays opaque: it has no ownership until the
** private body initializer installs its derived pointers. */
static void trace_compact_scratch_init(GCtrace *T, IRIns *ir,
	IRRef nins, IRRef nk, SnapNo nsnap, MSize nsnapmap)
{
  setgcrefnullrel(T->nextgc);
  la_store8_rel(&T->gct, (uint8_t)~LJ_TTRACE);
  lj_obj_setgcflags(obj2gco(T), 0);
#if LJ_GC64
  la_store32_rel(&T->unused_gc64, 0);
#endif
#if LJ_TARGET_ARM64
  la_store64_rel(&T->arm64_generation, 0);
  la_store32_rel(&T->arm64_nentrybc, 0);
  memset(&T->arm64_root_cert, 0, sizeof(T->arm64_root_cert));
  memset(&T->arm64_side_cert, 0, sizeof(T->arm64_side_cert));
#endif
  setgcrefnullrel(T->gclist);
  trace_traceno_rel(T, 0);
  la_storeptr_rel((void **)&T->ir, ir);
  la_store32_rel(&T->nins, nins);
  la_store32_rel(&T->nk, nk);
  la_store16_rel(&T->nsnap, (uint16_t)nsnap);
  la_store32_rel(&T->nsnapmap, nsnapmap);
  la_storeptr_rel((void **)&T->snap, NULL);
  la_storeptr_rel((void **)&T->snapmap, NULL);
  trace_startpt_clear(T);
  setmrefrel(T->startpc, NULL);
  la_store32_rel(&T->startins, 0);
  la_store32_rel(&T->szmcode, 0);
  la_storeptr_rel((void **)&T->mcode, NULL);
  trace_exittab_rel(T, NULL);
  trace_exitstub_rel(T, NULL);
#if LJ_ABI_PAUTH
  la_storefunc_rel(&T->mcauth, NULL);
#endif
  la_store32_rel(&T->mcloop, 0);
  trace_nchild_rel(T, 0);
  la_store16_rel(&T->spadjust, 0);
  trace_link_rel(T, 0);
  traceno16_rel(&T->root, 0);
  trace_nextroot_rel(T, 0);
  trace_nextside_rel(T, 0);
  la_store8_rel(&T->sinktags, 0);
  la_store8_rel(&T->topslot, 0);
  la_store8_rel(&T->linktype, 0);
  la_store8_rel(&T->unused1, 0);
  la_store32_rel(&T->native_pins, 0);
  la_store64_rel(&T->retire_epoch, 0);
  trace_retired_link_unlinked_rel(T);
#ifdef LUAJIT_USE_GDBJIT
  trace_gdbjit_entry_rel(T, NULL);
#endif
}

/* Capture the complete compact geometry without mutating either owner. This
** is the last fallible validation before private body initialization. */
static int trace_compact_body_plan(jit_State *J, GCtrace *body,
	TraceCompactBodyPlan *plan)
{
  TraceCompactBodyPlan local;
  GCtrace *source;
  GCSize size, expected;
  SnapNo checked_nsnap;
  char *p;

  if (J == NULL || body == NULL || plan == NULL || body != J->curfinal)
    return 0;
  source = &J->cur;
  if (body == source || la_load8_acq(&body->gct) != (uint8_t)~LJ_TTRACE ||
      gcref_acq(body->nextgc) != NULL ||
      lj_obj_gcflags(obj2gco(body)) != 0 ||
      gcref_acq(body->gclist) != NULL ||
      trace_traceno_acq(body) != 0 || trace_link_acq(body) != 0 ||
      trace_root_acq(body) != 0 || trace_nextroot_acq(body) != 0 ||
      trace_nextside_acq(body) != 0 || trace_nchild_acq(body) != 0 ||
      trace_spadjust_acq(body) != 0 || trace_startptgco_acq(body) != NULL ||
      trace_startpc_acq(body) != NULL || trace_startins_acq(body) != 0 ||
      trace_snap_acq(body) != NULL || trace_snapmap_acq(body) != NULL ||
      trace_szmcode_acq(body) != 0 || trace_mcode_acq(body) != NULL ||
      trace_exittab_acq(body) != NULL || trace_exitstub_acq(body) != NULL ||
      trace_mcloop_acq(body) != 0 || la_load8_acq(&body->sinktags) != 0 ||
      trace_topslot_acq(body) != 0 || trace_linktype_acq(body) != 0 ||
      la_load8_acq(&body->unused1) != 0 ||
      trace_native_pinword_acq(body) != 0 ||
      la_load64_acq(&body->retire_epoch) != 0 ||
      trace_retired_link_acq(body) != TRACE_RETIRED_LINK_UNLINKED)
    return 0;
#if LJ_GC64
  if (la_load32_acq(&body->unused_gc64) != 0)
    return 0;
#endif
#if LJ_ABI_PAUTH
  if (trace_mcauth_acq(body) != NULL)
    return 0;
#endif
#ifdef LUAJIT_USE_GDBJIT
  if (trace_gdbjit_entry_acq(body) != NULL)
    return 0;
#endif

  local.nins = trace_nins_acq(body);
  local.nk = trace_nk_acq(body);
  local.nsnap = trace_nsnap_acq(body);
  local.nsnapmap = trace_nsnapmap_acq(body);
  if (local.nins != trace_nins_acq(source) ||
      local.nk != trace_nk_acq(source) ||
      local.nsnap != trace_nsnap_acq(source) ||
      local.nsnapmap != trace_nsnapmap_acq(source) ||
      (local.nsnap != 0 && trace_snap_acq(source) == NULL) ||
      (local.nsnapmap != 0 && trace_snapmap_acq(source) == NULL) ||
      !trace_size_checked(J2G(J), body, &size, &checked_nsnap))
    return 0;

  p = (char *)body + ((sizeof(GCtrace)+7)&~7);
  local.ir = trace_ir_acq(body);
  if (local.ir == NULL || &local.ir[local.nk] != (IRIns *)p)
    return 0;
  p += (MSize)(local.nins-local.nk) * sizeof(IRIns);
  local.snap = (SnapShot *)p;
  p += (MSize)local.nsnap * sizeof(SnapShot);
  local.snapmap = (SnapEntry *)p;
  p += local.nsnapmap * sizeof(SnapEntry);
#if LJ_TARGET_ARM64
  local.arm64_nentrybc = la_load32_acq(&body->arm64_nentrybc);
  if (bc_op(trace_startins_acq(source)) == BC_FUNCF) {
    GCproto *pt = trace_startpt_acq(source);
    if (!pt || !local.arm64_nentrybc ||
        local.arm64_nentrybc+1u != pt->sizebc) return 0;
  } else if (local.arm64_nentrybc != 0) {
    return 0;
  }
  p += local.arm64_nentrybc * sizeof(BCIns);
#endif
  expected = (GCSize)(p-(char *)body);
  if (checked_nsnap != local.nsnap || size != expected)
    return 0;

#if LJ_TARGET_ARM64
  local.arm64_generation = la_load64_acq(&body->arm64_generation);
  if (!local.arm64_generation ||
      la_load64_acq(&body->arm64_root_cert.generation) != 0 ||
      la_load64_acq(&body->arm64_side_cert.generation) != 0) return 0;
#endif
  local.body = body;
  local.source = source;
  local.source_snap = trace_snap_acq(source);
  local.source_snapmap = trace_snapmap_acq(source);
  local.size = size;
  *plan = local;
  return 1;
}

/* Initialize only the private compact body. This deliberately performs no
** allocation, callback, ownership transfer, GC-root/slot publication, mcode
** commit, SMR operation or recorder-state transition. */
static void trace_compact_body_init(jit_State *J,
	const TraceCompactBodyPlan *plan)
{
  GCtrace *T = plan->body;
  GCtrace *source = plan->source;

  /* Preserve the upstream trace_save() semantic-header copy. Destination-only
  ** ownership is replaced below before this private body can be published. */
  memcpy(T, source, sizeof(GCtrace));
  setgcrefnullrel(T->nextgc);
  newwhite(J2G(J), T);
  la_store8_rel(&T->gct, (uint8_t)~LJ_TTRACE);
#if LJ_TARGET_ARM64
  trace_arm64_admission_rel(T, trace_arm64_admission_acq(source));
  la_store64_rel(&T->arm64_generation, plan->arm64_generation);
  la_store32_rel(&T->arm64_nentrybc, plan->arm64_nentrybc);
  memset(&T->arm64_root_cert, 0, sizeof(T->arm64_root_cert));
  memset(&T->arm64_side_cert, 0, sizeof(T->arm64_side_cert));
#elif LJ_GC64
  la_store32_rel(&T->unused_gc64, 0);
#endif
  setgcrefnullrel(T->gclist);
  la_storeptr_rel((void **)&T->ir, plan->ir);
  if (plan->nsnap != 0)
    memcpy(plan->snap, plan->source_snap,
	   (MSize)plan->nsnap*sizeof(SnapShot));
  if (plan->nsnapmap != 0)
    memcpy(plan->snapmap, plan->source_snapmap,
	   plan->nsnapmap*sizeof(SnapEntry));
  la_storeptr_rel((void **)&T->snap, plan->snap);
  la_storeptr_rel((void **)&T->snapmap, plan->snapmap);
#if LJ_ABI_PAUTH
  la_storefunc_rel(&T->mcauth, lj_ptr_sign(
	 ptrauth_nop_cast(ASMFunction, trace_mcode_acq(source)), T));
#endif
  la_store32_rel(&T->native_pins, 0);
  la_store64_rel(&T->retire_epoch, 0);
  trace_retired_link_unlinked_rel(T);
#ifdef LUAJIT_USE_GDBJIT
  trace_gdbjit_entry_rel(T, NULL);
#endif
}

#if LJ_TARGET_ARM64
static void trace_compact_body_reset(const TraceCompactBodyPlan *plan)
{
  trace_compact_scratch_init(plan->body, plan->ir, plan->nins, plan->nk,
	plan->nsnap, plan->nsnapmap);
  la_store64_rel(&plan->body->arm64_generation, plan->arm64_generation);
  la_store32_rel(&plan->body->arm64_nentrybc, plan->arm64_nentrybc);
}

static int trace_compact_body_initialized_valid(jit_State *J,
	const TraceCompactBodyPlan *plan)
{
  global_State *g = J2G(J);
  GCtrace *T = plan->body;
  GCtrace *source = plan->source;

  if (T != J->curfinal || source != &J->cur ||
      la_load8_acq(&T->gct) != (uint8_t)~LJ_TTRACE ||
      gcref_acq(T->nextgc) != NULL ||
      lj_obj_gcflags(obj2gco(T)) != (uint8_t)curwhite(g) ||
      gcref_acq(T->gclist) != NULL ||
      trace_nins_acq(T) != plan->nins || trace_nk_acq(T) != plan->nk ||
      trace_nsnap_acq(T) != plan->nsnap ||
      trace_nsnapmap_acq(T) != plan->nsnapmap ||
      trace_ir_acq(T) != plan->ir || trace_snap_acq(T) != plan->snap ||
      trace_snapmap_acq(T) != plan->snapmap ||
      trace_startptgco_acq(T) != trace_startptgco_acq(source) ||
      trace_startpc_acq(T) != trace_startpc_acq(source) ||
      trace_startins_acq(T) != trace_startins_acq(source) ||
      trace_szmcode_acq(T) != trace_szmcode_acq(source) ||
      trace_mcode_acq(T) != trace_mcode_acq(source) ||
      trace_exittab_acq(T) != trace_exittab_acq(source) ||
      trace_exitstub_acq(T) != trace_exitstub_acq(source) ||
      trace_mcloop_acq(T) != trace_mcloop_acq(source) ||
      trace_nchild_acq(T) != trace_nchild_acq(source) ||
      trace_spadjust_acq(T) != trace_spadjust_acq(source) ||
      trace_traceno_acq(T) != trace_traceno_acq(source) ||
      trace_link_acq(T) != trace_link_acq(source) ||
      trace_root_acq(T) != trace_root_acq(source) ||
      trace_nextroot_acq(T) != trace_nextroot_acq(source) ||
      trace_nextside_acq(T) != trace_nextside_acq(source) ||
      la_load8_acq(&T->sinktags) != la_load8_acq(&source->sinktags) ||
      trace_topslot_acq(T) != trace_topslot_acq(source) ||
      trace_linktype_acq(T) != trace_linktype_acq(source) ||
      la_load8_acq(&T->unused1) != la_load8_acq(&source->unused1) ||
      trace_native_pinword_acq(T) != 0 ||
      la_load64_acq(&T->retire_epoch) != 0 ||
      trace_retired_link_acq(T) != TRACE_RETIRED_LINK_UNLINKED ||
      !trace_body_refs_valid(g, T, NULL))
    return 0;
#if LJ_GC64
  if (trace_arm64_admission_acq(T) != trace_arm64_admission_acq(source) ||
      la_load64_acq(&T->arm64_generation) != plan->arm64_generation ||
      la_load32_acq(&T->arm64_nentrybc) != plan->arm64_nentrybc ||
      la_load64_acq(&T->arm64_root_cert.generation) != 0)
    return 0;
#endif
#ifdef LUAJIT_USE_GDBJIT
  if (trace_gdbjit_entry_acq(T) != NULL)
    return 0;
#endif
  if ((plan->nsnap != 0 &&
       memcmp(plan->snap, plan->source_snap,
	      (MSize)plan->nsnap*sizeof(SnapShot)) != 0) ||
      (plan->nsnapmap != 0 &&
       memcmp(plan->snapmap, plan->source_snapmap,
	      plan->nsnapmap*sizeof(SnapEntry)) != 0))
    return 0;
  return 1;
}

static int trace_arm64_side_certificate_valid_held(jit_State *J,
	GCtrace *T);

static int trace_arm64_side_publish_initialized_revalidate_held(
	jit_State *J, GCtrace *T, const LJTraceArm64SideParentCert *cert,
	const TraceCompactBodyPlan *compact,
	const TraceArm64SidePublishPlan *plan)
{
  TraceArm64FirstSideLoopView view;
  GCtrace *body;
  int compact_ok, sealed_ok, parent_ok, valid;

  if (J == NULL || T == NULL || cert == NULL || compact == NULL ||
	plan == NULL || T != &J->cur || (body = J->curfinal) == NULL ||
	body != plan->childbody || body != compact->body ||
	compact->source != T || cert->tracev == NULL ||
	cert->tracev != J->arm64_side_parent.tracev ||
	cert->body != J->arm64_side_parent.body ||
	cert->mcode != J->arm64_side_parent.mcode ||
	cert->rootmcode != J->arm64_side_parent.rootmcode ||
	cert->continuation != J->arm64_side_parent.continuation ||
	cert->continuationins != J->arm64_side_parent.continuationins ||
	cert->parent != J->arm64_side_parent.parent ||
	cert->root != J->arm64_side_parent.root ||
	cert->exitno != J->arm64_side_parent.exitno ||
	cert->child != J->arm64_side_parent.child) {
    return 0;
  }
  compact_ok = trace_compact_body_initialized_valid(J, compact);
  sealed_ok = trace_arm64_side_certificate_sealed_valid_held(J, body);
  parent_ok = trace_arm64_side_parent_revalidate_held(J, cert, &view);
  if (!compact_ok || !sealed_ok || !parent_ok) {
	return 0;
  }

  valid = plan->tracev == cert->tracev &&
	plan->childslot == &cert->tracev->slot[cert->child] &&
	plan->parent == cert->body && plan->root == view.rootbody &&
	plan->childbody == body &&
	plan->parentsnap == &view.snap[cert->exitno] &&
	plan->parent_exitslot == &view.exittab[cert->exitno] &&
	plan->parent_fallback == view.fallback &&
	plan->parent_fallback_encoding_bits == view.fallback_encoding_bits &&
	plan->child_mcode == trace_mcode_acq(body) &&
	plan->child_target_encoding_bits ==
	  trace_arm64_first_side_pointer_bits(
	    trace_exittarget_arm64_encode(J2G(J), trace_mcode_acq(body))) &&
	plan->parentno == cert->parent && plan->childno == cert->child &&
	plan->exitno == cert->exitno &&
	plan->parent_old_head == view.nextside &&
	plan->parent_old_nchild == view.nchild &&
	trace_nextside_acq(body) == plan->parent_old_head &&
	plan->parent_topslot == view.snaptopslot &&
	plan->child_topslot == trace_topslot_acq(body) &&
	trace_traceno_acq(body) == cert->child &&
	trace_root_acq(body) == cert->root &&
	((trace_link_acq(body) == cert->root &&
	  trace_linktype_acq(body) == LJ_TRLINK_ROOT &&
	  trace_mcloop_acq(body) == 0) ||
	 (trace_link_acq(body) == cert->child &&
	  trace_linktype_acq(body) == LJ_TRLINK_LOOP &&
	  trace_mcloop_acq(body) != 0 &&
	  trace_mcloop_acq(body) < trace_szmcode_acq(body) &&
	  (trace_mcloop_acq(body) & (sizeof(MCode)-1u)) == 0)) &&
	trace_nextroot_acq(body) == 0 &&
	trace_nchild_acq(body) == 0 &&
	trace_arm64_admission_acq(body) == TRACE_ARM64_INT_SIDE_ADMITTED &&
	la_load8_acq(&body->unused1) == 0 &&
	gcref_acq(*plan->childslot) == (const GCobj *)LJ_TRACE_PENDING &&
	trace_arm64_first_side_pointer_bits(
	  la_loadptr_acq((void *const *)plan->parent_exitslot)) ==
	  plan->parent_fallback_encoding_bits &&
	snap_topslot_acq(plan->parentsnap) == plan->parent_topslot;
  return valid;
}

/* Seal the exact child and selected parent exit after compact initialization,
** while the parent remains pinned by SMR. This record is immutable once the
** child becomes reachable through the trace vector. */
static int trace_arm64_side_certify_held(jit_State *J, GCtrace *T,
	const LJTraceArm64SideParentCert *parentcert)
{
  TraceArm64FirstSideLoopView v;
  LJArm64SideCertificate c;
  uint64_t generation, parent_generation;

  if (J == NULL || T == NULL || parentcert == NULL ||
	!trace_arm64_side_parent_revalidate_held(J, parentcert, &v) ||
	trace_arm64_admission_acq(T) != TRACE_ARM64_INT_SIDE_ADMITTED ||
	la_load64_acq(&T->arm64_side_cert.generation) != 0 ||
	la_load64_acq(&T->arm64_root_cert.generation) != 0)
    return 0;
  generation = la_load64_acq(&T->arm64_generation);
  parent_generation = la_load64_acq(&v.parent->arm64_generation);
  if (generation == 0 || parent_generation == 0)
    return 0;
  memset(&c, 0, sizeof(c));
  c.body = T; c.parent = v.parent;
  c.ir = trace_ir_acq(T); c.snap = trace_snap_acq(T);
  c.snapmap = trace_snapmap_acq(T);
  c.startpt = trace_startptgco_acq(T); c.startpc = trace_startpc_acq(T);
  c.mcode = trace_mcode_acq(T); c.exittab = trace_exittab_acq(T);
  c.exitstub = trace_exitstub_acq(T);
  c.nins = trace_nins_acq(T); c.nk = trace_nk_acq(T);
  c.nsnap = trace_nsnap_acq(T); c.nsnapmap = trace_nsnapmap_acq(T);
  c.szmcode = trace_szmcode_acq(T); c.mcloop = trace_mcloop_acq(T);
  c.spadjust = trace_spadjust_acq(T); c.topslot = trace_topslot_acq(T);
  c.startins = trace_startins_acq(T);
  c.traceno = trace_traceno_acq(T); c.rootno = trace_root_acq(T);
  c.link = trace_link_acq(T); c.nextroot = trace_nextroot_acq(T);
  c.nchild = trace_nchild_acq(T);
  c.linktype = trace_linktype_acq(T);
  c.admission = trace_arm64_admission_acq(T); c.sinktags = T->sinktags;
  c.parentno = parentcert->parent;
  c.exitno = parentcert->exitno;
  c.parent_snap = &v.snap[parentcert->exitno];
  c.parent_snapmap = v.snapmap;
  c.parent_mcode = v.mcode; c.parent_exittab = v.exittab;
  c.parent_exitstub = v.exitstub;
  c.parent_nins = v.nins; c.parent_nk = v.nk;
  c.parent_nsnap = v.nsnap; c.parent_nsnapmap = v.nsnapmap;
  c.parent_szmcode = v.szmcode; c.parent_mcloop = v.mcloop;
  c.parent_spadjust = v.spadjust; c.parent_topslot = v.topslot;
  /* The parent edge is published after this certificate is sealed. Sealed
  ** validation separately accepts the exact prepublication topology. */
  c.parent_nextroot = v.nextroot;
  c.parent_root = v.root;
  c.parent_link = v.link; c.parent_linktype = (uint8_t)v.linktype;
  c.parent_admission = v.parent_admission;
  c.parent_sinktags = v.sinktags;
  c.continuationins = v.continuationins;
  T->arm64_side_cert = c;
  la_store64_rel(&T->arm64_side_cert.parent_generation,
	parent_generation);
  la_store64_rel(&T->arm64_side_cert.generation, generation);
#if defined(LJ_TRACE_TEST_HELPERS) && \
    (defined(LJ_ARM64_SIDE_ASM_TEST) || \
     defined(LJ_ARM64_FIRST_SIDE_PUBLISH_TEST))
  if (!trace_arm64_side_certificate_sealed_valid_held(J, T) ||
	!trace_arm64_side_certificate_mutation_test_held(J, T))
	return 0;
#endif
  return 1;
}

static int trace_arm64_side_certificate_valid_held(jit_State *J,
	GCtrace *T)
{
  const LJArm64SideCertificate *c = &T->arm64_side_cert;
  GCtrace *parent;
  if (!trace_arm64_side_certificate_sealed_valid_held(J, T))
    return 0;

  parent = (GCtrace *)c->parent;
  if (
	trace_nins_acq(parent) != c->parent_nins ||
	trace_nk_acq(parent) != c->parent_nk ||
	trace_szmcode_acq(parent) != c->parent_szmcode ||
	trace_mcloop_acq(parent) != c->parent_mcloop ||
	trace_spadjust_acq(parent) != c->parent_spadjust ||
	trace_topslot_acq(parent) != c->parent_topslot ||
	trace_nextroot_acq(parent) != c->parent_nextroot ||
	trace_root_acq(parent) != c->parent_root ||
	trace_link_acq(parent) != c->parent_link ||
	trace_linktype_acq(parent) != (TraceLink)c->parent_linktype ||
	trace_arm64_admission_acq(parent) != c->parent_admission ||
	parent->sinktags != c->parent_sinktags ||
	trace_topslot_acq(parent) != gco2pt((GCobj *)c->startpt)->framesize ||
	snap_count_acq((SnapShot *)c->parent_snap) != SNAPCOUNT_DONE ||
	snap_topslot_acq((SnapShot *)c->parent_snap) != trace_topslot_acq(T) ||
	trace_arm64_first_side_pointer_bits(la_loadptr_acq(
	  (void *const *)&c->parent_exittab[c->exitno])) !=
	trace_arm64_first_side_pointer_bits(trace_exittarget_arm64_encode(
	  J2G(J), trace_mcode_acq(T))))
    return 0;
  {
	MSize ofs = snap_mapofs_acq((SnapShot *)c->parent_snap);
	MSize nent = snap_nent_acq((SnapShot *)c->parent_snap);
	if (ofs > c->parent_nsnapmap || nent > c->parent_nsnapmap-ofs ||
	    1u+LJ_FR2 > c->parent_nsnapmap-ofs-nent ||
	    snap_pc_acq((SnapEntry *)&c->parent_snapmap[ofs+nent]) != c->startpc)
	  return 0;
  }
  return 1;
}

/* Before the first child edge is published, the selected parent must still
** have its fallback exit and a live snapshot count. Validate only the sealed
** immutable tuple here; the full certificate validator above deliberately
** requires the already-published topology and is reserved for native entry. */
static int trace_arm64_side_certificate_local_valid_held(jit_State *J,
	GCtrace *T)
{
  const LJArm64SideCertificate *c;
  TraceVec *tv;
  GCtrace *parent;
  GCproto *pt;
  BCIns live_continuation;
  const BCIns *bc;
  uint64_t generation, parent_generation;
  int parent_generation_valid;
  if (J == NULL || T == NULL)
	return 0;
  c = &T->arm64_side_cert;
  tv = tracevec_acq(J);
  generation = la_load64_acq(&c->generation);
  parent_generation = la_load64_acq(&c->parent_generation);
  if (generation == 0 || parent_generation == 0 ||
	generation != la_load64_acq(&T->arm64_generation) || c->body != T ||
	c->traceno != trace_traceno_acq(T) || c->ir != trace_ir_acq(T) ||
	c->snap != trace_snap_acq(T) || c->snapmap != trace_snapmap_acq(T) ||
	c->startpt != trace_startptgco_acq(T) ||
	c->startpc != trace_startpc_acq(T) || c->mcode != trace_mcode_acq(T) ||
	c->exittab != trace_exittab_acq(T) || c->nins != trace_nins_acq(T) ||
	c->nk != trace_nk_acq(T) || c->nsnap != trace_nsnap_acq(T) ||
	c->nsnapmap != trace_nsnapmap_acq(T) ||
	c->szmcode != trace_szmcode_acq(T) ||
	c->exitstub != trace_exitstub_acq(T) ||
	c->mcloop != trace_mcloop_acq(T) ||
	c->spadjust != trace_spadjust_acq(T) ||
	c->topslot != trace_topslot_acq(T) ||
	c->rootno != trace_root_acq(T) || c->link != trace_link_acq(T) ||
	c->nextroot != trace_nextroot_acq(T) ||
	c->nchild != trace_nchild_acq(T) ||
	c->linktype != trace_linktype_acq(T) ||
	c->admission != trace_arm64_admission_acq(T) ||
	c->sinktags != T->sinktags ||
	 c->startins != trace_startins_acq(T) || c->parentno == 0 ||
	 c->parentno == c->traceno || c->rootno == 0 ||
	 c->rootno == c->traceno ||
	c->exitno >= c->parent_nsnap || tv == NULL ||
	(MSize)c->parentno >= tv->sizetrace)
	return 0;
  parent = traceref_fromgco_safe(gcref_acq(tv->slot[c->parentno]));
  if (parent == NULL || parent != c->parent ||
	trace_startptgco_acq(parent) != c->startpt ||
	!checkptrGC((GCobj *)c->startpt) ||
	((GCobj *)c->startpt)->gch.gct != (uint32_t)~LJ_TPROTO)
	return 0;
  if (!(((c->link == c->parentno || c->link == c->rootno) &&
	 c->linktype == LJ_TRLINK_ROOT && c->mcloop == 0) ||
	(c->link == c->traceno && c->linktype == LJ_TRLINK_LOOP &&
	 c->mcloop != 0 && c->mcloop < c->szmcode &&
	 (c->mcloop & (sizeof(MCode)-1u)) == 0)))
	return 0;
  pt = gco2pt((GCobj *)c->startpt);
  bc = proto_bc(pt);
  if (!trace_pc_in_proto_range(c->startpc, bc, pt->sizebc))
	return 0;
  live_continuation = (BCIns)la_load32_acq(
	(const uint32_t *)c->startpc);
  if (c->parentno == c->rootno) {
    parent_generation_valid =
	parent_generation == la_load64_acq(&parent->arm64_generation) &&
	parent_generation == la_load64_acq(&parent->arm64_root_cert.generation) &&
	parent->arm64_root_cert.body == parent &&
	trace_root_acq(parent) == 0;
  } else {
    parent_generation_valid = trace_root_acq(parent) == c->rootno &&
	parent->arm64_side_cert.rootno == c->rootno &&
	parent->arm64_side_cert.body == parent &&
	parent->arm64_side_cert.traceno == trace_traceno_acq(parent) &&
	parent->arm64_side_cert.parentno != 0 &&
	parent->arm64_side_cert.parentno != trace_traceno_acq(parent) &&
	parent_generation == la_load64_acq(&parent->arm64_generation) &&
	parent_generation == la_load64_acq(&parent->arm64_side_cert.generation);
  }
  return live_continuation == c->continuationins &&
	parent_generation_valid &&
	trace_nins_acq(parent) == c->parent_nins &&
	trace_nk_acq(parent) == c->parent_nk &&
	trace_mcode_acq(parent) == c->parent_mcode &&
	trace_exittab_acq(parent) == c->parent_exittab &&
	trace_exitstub_acq(parent) == c->parent_exitstub &&
	trace_szmcode_acq(parent) == c->parent_szmcode &&
	trace_mcloop_acq(parent) == c->parent_mcloop &&
	trace_spadjust_acq(parent) == c->parent_spadjust &&
	trace_topslot_acq(parent) == c->parent_topslot &&
	trace_nextroot_acq(parent) == c->parent_nextroot &&
	trace_root_acq(parent) == c->parent_root &&
	trace_link_acq(parent) == c->parent_link &&
	trace_linktype_acq(parent) == (TraceLink)c->parent_linktype &&
	trace_arm64_admission_acq(parent) == c->parent_admission &&
	parent->sinktags == c->parent_sinktags &&
	trace_snap_acq(parent) != NULL &&
	&trace_snap_acq(parent)[c->exitno] == c->parent_snap &&
	trace_snapmap_acq(parent) == c->parent_snapmap &&
	trace_nsnap_acq(parent) == c->parent_nsnap &&
	trace_nsnapmap_acq(parent) == c->parent_nsnapmap;
}

/* Walk sealed parent generations iteratively. Each side certificate binds one
** immediate parent and exact resume snapshot; the walk must reach the one
** canonical root within the root-owned child-count bound. This prevents
** unbounded recursion and rejects parent cycles without allocating state. */
static int trace_arm64_side_certificate_sealed_valid_held(jit_State *J,
	GCtrace *T)
{
  TraceVec *tv;
  GCtrace *root, *current;
  TraceNo rootno;
  MSize count, depth;
  if (J == NULL || T == NULL ||
	  (tv = tracevec_acq(J)) == NULL ||
	  (rootno = trace_root_acq(T)) == 0 ||
	  (MSize)rootno >= tv->sizetrace)
	return 0;
  root = traceref_fromgco_safe(gcref_acq(tv->slot[rootno]));
  if (root == NULL || trace_traceno_acq(root) != rootno ||
	trace_root_acq(root) != 0)
	return 0;
  count = trace_nchild_acq(root);
  if (count > tv->sizetrace || count == ~(MSize)0)
	return 0;
  current = T;
  for (depth = 0; depth <= count; depth++) {
	const LJArm64SideCertificate *cert;
	GCtrace *parent;
	TraceNo currentno, parentno;
	if (!trace_arm64_side_certificate_local_valid_held(J, current))
	  return 0;
	cert = &current->arm64_side_cert;
	currentno = trace_traceno_acq(current);
	parentno = cert->parentno;
	if (parentno == rootno)
	  return tracevec_acq(J) == tv &&
	    gcref_acq(tv->slot[rootno]) == obj2gco(root) &&
	    trace_nchild_acq(root) == count;
	if (parentno == 0 || parentno == currentno ||
	    (MSize)parentno >= tv->sizetrace)
	  return 0;
	parent = traceref_fromgco_safe(gcref_acq(tv->slot[parentno]));
	if (parent == NULL || parent != cert->parent ||
	    trace_traceno_acq(parent) != parentno ||
	    trace_root_acq(parent) != rootno)
	  return 0;
	current = parent;
  }
  return 0;
}

/* Copy the exact immediate-parent ancestry used by the assembler view. Every
** row comes from a sealed side certificate while the caller holds SMR; the
** copied IR_BASE and generation pair let semantic and post-RA admission check
** the chain without following mutable trace storage. */
static int trace_arm64_side_ancestry_capture_held(jit_State *J,
	TraceNo parentno, TraceNo rootno, uint64_t root_generation,
	LJArm64SideAncestor *ancestry, MSize ancestry_capacity,
	uint16_t *ancestry_count)
{
  TraceVec *tv;
  GCtrace *root, *current;
  MSize depth, count;
  if (J == NULL || parentno == 0 || rootno == 0 || ancestry == NULL ||
	  ancestry_count == NULL || root_generation == 0 ||
	  (tv = tracevec_acq(J)) == NULL ||
	  (MSize)parentno >= tv->sizetrace || (MSize)rootno >= tv->sizetrace)
	return 0;
  root = traceref_fromgco_safe(gcref_acq(tv->slot[rootno]));
  if (root == NULL || trace_traceno_acq(root) != rootno ||
	  trace_root_acq(root) != 0 ||
	  la_load64_acq(&root->arm64_generation) != root_generation ||
	  la_load64_acq(&root->arm64_root_cert.generation) != root_generation ||
	  root->arm64_root_cert.body != root)
	return 0;
  count = trace_nchild_acq(root);
  if (ancestry_capacity > UINT16_MAX || count > tv->sizetrace) return 0;
  *ancestry_count = 0;
  if (parentno == rootno)
	return 1;
  current = traceref_fromgco_safe(gcref_acq(tv->slot[parentno]));
  for (depth = 0; depth < ancestry_capacity && depth < count; depth++) {
	const LJArm64SideCertificate *cert;
	LJArm64SideAncestor *row = &ancestry[depth];
	TraceNo currentno, nextno;
	uint64_t generation, parent_generation;
	IRIns base;
	if (current == NULL || trace_traceno_acq(current) != parentno ||
	    trace_root_acq(current) != rootno ||
	    !trace_arm64_side_certificate_valid_held(J, current))
	  return 0;
	cert = &current->arm64_side_cert;
	currentno = trace_traceno_acq(current);
	generation = la_load64_acq(&cert->generation);
	parent_generation = la_load64_acq(&cert->parent_generation);
	nextno = cert->parentno;
	base = ir_load_acq(&trace_ir_acq(current)[REF_BASE]);
	if (generation == 0 || parent_generation == 0 ||
	    cert->parent_nsnap == 0 || cert->exitno >= cert->parent_nsnap ||
	    cert->traceno != currentno || cert->rootno != rootno ||
	    nextno == 0 || nextno == currentno ||
	    base.o != IR_BASE || base.t.irt != IRT_PGC ||
	    (TraceNo)base.op1 != nextno || (ExitNo)base.op2 != cert->exitno)
	  return 0;
	row->generation = generation;
	row->parent_generation = parent_generation;
	row->parent_nsnap = cert->parent_nsnap;
	row->base = base;
	row->traceno = currentno;
	row->parentno = nextno;
	row->rootno = rootno;
	row->exitno = cert->exitno;
	if (nextno == rootno) {
	  if (parent_generation != root_generation) return 0;
	  *ancestry_count = (uint16_t)(depth+1u);
	  return 1;
	}
	if ((MSize)nextno >= tv->sizetrace) return 0;
	current = traceref_fromgco_safe(gcref_acq(tv->slot[nextno]));
	if (current == NULL ||
	    la_load64_acq(&current->arm64_side_cert.generation) !=
	      parent_generation)
	  return 0;
	parentno = nextno;
  }
  return 0;
}

/* Return the certified parent-chain depth for flush ordering. The root-owned
** child count bounds the walk and the sealed check authenticates every parent
** generation before the result is used to order destructive retirement. */
static MSize trace_arm64_side_certificate_depth_held(jit_State *J,
	GCtrace *T)
{
  TraceVec *tv;
  GCtrace *root;
  TraceNo rootno, currentno;
  GCtrace *current;
  MSize count, depth;
  if (J == NULL || T == NULL ||
	  !trace_arm64_side_certificate_sealed_valid_held(J, T) ||
	  (tv = tracevec_acq(J)) == NULL ||
	  (rootno = trace_root_acq(T)) == 0 ||
	  (MSize)rootno >= tv->sizetrace)
	return 0;
  root = traceref_fromgco_safe(gcref_acq(tv->slot[rootno]));
  if (root == NULL || trace_traceno_acq(root) != rootno ||
	  trace_root_acq(root) != 0)
	return 0;
  current = T;
  currentno = trace_traceno_acq(T);
  count = trace_nchild_acq(root);
  if (count == 0 || count > tv->sizetrace)
	return 0;
  for (depth = 1; depth <= count; depth++) {
	TraceNo parentno = current->arm64_side_cert.parentno;
	if (parentno == rootno)
	  return depth;
	if (parentno == 0 || parentno == currentno ||
	    (MSize)parentno >= tv->sizetrace)
	  return 0;
	current = traceref_fromgco_safe(gcref_acq(tv->slot[parentno]));
	if (current == NULL || trace_traceno_acq(current) != parentno ||
	    trace_root_acq(current) != rootno)
	  return 0;
	currentno = parentno;
  }
  return 0;
}

#if defined(LJ_TRACE_TEST_HELPERS) && \
    (defined(LJ_ARM64_SIDE_ASM_TEST) || \
     defined(LJ_ARM64_FIRST_SIDE_PUBLISH_TEST))
/* Flip one byte in each independently sealed field while the body is still
** private. Every mutation must be rejected before publication; restore the
** exact certificate before returning to the transaction. */
static int trace_arm64_side_certificate_mutation_test_held(jit_State *J,
	GCtrace *T)
{
  const size_t offsets[] = {
	(size_t)((char *)&T->arm64_side_cert.generation - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.parent_generation - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.body - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.parent - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.ir - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.snap - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.parent_snap - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.snapmap - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.parent_snapmap - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.startpt - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.startpc - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.mcode - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.exitstub - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.parent_mcode - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.parent_exitstub - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.exittab - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.parent_exittab - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.nins - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.nk - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.nsnap - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.nsnapmap - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.szmcode - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.mcloop - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.spadjust - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.topslot - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.parent_nins - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.parent_nk - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.parent_nsnap - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.parent_nsnapmap - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.parent_szmcode - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.parent_mcloop - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.parent_spadjust - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.parent_topslot - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.startins - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.continuationins - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.traceno - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.rootno - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.link - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.nextroot - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.nchild - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.parentno - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.parent_root - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.parent_link - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.parent_nextroot - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.admission - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.parent_admission - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.linktype - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.parent_linktype - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.sinktags - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.parent_sinktags - (char *)&T->arm64_side_cert),
	(size_t)((char *)&T->arm64_side_cert.exitno - (char *)&T->arm64_side_cert)
  };
  const LJArm64SideCertificate saved = T->arm64_side_cert;
  size_t i;
  for (i = 0; i < sizeof(offsets)/sizeof(offsets[0]); i++) {
	unsigned char *byte = (unsigned char *)&T->arm64_side_cert + offsets[i];
	unsigned char original = *byte;
	*byte ^= 0x80u;
	if (trace_arm64_side_certificate_sealed_valid_held(J, T)) {
	  T->arm64_side_cert = saved;
	  return 0;
	}
	*byte = original;
  }
  T->arm64_side_cert = saved;
  if (!trace_arm64_side_certificate_sealed_valid_held(J, T)) return 0;
  {
    /* A coherent private self-parent view must reject before recursive
    ** certificate traversal. Never replace a live trace/vector slot. */
    GCtrace copy = *T;
    jit_State jcopy = *J;
    TraceVec *original = tracevec_acq(J), *tv;
    TraceNo no = trace_traceno_acq(T);
    int accepted;
    if (!original || no == 0 || no >= original->sizetrace ||
        no == saved.rootno) return 0;
    tv = (TraceVec *)malloc(tracevec_size(original->sizetrace));
    if (!tv) return 0;
    memcpy(tv, original, tracevec_size(original->sizetrace));
    copy.arm64_side_cert.body = &copy;
    copy.arm64_side_cert.parent = &copy;
    copy.arm64_side_cert.parentno = no;
    setgcref(tv->slot[no], obj2gco(&copy));
    tracevec_rel(&jcopy, tv);
    accepted = trace_arm64_side_certificate_sealed_valid_held(&jcopy, &copy);
    free(tv);
    if (accepted) return 0;
  }
  return 1;
}
#endif

static LJ_NORET void trace_arm64_side_publish_failstop(jit_State *J,
	uint32_t failure, const char *why)
{
  trace_arm64_side_publish_note_failure(J, failure);
  lj_assertJ(0, "%s", why);
  UNUSED(why);
  abort();
}

static int trace_arm64_first_side_publish_enabled(jit_State *J)
{
  const LJTraceArm64SideParentCert *cert;
  TraceNo link;
  TraceLink linktype;
  MSize mcloop, szmcode;
  int link_ok;
  int certified;

  if (J == NULL)
    return 0;
  cert = &J->arm64_side_parent;
  link = trace_link_acq(&J->cur);
  linktype = trace_linktype_acq(&J->cur);
  mcloop = trace_mcloop_acq(&J->cur);
  szmcode = trace_szmcode_acq(&J->cur);
	link_ok = (link == cert->root && linktype == LJ_TRLINK_ROOT &&
	     mcloop == 0) ||
	    (link == cert->child && linktype == LJ_TRLINK_LOOP &&
	     mcloop != 0 && mcloop < szmcode &&
	     (mcloop & (sizeof(MCode)-1u)) == 0 &&
	     J->pc == J->startpc && J->pc == cert->continuation);
  certified = cert->tracev != NULL && cert->body != NULL &&
	cert->mcode != NULL && cert->rootmcode != NULL &&
	cert->continuation != NULL &&
	cert->parent != 0 && cert->root != 0 && cert->child != 0 &&
	cert->child != cert->parent && cert->parent == J->parent &&
	cert->exitno == J->exitno &&
	cert->child == trace_traceno_acq(&J->cur) &&
	trace_root_acq(&J->cur) == cert->root &&
	link_ok &&
	trace_startpc_acq(&J->cur) == cert->continuation &&
	trace_startins_acq(&J->cur) == BCINS_AD(BC_JMP, 0, 0) &&
	trace_arm64_admission_acq(&J->cur) == TRACE_ARM64_INT_SIDE_ADMITTED &&
	la_load8_acq(&J->cur.unused1) == 0 &&
	trace_arm64_side_parent_asm_owner_exact(
	  J, cert->parent, cert->exitno, cert->continuation);
#if defined(LJ_TRACE_TEST_HELPERS) && \
    defined(LJ_ARM64_FIRST_SIDE_PUBLISH_TEST)
  return certified && trace_arm64_first_side_publish_test_active(
	J, J->parent, J->exitno);
#elif !LJ_ARM64_JIT_FIRST_SIDE_RECORDER_FAIL_CLOSED
  return certified;
#else
  UNUSED(certified);
  return 0;
#endif
}

/* Publish a certified first child. All refusal points precede the
** ASM->PUBLISH CAS. The suffix after it has one finite operation per shared
** destination and aborts the process on any impossible generation mismatch. */
static int trace_stop_arm64_first_side(jit_State *J)
{
  global_State *g = J2G(J);
  lua_State *L = J->L;
  GCtrace *T = &J->cur;
  GCtrace *body = J->curfinal;
  LJTraceArm64SideParentCert cert;
  TraceArm64SidePublishPlan plan;
  TraceCompactBodyPlan compact;
  LJMCodeCommitPlan mcode;
  LJGCNewRootPublishPlan gcroot;
  LJVMEVENTPrepareResult prepared;
  LJVMEVENTAbsenceReservation absence;
  LJTraceArm64SideParentResult plan_result;
  GCobj *pending;
  void *raw_expected;
  ptrdiff_t oldtop;
  uint16_t expected16;
  uint8_t expected8;
  MSize oldcount;
  int event_status, checkpoint;
  int compact_initialized = 0;
  int gcroot_armed = 0;
  int absence_armed = 0;
  int smr_held = 0;
  TraceError retry_error = LJ_TRERR_RETRY;
  uint32_t failure = 0;

  memset(&plan, 0, sizeof(plan));
  memset(&compact, 0, sizeof(compact));
  memset(&mcode, 0, sizeof(mcode));
  memset(&gcroot, 0, sizeof(gcroot));
  memset(&prepared, 0, sizeof(prepared));
  memset(&absence, 0, sizeof(absence));

  if (LJ_UNLIKELY(!trace_arm64_first_side_publish_enabled(J) ||
	L == NULL || body == NULL || bc_op(trace_startins_acq(T)) != BC_JMP)) {
    failure = 20;
    goto rollback;
  }

  oldtop = savestack(L, L->top);
  event_status = lj_vmevent_prepare_try(L, LJ_VMEVENT_TRACE, &prepared);
  L->top = restorestack(L, oldtop);
  if (event_status != LJ_VMEVENT_PREPARE_ABSENT || prepared.argbase != 0) {
    failure = 21;
    goto rollback;
  }

  plan_result = trace_arm64_side_publish_plan_prepare(J, T, &plan);
  if (plan_result != LJ_TRACE_ARM64_SIDE_PARENT_OK) {
    retry_error = plan_result == LJ_TRACE_ARM64_SIDE_PARENT_SMR_RETRY ?
	LJ_TRERR_SMRRETRY : LJ_TRERR_RETRY;
    failure = 22;
    goto rollback;
  }
  if (!lj_mcode_commit_prepare(J, trace_mcode_acq(T), &mcode)) {
    failure = 23;
    goto rollback;
  }
  lj_mcode_sync_core(J);
  J->postproc = LJ_POST_NONE;
  if (!trace_compact_body_plan(J, body, &compact)) {
    failure = 24;
    goto rollback;
  }
  cert = J->arm64_side_parent;
#ifdef LUAJIT_USE_GDBJIT
  if (LJ_UNLIKELY(J->gdbjit_pending_abort != NULL))
    trace_arm64_side_publish_failstop(
	J, 40, "stale GDBJIT preparation before ARM64 side publication");
  J->gdbjit_pending_abort = lj_gdbjit_preparetrace(J, body, cert.body);
#if defined(LJ_TRACE_TEST_HELPERS)
  {
    uint32_t test_rollback =
      trace_test_arm64_gdbjit_take_post_prepare_rollback();
    if (test_rollback != TRACE_TEST_ARM64_GDBJIT_ROLLBACK_NONE)
      la_store32_rel(&trace_test_arm64_gdbjit_post_prepare_traceno,
	(uint32_t)trace_traceno_acq(&J->cur));
    if (test_rollback == TRACE_TEST_ARM64_GDBJIT_ROLLBACK_RECORDER) {
      failure = 41;
      goto rollback;
    } else if (test_rollback == TRACE_TEST_ARM64_GDBJIT_ROLLBACK_EXTERNAL) {
      setboolV(J->L->top++, 1);
      lj_err_throw(J->L, LUA_ERRRUN);
    }
  }
#endif
#endif
  trace_compact_body_init(J, &compact);
  compact_initialized = 1;
  if (LJ_UNLIKELY(!trace_compact_body_initialized_valid(J, &compact)))
    trace_arm64_side_publish_failstop(
	J, 25, "ARM64 compact side body initialization lost");
  if (LJ_UNLIKELY(!lj_gc2_smr_read_try(g))) {
    retry_error = LJ_TRERR_SMRRETRY;
    failure = 25;
    goto rollback;
  }
  smr_held = 1;
  if (LJ_UNLIKELY(!trace_arm64_side_certify_held(J, body, &cert))) {
    failure = 25;
    goto rollback;
  }
  lj_gc2_smr_read_leave(g);
  smr_held = 0;
  if (!lj_gc_linkobj_new_sealed_prepare(g, obj2gco(body), &gcroot)) {
    failure = 26;
    goto rollback;
  }
  gcroot_armed = 1;
  if (!lj_vmevent_absence_reserve(
	g, LJ_VMEVENT_TRACE, &prepared, &absence)) {
    failure = 27;
    goto rollback;
  }
  absence_armed = 1;

  if (!lj_gc2_smr_read_try(g)) {
    retry_error = LJ_TRERR_SMRRETRY;
    failure = 28;
    goto rollback;
  }
  smr_held = 1;
  /* Test-only interleaving at the exact boundary where the publisher owns
  ** both the recorder token and an SMR reader, before the irreversible suffix. */
  trace_test_root_entry_pause_at(LJ_TRACE_ROOT_ENTRY_PAUSE_SIDE_PUBLISH);
  {
	int init_ok = trace_arm64_side_publish_initialized_revalidate_held(
	    J, T, &cert, &compact, &plan);
	int enabled = trace_arm64_first_side_publish_enabled(J);
	if (!init_ok || !enabled) {
    failure = 29;
    goto rollback;
  }
  }
  if (!lj_trace_state_publish_try(J)) {
    failure = 30;
    goto rollback;
  }

  /* Irreversible finite suffix. The raw parent exit is the last runnable
  ** publication; every preceding edge remains unreachable from native code. */
  lj_mcode_commit_publish(J, &mcode);
  lj_gc_linkobj_new_sealed_publish(&gcroot);
  gcroot_armed = 0;

  J->cur.traceno = 0;
  J->cur.exittab = NULL;
  J->cur.exitstub = NULL;
  J->curfinal = NULL;

  pending = (GCobj *)LJ_TRACE_PENDING;
  if (LJ_UNLIKELY(!gcref_cas(plan.childslot, &pending,
	obj2gco(plan.childbody))))
    trace_arm64_side_publish_failstop(
	J, 31, "ARM64 first-side slot publication lost");
  checkpoint = lj_gc_pubtrace_checkpoint_nodrain(
	g, plan.childno, plan.childbody);
  if (LJ_UNLIKELY(checkpoint != LJ_GC2_TRACE_PUBLISH_QUEUED &&
	checkpoint != LJ_GC2_TRACE_PUBLISH_VETOED))
    trace_arm64_side_publish_failstop(
	J, 32, "ARM64 first-side GC checkpoint invalid");

  if (plan.child_topslot > plan.parent_topslot) {
    expected8 = (uint8_t)plan.parent_topslot;
    if (LJ_UNLIKELY(!snap_topslot_cas_acqrel(
	  plan.parentsnap, &expected8, plan.child_topslot)))
      trace_arm64_side_publish_failstop(
	  J, 33, "ARM64 first-side snapshot topslot publication lost");
  } else if (LJ_UNLIKELY(
	snap_topslot_acq(plan.parentsnap) != plan.parent_topslot)) {
    trace_arm64_side_publish_failstop(
	J, 34, "ARM64 first-side snapshot topslot generation lost");
  }
  expected16 = plan.parent_old_nchild;
  if (LJ_UNLIKELY(expected16 == UINT16_MAX ||
      !trace_nchild_cas_acqrel(
	plan.root, &expected16, (MSize)plan.parent_old_nchild+1u)))
    trace_arm64_side_publish_failstop(
	J, 35, "ARM64 first-side child count publication lost");
  expected16 = (uint16_t)plan.parent_old_head;
  if (LJ_UNLIKELY(!trace_nextside_cas_acqrel(
	plan.root, &expected16, plan.childno)))
    trace_arm64_side_publish_failstop(
	J, 36, "ARM64 first-side topology publication lost");
  oldcount = snap_count_xchg_acqrel(plan.parentsnap, SNAPCOUNT_DONE);
  if (LJ_UNLIKELY(oldcount == SNAPCOUNT_DONE))
    trace_arm64_side_publish_failstop(
	J, 37, "ARM64 first-side snapshot was already terminal");
  raw_expected = plan.parent_fallback_encoding;
  if (LJ_UNLIKELY(!trace_exittarget_arm64_raw_cas_acqrel(
	plan.parent_exitslot, &raw_expected, plan.child_target_encoding)))
    trace_arm64_side_publish_failstop(
	J, 38, "ARM64 first-side runnable edge publication lost");

  lj_vmevent_absence_release(&absence);
  absence_armed = 0;
  lj_trace_arm64_side_parent_clear(J);
  lj_gc2_smr_read_leave(g);
  smr_held = 0;
#ifdef LUAJIT_USE_GDBJIT
  /* The semantic edge is live before the debugger callback can observe this
  ** child. Drop the side reader first; the recorder token still retains and
  ** serializes the body. A descriptor miss is optional metadata loss, with
  ** terminal release owning the deferred free after token handoff. */
  if (J->gdbjit_pending_abort != NULL &&
      lj_gdbjit_committrace(body, J->gdbjit_pending_abort))
    J->gdbjit_pending_abort = NULL;
#endif
  trace_arm64_first_side_publish_test_complete(J, plan.childno);
#if LJ_TARGET_ARM64
  memset(&J->arm64_child_return, 0, sizeof(J->arm64_child_return));
#endif
  /* Match generic trace_stop() bookkeeping. A TRACE callback was proved
  ** absent and reserved before publication; PERFTOOLS remains compile-time
  ** excluded from this canary. */
  if (++J->gc_pressure_traces >= TRACE_GC_PRESSURE_BATCH) {
    J->gc_pressure_traces = 0;
    return J->freetrace > TRACE_GC_PRESSURE_BATCH;
  }
  return 0;

rollback:
  trace_arm64_side_publish_note_failure(J, failure ? failure : 39);
  if (absence_armed)
    lj_vmevent_absence_release(&absence);
  if (smr_held)
    lj_gc2_smr_read_leave(g);
  if (gcroot_armed)
    lj_gc_linkobj_new_sealed_abort(&gcroot);
  if (compact_initialized)
    trace_compact_body_reset(&compact);
  lj_trace_err(J, retry_error);
}

#if defined(LJ_TRACE_TEST_HELPERS) && defined(LJ_ARM64_SIDE_ASM_TEST)
static int trace_compact_side_cert_equal(
	const LJTraceArm64SideParentCert *a,
	const LJTraceArm64SideParentCert *b)
{
  return a->tracev == b->tracev && a->body == b->body &&
	a->mcode == b->mcode && a->continuation == b->continuation &&
	a->continuationins == b->continuationins && a->parent == b->parent &&
	a->root == b->root && a->exitno == b->exitno &&
	a->child == b->child;
}

static int trace_compact_side_owner_unchanged(jit_State *J,
	const GCtrace *source_header, GCtrace *body,
	const LJTraceArm64SideParentCert *cert, GCRef *childslot,
	GCobj *childslot_value, TraceState state, uint32_t readers)
{
  return J->curfinal == body &&
	memcmp(&J->cur, source_header, sizeof(*source_header)) == 0 &&
	trace_compact_side_cert_equal(&J->arm64_side_parent, cert) &&
	childslot != NULL && gcref_acq(*childslot) == childslot_value &&
	lj_trace_state_load(J) == state &&
	gc2_smr_readers_acq(J2G(J)) == readers;
}

#define TRACE_TEST_COMPACT_IR_MAX 4096u
int lj_trace_test_arm64_side_compact_roundtrip(jit_State *J, GCtrace *T,
	uint32_t *geometry_reject, uint32_t *init_ok, uint32_t *reset_ok,
	uint32_t *pauth_ok)
{
  TraceCompactBodyPlan plan, reset_plan, rejected_plan;
  LJTraceArm64SideParentCert cert;
  GCtrace source_header, negative_header;
  GCtrace *body;
  GCRef *childslot;
  GCobj *childslot_value;
  TraceState state;
  uint8_t saved_ir[TRACE_TEST_COMPACT_IR_MAX];
  MSize irbytes, saved_nsnapmap;
  uint32_t readers;
  int initialized = 0;
  int reset = 0;
#if LJ_ABI_PAUTH
  int pauth = 0;
#endif

  if (geometry_reject != NULL) *geometry_reject = 0;
  if (init_ok != NULL) *init_ok = 0;
  if (reset_ok != NULL) *reset_ok = 0;
  if (pauth_ok != NULL) *pauth_ok = 0;
  if (J == NULL || T == NULL || T != &J->cur ||
      geometry_reject == NULL || init_ok == NULL || reset_ok == NULL ||
      pauth_ok == NULL || J->curfinal == NULL)
    return 0;
  body = J->curfinal;
  cert = J->arm64_side_parent;
  if (cert.tracev == NULL || cert.child == 0 ||
      (MSize)cert.child >= cert.tracev->sizetrace)
    return 0;
  childslot = &cert.tracev->slot[cert.child];
  childslot_value = gcref_acq(*childslot);
  if (childslot_value != (GCobj *)LJ_TRACE_PENDING)
    return 0;
  memcpy(&source_header, &J->cur, sizeof(source_header));
  state = lj_trace_state_load(J);
  readers = gc2_smr_readers_acq(J2G(J));

  /* A count mismatch must be rejected before the validator's first write. */
  saved_nsnapmap = trace_nsnapmap_acq(body);
  if (saved_nsnapmap == UINT32_MAX)
    return 0;
  body->nsnapmap = saved_nsnapmap+1u;
  memcpy(&negative_header, body, sizeof(negative_header));
  if (!trace_compact_body_plan(J, body, &rejected_plan) &&
      memcmp(body, &negative_header, sizeof(negative_header)) == 0 &&
      trace_compact_side_owner_unchanged(J, &source_header, body, &cert,
	childslot, childslot_value, state, readers))
    *geometry_reject = 1;
  body->nsnapmap = saved_nsnapmap;
  if (*geometry_reject == 0 ||
      !trace_compact_body_plan(J, body, &plan))
    return 0;

  irbytes = (MSize)(plan.nins-plan.nk) * sizeof(IRIns);
  if (irbytes > TRACE_TEST_COMPACT_IR_MAX)
    return 0;
  memcpy(saved_ir, &plan.ir[plan.nk], irbytes);
  trace_compact_body_init(J, &plan);
  initialized = trace_compact_body_initialized_valid(J, &plan) &&
	memcmp(saved_ir, &plan.ir[plan.nk], irbytes) == 0 &&
	trace_compact_side_owner_unchanged(J, &source_header, body, &cert,
	  childslot, childslot_value, state, readers);
#if LJ_ABI_PAUTH
  {
    ASMFunction expected = lj_ptr_sign(
	  ptrauth_nop_cast(ASMFunction, trace_mcode_acq(body)), body);
    ASMFunction actual = trace_mcauth_acq(body);
    pauth = trace_arm64_first_side_function_bits(actual) ==
	trace_arm64_first_side_function_bits(expected) &&
	ptrauth_nop_cast(MCode *, lj_ptr_strip(actual)) ==
	  trace_mcode_acq(body);
    initialized = initialized && pauth;
  }
#endif
  trace_compact_body_reset(&plan);
  if (trace_compact_body_plan(J, body, &reset_plan)) {
    reset = reset_plan.body == plan.body && reset_plan.source == plan.source &&
	reset_plan.ir == plan.ir && reset_plan.nins == plan.nins &&
	reset_plan.nk == plan.nk && reset_plan.nsnap == plan.nsnap &&
	reset_plan.nsnapmap == plan.nsnapmap && reset_plan.size == plan.size &&
	memcmp(saved_ir, &plan.ir[plan.nk], irbytes) == 0 &&
	trace_compact_side_owner_unchanged(J, &source_header, body, &cert,
	  childslot, childslot_value, state, readers) &&
	trace_arm64_side_publish_body_alloc_valid(J, T, body);
  }
  if (LJ_UNLIKELY(!reset)) {
    lj_assertJ(0, "test compact-body rollback did not restore constructor");
    abort();
  }
  *init_ok = (uint32_t)initialized;
  *reset_ok = (uint32_t)reset;
#if LJ_ABI_PAUTH
  *pauth_ok = (uint32_t)pauth;
#endif
  return *geometry_reject != 0 && initialized && reset &&
	*pauth_ok == (uint32_t)LJ_ABI_PAUTH;
}
#endif
#endif  /* LJ_TARGET_ARM64 */

/* Allocate space for copy of T. */
GCtrace * LJ_FASTCALL lj_trace_alloc(lua_State *L, GCtrace *T)
{
#if LJ_TARGET_ARM64
  jit_State *J = L2J(L);
  uint64_t generation;
  MSize nentrybc = 0;
  GCproto *entrypt = NULL;
  if (bc_op(trace_startins_acq(T)) == BC_FUNCF) {
    entrypt = trace_startpt_acq(T);
    if (!entrypt || entrypt->sizebc < 2u ||
        entrypt->sizebc-1u > UINT8_MAX)
      lj_trace_err(J, LJ_TRERR_NYIIR);
    nentrybc = entrypt->sizebc-1u;
  }
  if (J->arm64_trace_generation == UINT64_MAX)
    lj_trace_err(J, LJ_TRERR_TRACEOV);
  generation = ++J->arm64_trace_generation;
#endif
  size_t sztr = ((sizeof(GCtrace)+7)&~7);
  size_t szins = (T->nins-T->nk)*sizeof(IRIns);
  size_t sz = sztr + szins +
	      T->nsnap*sizeof(SnapShot) +
	      T->nsnapmap*sizeof(SnapEntry);
  GCtrace *T2;
#if LJ_TARGET_ARM64
  sz += nentrybc * sizeof(BCIns);
#endif
  T2 = (GCtrace *)lj_mem_newgco_raw(
    L, (MSize)sz, LJ_AF_TRAVERSABLE|LJ_AF_ROOT_CONSTRUCT);
  char *p = (char *)T2 + sztr;
  trace_compact_scratch_init(T2, (IRIns *)p-T->nk, T->nins, T->nk,
	T->nsnap, T->nsnapmap);
#if LJ_TARGET_ARM64
  la_store64_rel(&T2->arm64_generation, generation);
  la_store32_rel(&T2->arm64_nentrybc, nentrybc);
  if (nentrybc) {
    BCIns *entrybc = (BCIns *)((char *)T2+sz-nentrybc*sizeof(BCIns));
    MSize i;
    for (i = 0; i < nentrybc; i++)
      entrybc[i] = (BCIns)la_load32_acq(
        (const uint32_t *)&proto_bc(entrypt)[i+1u]);
  }
#endif
  memcpy(p, T->ir + T->nk, szins);
  return T2;
}

static void trace_exittab_free(global_State *g, GCtrace *T, SnapNo nsnap)
{
  MCode **exittab = trace_exittab_acq(T);
  MSize nexits = (MSize)nsnap;
#if LJ_TARGET_ARM64 && LJ_ARM64_JIT_EXIT_TARGET_SLOTS
  if (trace_root_acq(T) != 0)
    nexits++;
#endif
  if (exittab) {
    int ismcode = trace_exittab_ismcode(T);
    trace_exittab_rel(T, NULL);
    trace_exitstub_rel(T, NULL);
    if (!ismcode) {
      lj_mem_freevec(g, exittab, nexits, MCode *);
      lj_trace_test_note_exittab_free(nexits);
    }
  } else {
    trace_exitstub_rel(T, NULL);
  }
  trace_exittab_mcode_clear(T);
}

static void trace_exittarget_reset_one(jit_State *J, GCtrace *T,
				       ExitNo exitno)
{
#if LJ_TARGET_ARM64 && LJ_ARM64_JIT_EXIT_TARGET_SLOTS
  MCode *exitstub = trace_exitstub_acq(T);
  lj_assertJ(exitstub != NULL, "missing ARM64 exit gate");
  trace_exittarget_arm64_rel(J2G(J), T, exitno,
			     exitstub_trace_fallback_addr_(exitstub));
#elif LJ_TARGET_ARM64
  trace_exittarget_rel(T, exitno, exitstub_trace_addr(T, exitno));
#else
  trace_exittarget_rel(T, exitno, exitstub_addr(J, exitno));
#endif
}

static void trace_exittab_reset(jit_State *J, GCtrace *T)
{
#if LJ_64 && defined(EXITSTUBS_PER_GROUP)
  ExitNo i;
  if (trace_exittab_acq(T) == NULL)
    return;
  for (i = 0; i < trace_nsnap_acq(T); i++)
    trace_exittarget_rel(T, i, exitstub_addr(J, i));
#elif LJ_TARGET_ARM64
  ExitNo i;
  if (trace_exittab_acq(T) == NULL)
    return;
  for (i = 0; i < trace_exittab_nslots_acq(T); i++)
    trace_exittarget_reset_one(J, T, i);
#else
  UNUSED(J); UNUSED(T);
#endif
}

static void trace_exittab_resetroot(jit_State *J, TraceNo rootno, int retained)
{
  global_State *g = J2G(J);
  TraceNo i;
  MSize sizetrace = trace_sizetrace_acq(J);
  if (!retained) lj_gc2_smr_read_enter(g);
  for (i = 1; i < sizetrace; i++) {
    GCtrace *T = traceref_safe(J, i);
    if (T && (trace_traceno_acq(T) == rootno || trace_root_acq(T) == rootno))
      trace_exittab_reset(J, T);
  }
  if (!retained) lj_gc2_smr_read_leave(g);
}

/* Save current trace by copying and compacting it. */
static void trace_save(jit_State *J, GCtrace *T)
{
  TraceCompactBodyPlan plan;
  global_State *g = J2G(J);
  if (LJ_UNLIKELY(!trace_compact_body_plan(J, T, &plan))) {
    lj_assertJ(0, "invalid compact trace body at publication");
    abort();
  }
  trace_compact_body_init(J, &plan);
#if LJ_TARGET_ARM64
  if (LJ_UNLIKELY(!trace_arm64_root_certify(J, T))) {
    lj_assertJ(0, "invalid immutable ARM64 root certificate");
    abort();
  }
#endif
  J->cur.traceno = 0;
  J->cur.exittab = NULL;
  J->cur.exitstub = NULL;
  J->curfinal = NULL;
  lj_gc_linkobj_new(g, obj2gco(T));  /* Publish root after body init. */
  traceslot_publish(J, T->traceno, T);
  lj_gc_pubtrace(g, T->traceno);
}

int LJ_FASTCALL lj_trace_free_gc(global_State *g, GCtrace *T)
{
  jit_State *J = G2J(g);
  TraceNo traceno = trace_traceno_acq(T);
  int sfixed = (g->gc.currentwhite & LJ_GC_SFIXED) != 0;
  int needs_publish;
  int needs_slot;
  int debug_done = 1;
  int token = 0;
  int smr = 0;
  int arm64_edge = TRACE_ARM64_FIRST_SIDE_RETIRE_OTHER;
  lj_assertG(traceno != 0 || trace_startptgco_acq(T) != NULL ||
	     la_load64_acq(&T->retire_epoch) != 0,
	     "unpublished trace body retired");
  UNUSED(traceno);
  needs_publish = !sfixed && !trace_retired_link_listed_acq(T);
  needs_slot = trace_traceno_acq(T) != 0;
  /* First retirement must run outside the exclusive SMR writer so its full
  ** proto/KGC/snapshot-PC preservation can acquire ordinary body leases. A
  ** quarantine pass may finish an already-listed trace, but cannot manufacture
  ** that initial semantic publication while its own reader gate is closed. */
  if (needs_publish &&
      lj_gc2_mem_registered_known_reclaim_held(g, T)) {
    /* A small/huge body reaches the sweep reclaimer only after root pruning
    ** transferred its exact membership ticket. Trace pruning calls
    ** lj_trace_retire_gc_claim() before that transfer, and that function lists
    ** the body before returning success. A LIVE trace found from the retired
    ** root is already listed by definition. Thus first retirement here is an
    ** ownership invariant violation, not retryable work: returning would leave
    ** an off-spine body with no outside-writer publication point forever. */
    lj_assertG(0, "unlisted trace reached exclusive sweep reclaim");
    abort();
  }
  /* GC workers never wait for an active recorder. Claim/list publication and
  ** slot teardown are one token-serialized transaction; a loser requests an
  ** asynchronous recorder abort and leaves the root/quarantine body unchanged
  ** for the next bounded sweep pass.
  */
  if (needs_publish || needs_slot) {
    if (!lj_jit_token_held(J)) {
      if (sfixed) {
	token = lj_jit_token_acquire_wait(J);
      } else if (!lj_jit_token_try(J)) {
	lj_trace_state_abort(J);
	return 0;
      } else {
	token = 1;
      }
    }
    /* The optimistic needs snapshot can race a peer token owner which retires
    ** and disconnects this exact body before we acquire the token. Recompute
    ** both one-way predicates under ownership before choosing the first-
    ** publication path. */
    needs_publish = !sfixed && !trace_retired_link_listed_acq(T);
    needs_slot = trace_traceno_acq(T) != 0;
    if (!sfixed) {
      /* Keep first publication and semantic teardown in this token
      ** transaction so no assembler can install a new direct edge. The
      ** admitted ARM64 child additionally removes its exact authenticated
      ** parent edge before publishing retirement. */
      if (needs_publish && trace_arm64_first_side_retire_candidate(T)) {
	if (!lj_gc2_smr_read_try(g)) {
	  if (token)
	    lj_jit_token_release(J);
	  return 0;
	}
	smr = 1;
	arm64_edge = trace_arm64_first_side_retire_edge(J, T, 0);
	if (arm64_edge == TRACE_ARM64_FIRST_SIDE_RETIRE_RETRY) {
	  lj_gc2_smr_read_leave(g);
	  if (token)
	    lj_jit_token_release(J);
	  return 0;
	}
      }
      if (needs_publish)
	trace_retire_at_epoch(g, T, lj_gc2_retire_epoch(g));
      else
	lj_assertG(la_load64_acq(&T->retire_epoch) != 0,
		   "listed trace without retirement epoch");
      trace_retire_disconnect(J, T, 0);
      if (smr) {
	lj_gc2_smr_read_leave(g);
	smr = 0;
      }
    }
    if (needs_slot)
      debug_done = trace_finish_slot_retire(J, T);
  }

  if (sfixed) {
    if (!debug_done)
      lj_gdbjit_deltrace_close(g, T);
    if (la_load64_acq(&T->retire_epoch) != 0) {
      /* A listed body is owned by lj_trace_freeretired(). Keep the intrusive
      ** link valid until that single close-time drain reaches it.
      */
      if ((!trace_retired_link_listed_acq(T) ||
	   trace_traceno_acq(T) != 0 || trace_nextroot_acq(T) != 0) &&
	  !lj_jit_token_held(J))
	token = lj_jit_token_acquire_wait(J);
      if (!trace_retired_link_listed_acq(T))
	trace_retired_push_preserved(J, T);
      if (trace_traceno_acq(T) != 0 || trace_nextroot_acq(T) != 0)
	trace_retired_slot_release(J, T);
      if (token)
	lj_jit_token_release(J);
      return 1;
    }
    if ((trace_traceno_acq(T) != 0 || trace_nextroot_acq(T) != 0) &&
	!lj_jit_token_held(J))
      token = lj_jit_token_acquire_wait(J);
    if (trace_traceno_acq(T) != 0 || trace_nextroot_acq(T) != 0)
      trace_retired_slot_release(J, T);
    trace_free_immediate(g, T);
    if (token)
      lj_jit_token_release(J);
    return 1;
  }
  if (token)
    lj_jit_token_release(J);
  return 1;
}

void LJ_FASTCALL lj_trace_free(global_State *g, GCtrace *T)
{
  (void)lj_trace_free_gc(g, T);
}

/* Keep the hint sticky. A second enabler must be able to finish this
** scan if the first stopped after clearing NOJIT. Only replace the exact
** disabled instruction we inspected. A newly published JFORL carries a
** trace number where FORL would expect a branch displacement. */
static void trace_reenableproto(GCproto *pt)
{
  uint32_t control = la_and32_acqrel(&pt->jit_control, ~PROTO_NOJIT);
  if (control & PROTO_ILOOP) {
    BCIns *bc = proto_bc(pt);
    BCPos i, sizebc = pt->sizebc;
    BCIns ins = bc_load_acq(bc);
    if (bc_op(ins) == BC_IFUNCF)
      (void)bc_publish_op_cas(bc, &ins, BC_FUNCF);
    for (i = 1; i < sizebc; i++) {
      BCOp op;
      ins = bc_load_acq(&bc[i]);
      op = bc_op(ins);
      if (op == BC_IFORL || op == BC_IITERL || op == BC_ILOOP)
	(void)bc_publish_op_cas(&bc[i], &ins,
			       (BCOp)((int)op + (int)BC_LOOP - (int)BC_ILOOP));
    }
  }
}

/* Unpatch the bytecode modified by a root trace. */
static void trace_unpatch(jit_State *J, GCtrace *T)
{
  BCIns startins = trace_startins_acq(T);
  BCOp op = bc_op(startins);
  BCIns *pc = (BCIns *)trace_startpc_acq(T);
  TraceNo traceno = trace_traceno_acq(T);
  BCIns cur;
  if (op == BC_JMP)
    return;  /* No need to unpatch branches in parent traces (yet). */
  cur = (BCIns)la_load32_acq((uint32_t *)pc);
  switch (bc_op(cur)) {
  case BC_JFORL:
    if (bc_d(cur) != traceno)
      break;
    lj_assertJ(traceref_safe(J, bc_d(cur)) == T,
	       "JFORL references other trace");
    {
      BCIns *foripc = pc + bc_j(startins);
      lj_assertJ(bc_op(*foripc) == BC_JFORI || bc_op(*foripc) == BC_FORI,
		 "FORL does not point to JFORI");
      /* Restore the branch target before exposing the original FORL. */
      bc_publish_op(foripc, BC_FORI);
      (void)bc_publish_cas(pc, (uint32_t *)&cur, startins);
    }
    break;
  case BC_JITERL:
  case BC_JLOOP:
    if (bc_d(cur) != traceno)
      break;
    lj_assertJ(op == BC_ITERL || op == BC_ITERN || op == BC_LOOP ||
	       bc_isret(op), "bad original bytecode %d", op);
    (void)bc_publish_cas(pc, (uint32_t *)&cur, startins);
    break;
  case BC_JFUNCF:
    if (bc_d(cur) != traceno)
      break;
    lj_assertJ(op == BC_FUNCF, "bad original bytecode %d", op);
    (void)bc_publish_cas(pc, (uint32_t *)&cur, startins);
    break;
  default:  /* Already unpatched. */
    break;
  }
}

typedef enum {
  TRACE_ROOT_UNLINK, TRACE_ROOT_GATE, TRACE_ROOT_UNLINK_HELD
} TraceRootFlush;

/* Flush a root trace. Returns 1 iff trace-exit publication changed. */
static uint32_t trace_flushroot(jit_State *J, GCtrace *T, TraceRootFlush mode)
{
  GCproto *pt = trace_startpt_acq(T);
  TraceNo traceno = trace_traceno_acq(T);
  TraceNo head;
  TraceNo nextroot = trace_nextroot_acq(T);
  uint32_t retargeted = 1;
  lj_assertJ(trace_root_acq(T) == 0, "not a root trace");
  lj_assertJ(pt != NULL, "trace has no prototype");
  if (LJ_UNLIKELY(pt == NULL))
    return 0;
  if (mode == TRACE_ROOT_GATE) {
    uint32_t marked = trace_scope_mark_pending(T);
    /* A scoped root flush keeps the trace body and trace slot alive until the
    ** safepoint boundary, but no new interpreter dispatch should enter the
    ** pending body. The caller holds the JIT token until the boundary, so
    ** restoring the original bytecode here cannot race a replacement recorder;
    ** peers that already fetched JLOOP still take the pending-trace fallback.
    */
    if (marked)
      trace_unpatch(J, T);
    return marked;
  }
  head = proto_trace_acq(pt);
  trace_exittab_resetroot(J, traceno, mode == TRACE_ROOT_UNLINK_HELD);
  /* Unlink root trace from chain anchored in prototype. */
  if (head == traceno) {  /* Trace is first in chain. Easy. */
    proto_trace_rel(pt, nextroot);
unpatch:
    /* Unpatch modified bytecode only if the trace has not been flushed. */
    trace_unpatch(J, T);
    return 1;
  } else if (head) {  /* Otherwise search in chain of root traces. */
    GCtrace *T2 = traceref_safe(J, head);
    if (T2) {
      TraceNo next;
      for (next = trace_nextroot_acq(T2); next;
	   next = T2 ? trace_nextroot_acq(T2) : 0) {
	if (next == traceno) {
	  trace_nextroot_rel(T2, nextroot);  /* Unlink from chain. */
	  goto unpatch;
	}
	T2 = traceref_safe(J, next);
      }
    }
  }
  /* Another scoped flush may have unlinked this root first. The guarded
  ** unpatch above is idempotent and only rewrites bytecode still naming T.
  */
  trace_unpatch(J, T);
  return retargeted;
}

static int trace_scope_flushing(jit_State *J, TraceNo traceno)
{
  int flushing = 0;
  if (traceno > 0 && traceno < trace_sizetrace_acq(J)) {
    GCtrace *T;
    T = traceref_safe(J, traceno);
    flushing = T && trace_traceno_acq(T) == traceno &&
	       trace_scope_pending_acq(T);
  }
  return flushing;
}

#if LJ_TARGET_ARM64 && LJ_ARM64_JIT_EXIT_TARGET_SLOTS
typedef struct TraceArm64FirstSideRetirePlan {
  GCtrace *parent;
  GCtrace *edgeparent;
  SnapShot *parentsnap;
  MCode **parent_exitslot;
  void *child_encoding;
  void *fallback_encoding;
  void *raw_target;
  uintptr_t child_encoding_bits;
  uintptr_t fallback_encoding_bits;
  uintptr_t raw_target_bits;
  TraceNo childno;
  TraceNo parentno;
  TraceNo edgeparentno;
  TraceNo parent_old_head;
  TraceNo predecessor;
  TraceNo successor;
  ExitNo exitno;
  uint16_t parent_old_nchild;
} TraceArm64FirstSideRetirePlan;

static LJ_NORET void trace_arm64_first_side_retire_failstop(
    jit_State *J, const char *why)
{
  lj_assertJ(0, "%s", why);
  UNUSED(J); UNUSED(why);
  abort();
}

static int trace_arm64_first_side_retire_candidate(const GCtrace *T)
{
  return T != NULL &&
    (trace_arm64_admission_acq(T) & TRACE_ARM64_INT_SIDE_ADMITTED) != 0;
}

/* A parent's exit may be switched to fallback after it is marked pending,
** while a descendant still has to be detached. Authenticate the child's
** sealed certificate and exact parent generation; pending permits only the
** still-published child target or its exact fallback, never an unknown edge. */
static int trace_arm64_side_parent_edge_valid_held(jit_State *J,
    GCtrace *child, TraceNo parentno, int allow_pending)
{
  TraceVec *tv;
  GCtrace *parent;
  const LJArm64SideCertificate *cert;
  MCode *fallback;
  MCode **exittab;
  void *target;
  uintptr_t target_bits, child_bits, fallback_bits;
  ExitNo exitno;
  int pending;
  if (J == NULL || child == NULL || parentno == 0 ||
      !trace_arm64_side_certificate_sealed_valid_held(J, child))
    return 0;
  cert = &child->arm64_side_cert;
  if (cert->parentno != parentno || cert->parent == NULL ||
      (tv = tracevec_acq(J)) == NULL ||
      (MSize)parentno >= tv->sizetrace ||
      (parent = traceref_fromgco_safe(gcref_acq(tv->slot[parentno]))) !=
        cert->parent || trace_traceno_acq(parent) != parentno ||
      (!trace_runnable_acq(parent, parentno) &&
       !(allow_pending && trace_scope_pending_acq(parent))))
    return 0;
  exitno = cert->exitno;
  if ((MSize)exitno >= trace_nsnap_acq(parent) ||
      (MSize)exitno >= trace_exittab_nslots_acq(parent) ||
      trace_nsnap_acq(parent) == 0 ||
      (trace_root_acq(parent) == 0 ?
       trace_exittab_nslots_acq(parent) != trace_nsnap_acq(parent) :
       (trace_nsnap_acq(parent) == ~(MSize)0 ||
        trace_exittab_nslots_acq(parent) != trace_nsnap_acq(parent)+1u)) ||
      (exittab = trace_exittab_acq(parent)) == NULL ||
      trace_exitstub_acq(parent) == NULL ||
      (uintptr_t)(void *)trace_exitstub_acq(parent) <
        (uintptr_t)ARM64_EXIT_FALLBACK_WORDS*sizeof(MCode))
    return 0;
  fallback = exitstub_trace_fallback_addr_(trace_exitstub_acq(parent));
  target = la_loadptr_acq((void *const *)&exittab[exitno]);
  target_bits = trace_arm64_first_side_pointer_bits(target);
  child_bits = trace_arm64_first_side_pointer_bits(
    trace_exittarget_arm64_encode(J2G(J), trace_mcode_acq(child)));
  fallback_bits = trace_arm64_first_side_pointer_bits(
    trace_exittarget_arm64_encode(J2G(J), fallback));
  if (child_bits == fallback_bits)
    return 0;
  if (target_bits == child_bits)
    return 1;
  pending = trace_scope_pending_acq(child) ||
	trace_scope_pending_acq(parent) ||
	la_load64_acq(&child->retire_epoch) != 0 ||
	la_load64_acq(&parent->retire_epoch) != 0;
  return allow_pending && pending && target_bits == fallback_bits;
}

/* Reconstruct the exact published first-child generation without changing it.
** The caller owns the recorder token and an SMR reader. `retired` selects the
** two durable endpoints on either side of retire-list publication. Scoped
** mark-phase edge detachment can allow a pending target's descendants to
** remain listed; body retirement never can. */
static int trace_arm64_first_side_retire_plan(jit_State *J, GCtrace *T,
    int retired, int allow_pending_descendants,
    TraceArm64FirstSideRetirePlan *plan)
{
  global_State *g;
  TraceVec *tv;
  GCtrace *parent;
  GCtrace *edgeparent;
  GCtrace *side;
  GCobj *startpt;
  GCproto *pt;
  IRIns *ir;
  IRIns base;
  SnapShot *snap;
  SnapEntry *snapmap;
  MCode *mcode;
  MCode *exitstub;
  MCode *fallback;
  MCode **exittab;
  TraceNo childno;
  TraceNo parentno;
  TraceNo edgeparentno;
  TraceNo side_no, prev_no = 0;
  ExitNo exitno;
  TraceArm64SideGraphIndex sidegraph;
  MSize mapofs;
  MSize nent;
  MSize nsnapmap;
  MSize parent_nsnap;
  MSize parent_nexits;
  MSize parent_nchild, side_i;
  uint8_t childflags;
  uint8_t parentflags;
  uint32_t parent_admission;
  int target_found = 0;
  int use_sidegraph = 0;

  memset(plan, 0, sizeof(*plan));
  if (J == NULL || T == NULL || !lj_jit_token_held(J))
    return 0;
  g = J2G(J);
  childflags = la_load8_acq(&T->unused1);
  if ((childflags & (uint8_t)~TRACE_SCOPE_FLUSH_PENDING) != 0 ||
      trace_arm64_admission_acq(T) != TRACE_ARM64_INT_SIDE_ADMITTED)
    return 0;
  childno = trace_traceno_acq(T);
  parentno = trace_root_acq(T);
  ir = trace_ir_acq(T);
  if (childno == 0 || parentno == 0 || childno == parentno || ir == NULL ||
      trace_nins_acq(T) <= REF_BASE)
    return 0;
  base = ir_load_acq(&ir[REF_BASE]);
  edgeparentno = (TraceNo)base.op1;
  exitno = (ExitNo)base.op2;
  if (base.o != IR_BASE || base.t.irt != IRT_PGC ||
      edgeparentno == 0 || edgeparentno == childno ||
      !((trace_link_acq(T) == parentno &&
	 trace_linktype_acq(T) == LJ_TRLINK_ROOT &&
	 trace_mcloop_acq(T) == 0) ||
	(trace_link_acq(T) == childno &&
	 trace_linktype_acq(T) == LJ_TRLINK_LOOP &&
	 trace_mcloop_acq(T) != 0 &&
	 trace_mcloop_acq(T) < trace_szmcode_acq(T) &&
	 (trace_mcloop_acq(T) & (sizeof(MCode)-1u)) == 0)) ||
      trace_nextroot_acq(T) != 0 ||
      trace_nchild_acq(T) != 0 || T->sinktags != 0 ||
      bc_op(trace_startins_acq(T)) != BC_JMP ||
      trace_spadjust_acq(T) != 0 ||
      (mcode = trace_mcode_acq(T)) == NULL)
    return 0;
  /* This plan is also rebuilt after the parent edge has been detached. At
  ** that stage immutable owner/generation proof remains mandatory, while the
  ** exact raw target is checked below against child or fallback for the
  ** requested retirement phase. */
  if (!trace_arm64_side_certificate_sealed_valid_held(J, T))
    return 0;
  if (retired) {
    if (la_load64_acq(&T->retire_epoch) == 0 ||
	!trace_retired_link_listed_acq(T) ||
	!trace_native_pin_closed_acq(T))
      return 0;
  } else if (la_load64_acq(&T->retire_epoch) != 0 ||
	     trace_retired_link_acq(T) != TRACE_RETIRED_LINK_UNLINKED ||
	     trace_native_pin_closed_acq(T)) {
    return 0;
  }
#if LJ_ABI_PAUTH
  {
    ASMFunction actual = trace_mcauth_acq(T);
    ASMFunction expected = lj_ptr_sign(
	ptrauth_nop_cast(ASMFunction, mcode), T);
    if (trace_arm64_first_side_function_bits(actual) !=
	trace_arm64_first_side_function_bits(expected) ||
	ptrauth_nop_cast(MCode *, lj_ptr_strip(actual)) != mcode)
      return 0;
  }
#endif

  tv = tracevec_acq(J);
  if (tv == NULL || (MSize)childno >= tv->sizetrace ||
      (MSize)parentno >= tv->sizetrace ||
      gcref_acq(tv->slot[childno]) != obj2gco(T))
    return 0;
  parent = traceref_fromgco_safe(gcref_acq(tv->slot[parentno]));
  edgeparent = (MSize)edgeparentno < tv->sizetrace ?
    traceref_fromgco_safe(gcref_acq(tv->slot[edgeparentno])) : NULL;
  if (parent == NULL || edgeparent == NULL ||
      trace_root_acq(edgeparent) != (edgeparentno == parentno ? 0 : parentno) ||
      (edgeparentno != parentno &&
	(!trace_arm64_side_certificate_sealed_valid_held(J, edgeparent) ||
	 !trace_arm64_side_parent_edge_valid_held(
	   J, edgeparent, edgeparent->arm64_side_cert.parentno, 1) ||
	 edgeparent->arm64_side_cert.rootno != parentno)))
    return 0;
  parent_nsnap = trace_nsnap_acq(parent);
  parent_nexits = trace_exittab_nslots_acq(parent);
  if (trace_traceno_acq(parent) != parentno ||
      trace_root_acq(parent) != 0 || trace_link_acq(parent) != parentno ||
      trace_linktype_acq(parent) != LJ_TRLINK_LOOP ||
      (parent_nchild = trace_nchild_acq(parent)) == 0 ||
      parent_nchild > tv->sizetrace ||
      (side_no = trace_nextside_acq(parent)) == 0 ||
      la_load64_acq(&parent->retire_epoch) != 0 ||
      trace_spadjust_acq(parent) != 0 || parent_nsnap == 0 ||
      parent_nexits != parent_nsnap)
    return 0;
  if (parent_nchild <= TRACE_ARM64_SIDE_GRAPH_MAX) {
	if (!trace_arm64_side_graph_capture(
	      J, parent, parentno, side_no, parent_nchild, &sidegraph))
	  return 0;
	for (side_i = 0; side_i < sidegraph.count; side_i++) {
	  if (!trace_arm64_side_graph_path_valid(
		J, &sidegraph, sidegraph.member[side_i], NULL, NULL))
	    return 0;
	}
	if (!trace_arm64_side_graph_revalidate(J, &sidegraph))
	  return 0;
	use_sidegraph = 1;
  } else if (!trace_arm64_side_graph_large_valid(
      J, parent, parentno, side_no, parent_nchild, NULL)) {
    return 0;
  }
  /* The complete graph proof places every non-root parent after its child,
  ** including edgeparent. The token keeps that validated list stable. */
  if (edgeparentno != parentno && use_sidegraph &&
      trace_arm64_side_graph_find(&sidegraph, edgeparentno) < 0)
    return 0;
  parentflags = la_load8_acq(&parent->unused1);
  parent_admission = trace_arm64_admission_acq(parent);
  if ((parentflags & (uint8_t)~TRACE_SCOPE_FLUSH_PENDING) != 0 ||
      (bc_op(trace_startins_acq(parent)) == BC_FORL ?
       (parent_admission != TRACE_ARM64_INT_FORL_ADMITTED &&
        parent_admission != (TRACE_ARM64_NUM_FORL_ADMITTED|
			     TRACE_ARM64_NUM_FORL_ASCENDING) &&
        parent_admission != (TRACE_ARM64_NUM_FORL_ADMITTED|
			     TRACE_ARM64_NUM_FORL_DESCENDING)) :
       parent_admission != TRACE_ARM64_INT_LOOP_ADMITTED))
    return 0;
  if (parent_admission == (TRACE_ARM64_NUM_FORL_ADMITTED|
			   TRACE_ARM64_NUM_FORL_ASCENDING) ||
      parent_admission == (TRACE_ARM64_NUM_FORL_ADMITTED|
			   TRACE_ARM64_NUM_FORL_DESCENDING)) {
    lua_Number step;
    if (!trace_arm64_num_forl_literal_step(trace_ir_acq(parent),
	  trace_nins_acq(parent), trace_nk_acq(parent),
	  trace_startins_acq(parent), parent_admission, &step))
      return 0;
  }
  startpt = trace_startptgco_acq(T);
  if (startpt == NULL || !checkptrGC(startpt) ||
      startpt->gch.gct != (uint32_t)~LJ_TPROTO ||
      trace_startptgco_acq(parent) != startpt ||
      trace_startptgco_acq(edgeparent) != startpt)
    return 0;
  pt = gco2pt(startpt);
  if (trace_topslot_acq(parent) != pt->framesize ||
      trace_topslot_acq(edgeparent) != pt->framesize ||
      trace_spadjust_acq(edgeparent) != 0 ||
      trace_topslot_acq(T) > pt->framesize ||
      trace_startpc_acq(T) < proto_bc(pt) ||
      trace_startpc_acq(T) >= proto_bc(pt)+pt->sizebc)
    return 0;

  if ((MSize)exitno >= trace_nsnap_acq(edgeparent) ||
      (MSize)exitno >= trace_exittab_nslots_acq(edgeparent) ||
      (edgeparentno == parentno ?
       trace_exittab_nslots_acq(edgeparent) !=
	 trace_nsnap_acq(edgeparent) :
       (trace_nsnap_acq(edgeparent) == ~(MSize)0 ||
	trace_exittab_nslots_acq(edgeparent) !=
	  trace_nsnap_acq(edgeparent)+1u)))
    return 0;
  snap = trace_snap_acq(edgeparent);
  snapmap = trace_snapmap_acq(edgeparent);
  nsnapmap = trace_nsnapmap_acq(edgeparent);
  exittab = trace_exittab_acq(edgeparent);
  exitstub = trace_exitstub_acq(edgeparent);
  if (snap == NULL || snapmap == NULL || nsnapmap == 0 ||
      exittab == NULL || exitstub == NULL ||
      (uintptr_t)(void *)exitstub <
	(uintptr_t)ARM64_EXIT_FALLBACK_WORDS*sizeof(MCode))
    return 0;
  fallback = exitstub_trace_fallback_addr_(exitstub);
  plan->parent = parent;
  plan->edgeparent = edgeparent;
  plan->parent_exitslot = &exittab[exitno];
  plan->child_encoding = trace_exittarget_arm64_encode(g, mcode);
  plan->fallback_encoding = trace_exittarget_arm64_encode(g, fallback);
  plan->child_encoding_bits =
    trace_arm64_first_side_pointer_bits(plan->child_encoding);
  plan->fallback_encoding_bits =
    trace_arm64_first_side_pointer_bits(plan->fallback_encoding);
  plan->parent_old_head = trace_nextside_acq(parent);
  plan->parent_old_nchild = (uint16_t)parent_nchild;

  /* Authenticate the complete root-owned sibling generation. Each child's
  ** IR_BASE chooses one parent exit and that exact exit must target the child
  ** (or the retired target's fallback during the inverse transaction). The
  ** bounded count and terminal zero reject truncated, cyclic, and oversized
  ** chains before any child slot is dereferenced. */
  for (side_i = 0; side_i < parent_nchild; side_i++) {
    IRIns sidebase;
    TraceNo next;
    MCode *sidecode;
    void *side_target;
    MCode **side_exittab;
    GCtrace *side_parent;
    TraceNo side_parentno;
    ExitNo side_exit;
    if (side_no == 0 || side_no == parentno ||
        (MSize)side_no >= tv->sizetrace)
      return 0;
    side = traceref_fromgco_safe(gcref_acq(tv->slot[side_no]));
    if (side == NULL || trace_traceno_acq(side) != side_no ||
        trace_root_acq(side) != parentno || trace_nchild_acq(side) != 0 ||
        trace_nextroot_acq(side) != 0 ||
        !trace_arm64_side_certificate_sealed_valid_held(J, side))
      return 0;
    /* A pending sibling is still sealed and remains in the root list until
    ** this boundary. Its exact child/fallback edge is checked below. */
    if (side != T && !trace_runnable_acq(side, side_no) &&
        !trace_scope_pending_acq(side))
      return 0;
    if (side != T && (la_load64_acq(&side->retire_epoch) != 0 ||
        trace_retired_link_acq(side) != TRACE_RETIRED_LINK_UNLINKED ||
        trace_native_pin_closed_acq(side)))
      return 0;
    sidebase = ir_load_acq(&trace_ir_acq(side)[REF_BASE]);
    if (sidebase.o != IR_BASE || sidebase.t.irt != IRT_PGC ||
        (TraceNo)sidebase.op1 == 0 ||
        (TraceNo)sidebase.op1 == side_no ||
        (TraceNo)sidebase.op1 >= tv->sizetrace)
      return 0;
    if (side != T) {
	int descendant = use_sidegraph ?
	  trace_arm64_side_graph_has_ancestor(&sidegraph, side_no, childno) :
	  trace_arm64_side_chain_has_ancestor(
	    J, parentno, side_no, childno, parent_nchild);
	if (descendant < 0) return 0;
	if (descendant &&
	    (!allow_pending_descendants || !trace_scope_pending_acq(T)))
	  return 0;  /* Retired bodies always wait until descendants are unlinked. */
    }
    side_parentno = (TraceNo)sidebase.op1;
    side_parent = traceref_fromgco_safe(gcref_acq(tv->slot[side_parentno]));
    if (side_parent == NULL ||
        trace_traceno_acq(side_parent) != side_parentno)
      return 0;
    if (!trace_runnable_acq(side_parent, side_parentno)) {
      if (!trace_scope_pending_acq(side_parent))
        return 0;
      if (side_parentno == parentno) {
        uint64_t generation = la_load64_acq(&side_parent->arm64_generation);
        if (generation == 0 || side_parent->arm64_root_cert.body != side_parent ||
            side_parent->arm64_root_cert.traceno != side_parentno ||
            la_load64_acq(&side_parent->arm64_root_cert.generation) !=
              generation)
          return 0;
      } else if (!trace_arm64_side_certificate_sealed_valid_held(
                   J, side_parent)) {
        return 0;
      }
    }
    if (trace_root_acq(side_parent) !=
	  (side_parentno == parentno ? 0 : parentno) ||
        (MSize)sidebase.op2 >= trace_exittab_nslots_acq(side_parent) ||
        (MSize)sidebase.op2 >= trace_nsnap_acq(side_parent))
      return 0;
    if (side_parentno == parentno) {
      if ((ExitNo)sidebase.op2 >= parent_nexits ||
	  (!trace_runnable_acq(side_parent, parentno) &&
	   !trace_scope_pending_acq(side_parent)))
	return 0;
    } else {
      IRIns parentbase = ir_load_acq(
	&trace_ir_acq(side_parent)[REF_BASE]);
	  if (!trace_arm64_side_certificate_sealed_valid_held(J, side_parent) ||
	      !trace_arm64_side_parent_edge_valid_held(
		J, side_parent, side_parent->arm64_side_cert.parentno, 1) ||
	      side_parent->arm64_side_cert.rootno != parentno ||
	      parentbase.o != IR_BASE || parentbase.t.irt != IRT_PGC ||
	      (TraceNo)parentbase.op1 != side_parent->arm64_side_cert.parentno ||
	      (ExitNo)parentbase.op2 != side_parent->arm64_side_cert.exitno)
	    return 0;
	  if (use_sidegraph) {
	    if (trace_arm64_side_graph_find(&sidegraph, side_parentno) < 0)
	      return 0;
	  }
          /* The large-list proof above already authenticated membership and
          ** descendant-before-parent order while holding the token. */
    }
    side_exit = (ExitNo)sidebase.op2;
    sidecode = trace_mcode_acq(side);
    side_exittab = trace_exittab_acq(side_parent);
    if (sidecode == NULL || side_exittab == NULL)
      return 0;
    side_target = la_loadptr_acq((void *const *)&side_exittab[side_exit]);
    if (side == T) {
      uintptr_t target_bits =
        trace_arm64_first_side_pointer_bits(side_target);
      int pending = trace_scope_pending_acq(T);
      if (target_found || side_parent != edgeparent || side_exit != exitno ||
          (retired ? target_bits != plan->fallback_encoding_bits :
           pending ? (target_bits != plan->fallback_encoding_bits &&
                      target_bits != plan->child_encoding_bits) :
                     target_bits != plan->child_encoding_bits))
        return 0;
      target_found = 1;
      plan->predecessor = prev_no;
      plan->successor = trace_nextside_acq(side);
    } else if (!trace_arm64_side_parent_edge_valid_held(
	  J, side, side_parentno, 1)) {
      return 0;
    }
    next = trace_nextside_acq(side);
    prev_no = side_no;
    side_no = next;
  }
  if (side_no != 0 || prev_no == 0 || !target_found ||
      trace_nextside_acq(parent) != plan->parent_old_head ||
      trace_nchild_acq(parent) != plan->parent_old_nchild) {
    return 0;
  }
  plan->parentsnap = &snap[exitno];
  mapofs = snap_mapofs_acq(plan->parentsnap);
  nent = snap_nent_acq(plan->parentsnap);
  if (mapofs > nsnapmap || nent > nsnapmap-mapofs ||
      (1u+LJ_FR2) > nsnapmap-mapofs-nent ||
      snap_pc_acq(&snapmap[mapofs+nent]) != trace_startpc_acq(T) ||
      snap_count_acq(plan->parentsnap) != SNAPCOUNT_DONE ||
      snap_topslot_acq(plan->parentsnap) != trace_topslot_acq(T))
    return 0;

  plan->raw_target =
    la_loadptr_acq((void *const *)plan->parent_exitslot);
  plan->raw_target_bits =
    trace_arm64_first_side_pointer_bits(plan->raw_target);
  plan->childno = childno;
  plan->parentno = parentno;
  plan->edgeparentno = edgeparentno;
  plan->exitno = exitno;
  return plan->child_encoding_bits != plan->fallback_encoding_bits &&
    tracevec_acq(J) == tv &&
    gcref_acq(tv->slot[childno]) == obj2gco(T) &&
    gcref_acq(tv->slot[parentno]) == obj2gco(parent) &&
    gcref_acq(tv->slot[edgeparentno]) == obj2gco(edgeparent) &&
    trace_arm64_side_parent_edge_valid_held(
	J, T, edgeparentno, 1) &&
    trace_traceno_acq(T) == childno && trace_root_acq(T) == parentno &&
    ((trace_link_acq(T) == parentno &&
      trace_linktype_acq(T) == LJ_TRLINK_ROOT) ||
     (trace_link_acq(T) == childno &&
      trace_linktype_acq(T) == LJ_TRLINK_LOOP &&
      trace_mcloop_acq(T) != 0 &&
      trace_mcloop_acq(T) < trace_szmcode_acq(T) &&
      (trace_mcloop_acq(T) & (sizeof(MCode)-1u)) == 0)) &&
    trace_traceno_acq(parent) == parentno &&
    trace_traceno_acq(edgeparent) == edgeparentno &&
    trace_nextside_acq(parent) == plan->parent_old_head &&
    trace_nchild_acq(parent) == plan->parent_old_nchild &&
    la_load64_acq(&parent->retire_epoch) == 0;
}

#if defined(LJ_TRACE_TEST_HELPERS)
/* Prove retirement refuses a still-valid child allocation whose parent list
** no longer names it. Keep the remaining sibling chain structurally valid so
** the rejection specifically exercises target membership. The caller runs
** this under the recorder token while the peer is idle. */
int lj_trace_test_arm64_retire_absent_sibling(
    jit_State *J, TraceNo parentno, TraceNo childno)
{
  TraceArm64FirstSideRetirePlan plan;
  global_State *g;
  TraceVec *tv;
  GCtrace *parent, *child, *successor;
  TraceNo head, next;
  uint16_t count, expected_head;
  int rejected;
  if (J == NULL || parentno == 0 || childno == 0 ||
      !lj_jit_token_try(J))
    return 0;
  g = J2G(J);
  if (!lj_gc2_smr_read_try(g)) {
    lj_jit_token_release(J);
    return 0;
  }
  tv = tracevec_acq(J);
  if (tv == NULL || (MSize)parentno >= tv->sizetrace ||
      (MSize)childno >= tv->sizetrace)
    goto done;
  parent = traceref_fromgco_safe(gcref_acq(tv->slot[parentno]));
  child = traceref_fromgco_safe(gcref_acq(tv->slot[childno]));
  head = parent ? trace_nextside_acq(parent) : 0;
  count = parent ? trace_nchild_acq(parent) : 0;
  next = child ? trace_nextside_acq(child) : 0;
  if (parent == NULL || child == NULL || head != childno || count != 2 ||
      next == 0 || next == childno || (MSize)next >= tv->sizetrace)
    goto done;
  successor = traceref_fromgco_safe(gcref_acq(tv->slot[next]));
  expected_head = (uint16_t)head;
  if (successor == NULL || trace_nextside_acq(successor) != 0 ||
      !trace_nextside_cas_acqrel(parent, &expected_head, next))
    goto done;
  {
    uint16_t expected = count;
    if (!trace_nchild_cas_acqrel(parent, &expected, (MSize)count-1u)) {
      uint16_t restore = (uint16_t)next;
      if (!trace_nextside_cas_acqrel(parent, &restore, childno))
        abort();
      goto done;
    }
  }
  rejected = !trace_arm64_first_side_retire_plan(J, child, 0, 0, &plan);
  {
    uint16_t expected = (uint16_t)(count-1u);
    if (!trace_nchild_cas_acqrel(parent, &expected, count))
      abort();
    expected = (uint16_t)next;
    if (!trace_nextside_cas_acqrel(parent, &expected, childno))
      abort();
  }
  if (trace_nextside_acq(parent) != childno ||
      trace_nchild_acq(parent) != count)
    abort();
  lj_gc2_smr_read_leave(g);
  lj_jit_token_release(J);
  return rejected;
done:
  lj_gc2_smr_read_leave(g);
  lj_jit_token_release(J);
  return 0;
}

/* Exercise the scoped-mark retirement plan while one side and its descendant
** are still linked. The scoped mode must admit this exact pending generation;
** it must still reject the same graph in strict mode, a changed sealed
** certificate, and an unrelated but valid native target in the inbound slot.
** Every mutation is restored before releasing the recorder token/SMR reader. */
uint32_t lj_trace_test_arm64_scoped_retire_proof(
    jit_State *J, TraceNo rootno, TraceNo childno)
{
  TraceArm64FirstSideRetirePlan plan;
  TraceVec *tv;
  GCtrace *root, *child, *wrong;
  MCode *wrong_code;
  MCode **edge_slot = NULL;
  void *saved_target, *wrong_target;
  uint64_t saved_generation, bad_generation;
  uint8_t saved_flags;
  uint32_t result = 0;
  int marked = 0;
  global_State *g;
  if (J == NULL || rootno == 0 || childno == 0 ||
      !lj_jit_token_try(J))
    return 0;
  g = J2G(J);
  if (!lj_gc2_smr_read_try(g)) {
    lj_jit_token_release(J);
    return 0;
  }
  tv = tracevec_acq(J);
  if (tv == NULL || (MSize)rootno >= tv->sizetrace ||
      (MSize)childno >= tv->sizetrace)
    goto done;
  root = traceref_fromgco_safe(gcref_acq(tv->slot[rootno]));
  child = traceref_fromgco_safe(gcref_acq(tv->slot[childno]));
  if (root == NULL || child == NULL || trace_root_acq(root) != 0 ||
      trace_root_acq(child) != rootno ||
      trace_scope_pending_acq(child) ||
      !trace_arm64_first_side_retire_candidate(child) ||
      !trace_arm64_side_certificate_sealed_valid_held(J, child))
    goto done;
  saved_flags = la_load8_acq(&child->unused1);
  saved_generation = la_load64_acq(&child->arm64_side_cert.generation);
  if (saved_generation == 0 || !trace_scope_mark_pending(child))
    goto done;
  marked = 1;

  if (!trace_arm64_first_side_retire_plan(J, child, 0, 0, &plan))
    result |= 1u;  /* Strict mode keeps descendant order closed. */
  else
    goto restore;
  if (!trace_arm64_first_side_retire_plan(J, child, 0, 1, &plan))
    goto restore;
  result |= 2u;  /* The exact scoped pending generation is reconstructible. */

  edge_slot = plan.parent_exitslot;
  saved_target = la_loadptr_acq((void *const *)edge_slot);
  wrong = NULL;
  {
    TraceNo side_no = plan.parent_old_head;
    MSize i;
    for (i = 0; i < plan.parent_old_nchild; i++) {
      GCtrace *side;
      if (side_no == 0 || (MSize)side_no >= tv->sizetrace)
        goto restore;
      side = traceref_fromgco_safe(gcref_acq(tv->slot[side_no]));
      if (side == NULL)
        goto restore;
      if (side != child) {
        wrong = side;
        break;
      }
      side_no = trace_nextside_acq(side);
    }
  }
  if (wrong == NULL || (wrong_code = trace_mcode_acq(wrong)) == NULL)
    goto restore;
  wrong_target = trace_exittarget_arm64_encode(g, wrong_code);
  if (trace_arm64_first_side_pointer_bits(wrong_target) ==
      trace_arm64_first_side_pointer_bits(saved_target))
    goto restore;

  bad_generation = saved_generation ^ UINT64_C(1);
  la_store64_rel(&child->arm64_side_cert.generation, bad_generation);
  if (!trace_arm64_first_side_retire_plan(J, child, 0, 1, &plan))
    result |= 4u;
  la_store64_rel(&child->arm64_side_cert.generation, saved_generation);
  /* Select a different live sibling's valid signed code pointer. The plan
  ** must reject it even though pointer authentication and allocation are
  ** valid; only this child's exact code or its authenticated fallback is
  ** accepted while pending. */
  la_storeptr_rel((void **)edge_slot, wrong_target);
  if (!trace_arm64_first_side_retire_plan(J, child, 0, 1, &plan))
    result |= 8u;
  la_storeptr_rel((void **)edge_slot, saved_target);
  if (trace_arm64_first_side_pointer_bits(la_loadptr_acq(
        (void *const *)edge_slot)) !=
      trace_arm64_first_side_pointer_bits(saved_target))
    abort();
restore:
  if (edge_slot != NULL)
    la_storeptr_rel((void **)edge_slot, saved_target);
  if (la_load64_acq(&child->arm64_side_cert.generation) != saved_generation)
    la_store64_rel(&child->arm64_side_cert.generation, saved_generation);
  if (marked)
    la_store8_rel(&child->unused1, saved_flags);
  if (la_load8_acq(&child->unused1) != saved_flags ||
      la_load64_acq(&child->arm64_side_cert.generation) != saved_generation)
    abort();
done:
  lj_gc2_smr_read_leave(g);
  lj_jit_token_release(J);
  return result;
}
#endif

#if defined(LJ_TRACE_TEST_HELPERS) && defined(LUAJIT_USE_GDBJIT)
int lj_trace_test_arm64_gdbjit_callback_ready(jit_State *J,
	const GCtrace *parent, ExitNo exitno, const GCtrace *child)
{
  TraceArm64FirstSideRetirePlan plan;
  global_State *g;
  int ready;
  if (J == NULL || parent == NULL || child == NULL || !lj_jit_token_held(J))
    return 0;
  g = J2G(J);
  if (!lj_gc2_smr_read_try(g))
    return 0;
  ready = trace_arm64_first_side_retire_plan(
	J, (GCtrace *)(void *)child, 0, 0, &plan) &&
    plan.parent == parent && plan.exitno == exitno &&
    plan.raw_target_bits == plan.child_encoding_bits &&
    snap_count_acq(plan.parentsnap) == SNAPCOUNT_DONE &&
    trace_nextside_acq(parent) == plan.parent_old_head &&
    trace_nchild_acq(parent) == plan.parent_old_nchild;
  lj_gc2_smr_read_leave(g);
  return ready;
}
#endif

/* Remove the only native inbound edge before retirement publication. Scoped
** mark may detach a pending ancestor before its descendants, but the strict
** retirement plan will not unlink that ancestor until descendants are gone.
** Raw authenticated bits remain authoritative on arm64e. */
static int trace_arm64_first_side_retire_edge(jit_State *J, GCtrace *T,
					      int allow_pending_descendants)
{
  TraceArm64FirstSideRetirePlan plan;
  void *expected;
  if (!trace_arm64_first_side_retire_candidate(T))
    return TRACE_ARM64_FIRST_SIDE_RETIRE_OTHER;
  if (J == NULL || !lj_jit_token_held(J))
    return TRACE_ARM64_FIRST_SIDE_RETIRE_RETRY;
  if (!trace_arm64_first_side_retire_plan(
	J, T, 0, allow_pending_descendants, &plan))
    trace_arm64_first_side_retire_failstop(
      J, "ARM64 first-side retirement generation was lost");
  if (plan.raw_target_bits == plan.fallback_encoding_bits) {
    if (trace_scope_pending_acq(T))
      return TRACE_ARM64_FIRST_SIDE_RETIRE_EXACT;
    trace_arm64_first_side_retire_failstop(
      J, "live ARM64 first-side edge was already detached");
  }
  if (plan.raw_target_bits != plan.child_encoding_bits)
    trace_arm64_first_side_retire_failstop(
      J, "ARM64 first-side edge has wrong authenticated target");
  expected = plan.child_encoding;
  if (!trace_exittarget_arm64_raw_cas_acqrel(
	plan.parent_exitslot, &expected, plan.fallback_encoding))
    trace_arm64_first_side_retire_failstop(
      J, "ARM64 first-side edge retirement CAS lost");
  if (trace_arm64_first_side_pointer_bits(
	la_loadptr_acq((void *const *)plan.parent_exitslot)) !=
      plan.fallback_encoding_bits)
    trace_arm64_first_side_retire_failstop(
      J, "ARM64 first-side fallback publication was not durable");
  return TRACE_ARM64_FIRST_SIDE_RETIRE_EXACT;
}

/* Remove one child from its root-owned sibling chain only after retirement
** publication. Root entry rejects both finite intermediate list/count states. */
static int trace_arm64_first_side_retire_topology(jit_State *J, GCtrace *T)
{
  TraceArm64FirstSideRetirePlan plan;
  uint16_t expected16;
  if (!trace_arm64_first_side_retire_candidate(T))
    return 0;
  if (la_load64_acq(&T->retire_epoch) != 0 &&
      trace_retired_link_listed_acq(T) &&
      trace_native_pin_closed_acq(T) && trace_link_acq(T) == 0 &&
      trace_nextroot_acq(T) == 0 && trace_nextside_acq(T) == 0 &&
      trace_nchild_acq(T) == 0)
    return 1;  /* Synchronous earlier disconnect; former parent may be gone. */
  if (!trace_arm64_first_side_retire_plan(J, T, 1, 0, &plan))
    trace_arm64_first_side_retire_failstop(
      J, "retired ARM64 first-side generation/topology was lost");
  if (plan.raw_target_bits != plan.fallback_encoding_bits)
    trace_arm64_first_side_retire_failstop(
      J, "retired ARM64 first-side edge is not exact fallback");
  if (plan.predecessor == 0) {
    expected16 = (uint16_t)plan.childno;
    if (!trace_nextside_cas_acqrel(
          plan.parent, &expected16, plan.successor))
      trace_arm64_first_side_retire_failstop(
        J, "ARM64 first-side head inverse CAS lost");
  } else {
    TraceVec *tv = tracevec_acq(J);
    GCtrace *prev;
    if (tv == NULL || (MSize)plan.predecessor >= tv->sizetrace)
      trace_arm64_first_side_retire_failstop(
        J, "ARM64 first-side predecessor left trace vector");
    prev = traceref_fromgco_safe(gcref_acq(tv->slot[plan.predecessor]));
    if (prev == NULL || trace_traceno_acq(prev) != plan.predecessor)
      trace_arm64_first_side_retire_failstop(
        J, "ARM64 first-side predecessor generation lost");
    expected16 = (uint16_t)plan.childno;
    if (!trace_nextside_cas_acqrel(prev, &expected16, plan.successor))
      trace_arm64_first_side_retire_failstop(
        J, "ARM64 first-side middle inverse CAS lost");
  }
  expected16 = plan.parent_old_nchild;
  if (!trace_nchild_cas_acqrel(
        plan.parent, &expected16, (MSize)plan.parent_old_nchild-1u))
    trace_arm64_first_side_retire_failstop(
      J, "ARM64 first-side child-count inverse CAS lost");
  expected16 = (uint16_t)plan.successor;
  if (!trace_nextside_cas_acqrel(T, &expected16, 0))
    trace_arm64_first_side_retire_failstop(
      J, "ARM64 first-side child sibling-link clear lost");
  if (trace_nextside_acq(plan.parent) !=
        (plan.predecessor == 0 ? plan.successor : plan.parent_old_head) ||
      trace_nchild_acq(plan.parent) != (MSize)plan.parent_old_nchild-1u ||
      trace_arm64_first_side_pointer_bits(
	la_loadptr_acq((void *const *)plan.parent_exitslot)) !=
	plan.fallback_encoding_bits ||
      snap_count_acq(plan.parentsnap) != SNAPCOUNT_DONE ||
      snap_topslot_acq(plan.parentsnap) != trace_topslot_acq(T))
    trace_arm64_first_side_retire_failstop(
      J, "ARM64 first-side inverse did not reach childless root");
  return 1;
}
#else
static LJ_NORET void trace_arm64_first_side_retire_failstop(
    jit_State *J, const char *why)
{
  lj_assertJ(0, "%s", why);
  UNUSED(J); UNUSED(why);
  abort();
}

static int trace_arm64_first_side_retire_candidate(const GCtrace *T)
{
  UNUSED(T);
  return 0;
}

static int trace_arm64_first_side_retire_edge(jit_State *J, GCtrace *T,
					      int allow_pending_descendants)
{
	UNUSED(J); UNUSED(T); UNUSED(allow_pending_descendants);
  return TRACE_ARM64_FIRST_SIDE_RETIRE_OTHER;
}

static int trace_arm64_first_side_retire_topology(jit_State *J, GCtrace *T)
{
  UNUSED(J); UNUSED(T);
  return 0;
}
#endif

static uint32_t trace_flushside(jit_State *J, GCtrace *T, int scoped)
{
  IRIns base = ir_load_acq(&trace_ir_acq(T)[REF_BASE]);
  TraceNo parentno = (TraceNo)base.op1;
  GCtrace *parent = traceref_safe(J, parentno);
  ExitNo exitno = (ExitNo)base.op2;
  int arm64_edge;
  lj_assertJ(trace_root_acq(T) != 0, "not a side trace");
  if (scoped) {
    uint32_t marked = trace_scope_mark_pending(T);
    /* Once a scoped side trace is pending, no parent exit may enter it as a
    ** runnable body. The body and slot are still retired only after the
    ** safepoint boundary, but the inbound exit table edge must be disconnected
    ** at mark time to close the pending-but-enterable window.
    */
    if (marked) {
      arm64_edge = trace_arm64_first_side_retire_edge(J, T, 1);
      if (arm64_edge == TRACE_ARM64_FIRST_SIDE_RETIRE_RETRY)
	trace_arm64_first_side_retire_failstop(
	  J, "scoped ARM64 first-side edge retirement refused");
      if (arm64_edge == TRACE_ARM64_FIRST_SIDE_RETIRE_OTHER &&
	  parent && trace_traceno_acq(parent) == parentno &&
	  trace_exittab_acq(parent) && exitno < trace_nsnap_acq(parent))
	trace_exittarget_reset_one(J, parent, exitno);
    }
    return marked;
  }
  /* Recorder-abort unlink has no retirement/topology half. Refuse the exact
  ** admitted live child instead of creating an unexplained detached-live
  ** generation which root entry would permanently reject. */
  if (trace_arm64_first_side_retire_candidate(T) &&
      la_load64_acq(&T->retire_epoch) == 0 &&
      !trace_scope_pending_acq(T))
    return 0;
  trace_exittab_reset(J, T);
  if (parent && trace_traceno_acq(parent) == parentno &&
      trace_exittab_acq(parent) && exitno < trace_nsnap_acq(parent))
    trace_exittarget_reset_one(J, parent, exitno);
  return 1;
}

static void trace_unlink_side_chain(jit_State *J, GCtrace *T,
				    TraceNo traceno, TraceNo rootno)
{
  GCtrace *root;
  if (trace_arm64_first_side_retire_topology(J, T))
    return;
  root = traceref_safe(J, rootno);
  if (root && trace_traceno_acq(root) == rootno) {
    TraceNo next = trace_nextside_acq(T);
    TraceNo head = trace_nextside_acq(root);
    if (head == traceno) {
      trace_nextside_rel(root, next);
      trace_nchild_dec_acqrel(root);
    } else if (head != 0) {
      GCtrace *prev = traceref_safe(J, head);
      while (prev) {
	TraceNo prevnext = trace_nextside_acq(prev);
	if (prevnext == traceno) {
	  trace_nextside_rel(prev, next);
	  trace_nchild_dec_acqrel(root);
	  break;
	}
	prev = prevnext ? traceref_safe(J, prevnext) : NULL;
      }
    }
  }
}

static void trace_retire_disconnect(jit_State *J, GCtrace *T, int retained)
{
  TraceNo traceno = trace_traceno_acq(T);
  TraceNo rootno = trace_root_acq(T);
  lj_assertJ(lj_jit_token_held(J),
	     "trace entry disconnection without recorder-token ownership");
  if (traceno == 0)
    return;
  /* retire_epoch is already non-zero here. Interpreter entry therefore fails
  ** closed while the token owner removes persistent bytecode and direct-mcode
  ** edges. The later epoch margin only has to cover readers which fetched an
  ** edge before this transaction; it is not asked to age out a permanent
  ** parent exit-table pointer.
  */
  lj_assertJ(la_load64_acq(&T->retire_epoch) != 0,
	     "trace edges disconnected before retirement publication");
  if (rootno == 0) {
    (void)trace_flushroot(J, T, retained ? TRACE_ROOT_UNLINK_HELD : TRACE_ROOT_UNLINK);
  } else if (trace_arm64_first_side_retire_candidate(T)) {
    trace_unlink_side_chain(J, T, traceno, rootno);
    trace_exittab_reset(J, T);
  } else {
    (void)trace_flushside(J, T, 0);
    trace_unlink_side_chain(J, T, traceno, rootno);
  }
  trace_link_rel(T, 0);
  trace_nextroot_rel(T, 0);
  trace_nextside_rel(T, 0);
}

static int trace_scope_flush_dependency(jit_State *J, GCtrace *T)
{
  TraceNo link = trace_link_acq(T);
  TraceNo root = trace_root_acq(T);
  if (trace_scope_flushing(J, link))
    return 1;
  if (root != 0) {
    IRIns base = ir_load_acq(&trace_ir_acq(T)[REF_BASE]);
    TraceNo parent = (TraceNo)base.op1;
    if (trace_scope_flushing(J, root) ||
	trace_scope_flushing(J, parent))
      return 1;
  }
  return 0;
}

static void trace_flushscope_mark_deps(jit_State *J)
{
  uint32_t changed;
  do {
    TraceNo i;
    MSize sizetrace = trace_sizetrace_acq(J);
    changed = 0;
    for (i = 1; i < sizetrace; i++) {
      GCtrace *T = traceref_safe(J, i);
      if (T && trace_traceno_acq(T) == i &&
			  !trace_scope_pending_acq(T) &&
			  trace_scope_flush_dependency(J, T)) {
	if (trace_root_acq(T) == 0) {
	  if (!trace_flushroot(J, T, TRACE_ROOT_GATE))
	    continue;
	} else {
	  (void)trace_flushside(J, T, 1);
	}
	changed = 1;
      }
    }
  } while (changed);
}

/* Flush a root or side trace. Returns non-zero iff scoped work was marked. */
static uint32_t trace_flush_number(jit_State *J, TraceNo traceno)
{
  uint32_t flushed = 0;
  if (traceno > 0 && traceno < trace_sizetrace_acq(J)) {
    GCtrace *T;
    T = traceref_safe(J, traceno);
    if (T && trace_traceno_acq(T) == traceno) {
      if (trace_root_acq(T) == 0)
	flushed = trace_flushroot(J, T, TRACE_ROOT_GATE);
      else
	flushed = trace_flushside(J, T, 1);
    }
  }
  return flushed;
}

/* Unlink a trace without retiring its slot. Recorder aborts need this for the
** stock recursive-call path: trace_abort() must still see the return trace and
** self-link it as a blacklist entry.
*/
uint32_t lj_trace_flush_unlink(jit_State *J, TraceNo traceno)
{
  global_State *g = J2G(J);
  uint32_t unlinked = 0;
  if (traceno > 0 && traceno < trace_sizetrace_acq(J)) {
    GCtrace *T;
    lj_gc2_smr_read_enter(g);
    T = traceref_safe(J, traceno);
    if (T && trace_traceno_acq(T) == traceno) {
      trace_test_note_flush_unlink(T, traceno);
      if (trace_root_acq(T) == 0)
	unlinked = trace_flushroot(J, T, TRACE_ROOT_UNLINK);
      else
	unlinked = trace_flushside(J, T, 0);
    }
    lj_gc2_smr_read_leave(g);
  }
  return unlinked;
}

static int trace_stale_startins_valid(GCproto *pt, const BCIns *pc,
				      BCIns startins)
{
  BCOp op = bc_op(startins);
  const BCIns *bc;
  uintptr_t index;
  if (!pt)
    return 1;
  bc = proto_bc(pt);
  if (!trace_pc_in_proto_range(pc, bc, pt->sizebc))
    return 0;
  index = ((uintptr_t)pc - (uintptr_t)bc) / sizeof(BCIns);
  if (op == BC_FORL || op == BC_ITERL) {
    int64_t target = (int64_t)index + 1 +
	((int32_t)bc_d(startins) - BCBIAS_J);
    if (target < 0 || (uint64_t)target >= (uint64_t)pt->sizebc)
      return 0;
  }
  return 1;
}

static BCIns trace_stale_startins_match(GCtrace *T, const BCIns *pc,
					GCproto *owner)
{
  if (T && trace_startpc_acq(T) == pc) {
    BCIns startins = trace_startins_acq(T);
    BCOp op = bc_op(startins);
    if (op == BC_FORL || op == BC_ITERL || op == BC_LOOP ||
	op == BC_FUNCF || op == BC_ITERN || bc_isret(op)) {
      if (trace_stale_startins_valid(owner, pc, startins))
	return startins;
    }
  }
  return 0;
}

static BCIns trace_stale_startins_match_valid(global_State *g, GCtrace *T,
					      const BCIns *pc, GCproto *owner)
{
  if (!T || LJ_UNLIKELY(!trace_body_refs_valid(g, T, NULL)))
    return 0;
  return trace_stale_startins_match(T, pc, owner);
}

static GCtrace *trace_stale_startins_root_candidate_valid(global_State *g,
						   GCobj *o, uint32_t gct)
{
  GCtrace *T;
  if (gct != (uint32_t)~LJ_TTRACE)
    return NULL;
  T = gco2trace(o);
  if (LJ_UNLIKELY(!trace_body_refs_valid(g, T, NULL)))
    return NULL;
  return T;
}

#ifdef LJ_TRACE_TEST_HELPERS
static GCtrace *trace_stale_startins_root_candidate(global_State *g, GCobj *o,
					     LJGC2Lease *lease)
{
  GCtrace *T;
  uint32_t gct;
  if (!trace_preserve_body_candidate(g, o, &gct, lease))
    return NULL;
  T = trace_stale_startins_root_candidate_valid(g, o, gct);
  if (!T)
    lj_gc2_lease_release(lease);
  return T;
}

int lj_trace_test_stale_startins_candidate(global_State *g, GCobj *o)
{
  LJGC2Lease lease;
  int valid = trace_stale_startins_root_candidate(g, o, &lease) != NULL;
  lj_gc2_lease_release(&lease);
  return valid;
}
#endif

static BCIns trace_stale_startins_root(global_State *g, const BCIns *pc,
				       GCproto *owner)
{
  LJGC2Lease leases[2];
  uint32_t gct[2];
  uint32_t leaseidx = 0;
  GCobj *o;
  uint32_t n = 0;
  memset(leases, 0, sizeof(leases));
  (void)lj_gc_flush_root_pending(g);
  o = lj_gc_root_acq(g);
  if (o && !trace_preserve_body_candidate(
	     g, o, &gct[leaseidx], &leases[leaseidx]))
    return 0;
  while (o != NULL) {
    GCobj *next;
    int next_valid = 1;
    if (LJ_UNLIKELY(gct[leaseidx] == (uint32_t)~LJ_TSTR)) {
      lj_gc2_lease_release(&leases[leaseidx]);
      break;
    }
    next = lj_obj_gcw_acq(o);
    /* Admit the successor before releasing current. Root-spine membership is
    ** an ownership relation, but a concurrent prune can remove/destroy next in
    ** the load-to-next-iteration gap and reuse the same address. */
    if (next && !trace_preserve_body_candidate(
		  g, next, &gct[leaseidx ^ 1u],
		  &leases[leaseidx ^ 1u]))
      next_valid = 0;
    GCtrace *T = trace_stale_startins_root_candidate_valid(
	  g, o, gct[leaseidx]);
    if (T) {
      BCIns startins = trace_stale_startins_match(T, pc, owner);
	if (startins != 0) {
	  lj_gc2_lease_release(&leases[leaseidx]);
	  lj_gc2_lease_release(&leases[leaseidx ^ 1u]);
	return startins;
	}
    }
    lj_gc2_lease_release(&leases[leaseidx]);
    if (!next_valid)
      break;
    if (++n >= 1000000u) {
      lj_gc2_lease_release(&leases[leaseidx ^ 1u]);
      break;
    }
    o = next;
    leaseidx ^= 1u;
  }
  return 0;
}

static BCIns trace_stale_startins_shadow(lua_State *L, const BCIns *pc,
					 GCproto **ownerp)
{
  cTValue *frame, *bot;
  if (ownerp)
    *ownerp = NULL;
  if (!L)
    return 0;
  if (curr_funcisL(L)) {
    GCproto *pt = curr_proto(L);
    BCIns ins = proto_jit_startins_acq(pt, pc);
    if (ins != 0) {
      if (ownerp) *ownerp = pt;
      return ins;
    }
  }
  /* Trace-exit RET/ITERN and a gate-denied callee header can observe a C or
  ** already-shifted current base. Their prototype is nevertheless rooted by
  ** the live Lua frame. Walk only this state-owned frame chain and select the
  ** unique prototype whose fixed sidecar contains pc; no global SMR metadata
  ** or peer-owned structure is touched. */
  bot = tvref(L->stack) + LJ_FR2;
  for (frame = L->base - 1; frame > bot; ) {
    cTValue *prev;
    GCfunc *fn;
    GCproto *pt;
    BCIns ins;
    fn = frame_func(frame);
    if (isluafunc(fn)) {
      pt = funcproto(fn);
      ins = proto_jit_startins_acq(pt, pc);
      if (ins != 0) {
	if (ownerp) *ownerp = pt;
	return ins;
      }
    }
    prev = frame_islua(frame) ? frame_prevl(frame) : frame_prevd(frame);
    if (LJ_UNLIKELY(prev >= frame))
      break;
    frame = prev;
  }
  return 0;
}

BCIns LJ_FASTCALL lj_trace_stale_startins(jit_State *J, const BCIns *pc,
					  TraceNo traceno, lua_State *L)
{
  global_State *g = J2G(J);
  BCIns startins = 0;
  GCproto *owner = NULL;
#if defined(LJ_TRACE_TEST_HELPERS) && LJ_TARGET_ARM64
  trace_test_root_entry_startins_note();
#endif
  if (trace_test_take_startins_retry()) {
#if defined(LJ_TRACE_TEST_HELPERS) && LJ_TARGET_ARM64
    trace_test_root_entry_retry_restore_now();
#endif
    return LJ_TRACE_STARTINS_RETRY;
  }
  startins = trace_stale_startins_shadow(L, pc, &owner);
  if (startins != 0)
    return startins;
  /* A zero result means there is no recoverable original opcode. Temporary
  ** exclusive-writer contention is different: yield once and ask the VM to
  ** redispatch this exact PC. The next bounded attempt observes either restored
  ** bytecode or an admissible trace/retired-body generation, without blocking
  ** a mutator inside the metadata lookup. */
  if (!lj_gc2_smr_read_try(g)) {
    (void)lj_thr_retry_yield(NULL);
    return LJ_TRACE_STARTINS_RETRY;
  }
  if (traceno > 0 && traceno < trace_sizetrace_acq(J))
    startins = trace_stale_startins_match_valid(g, traceref_safe(J, traceno),
						pc, owner);
  if (startins == 0) {
    TraceNo i, sizetrace = trace_sizetrace_acq(J);
    for (i = 1; i < sizetrace; i++) {
      startins = trace_stale_startins_match_valid(g, traceref_safe(J, i), pc,
						  owner);
      if (startins != 0)
	break;
    }
  }
  if (startins == 0) {
    GCtrace *T;
    for (T = trace_retired_head_acq(J);
	 T != NULL && lj_gc2_mem_registered(g, T);
	 T = trace_retired_next_acq(T)) {
      if (trace_retired_unpublished_acq(T))
	continue;
      startins = trace_stale_startins_match_valid(g, T, pc, owner);
      if (startins != 0)
	break;
    }
  }
  if (startins == 0)
    startins = trace_stale_startins_root(g, pc, owner);
  lj_gc2_smr_read_leave(g);
  return startins;
}

static int trace_published_read_lease(jit_State *J, TraceNo tr,
                                      GCtrace **out, LJGC2Lease *body);

/* Recover an ITERN trace's original word and close its VM/C validation gate.
** Failed ISNEXT executes without the recorder token, so it cannot unlink or
** retire a root trace. TRACE_ENTRY_INVALIDATED is a one-word nonwaiting gate:
** VM entry checks it before loading mcode, and a later scoped/full flush or GC
** retirement performs the token-owned graph teardown after the usual grace.
**
** The bytecode publisher calls this before its exact JLOOP -> ITERC CAS. If
** that CAS loses, gating the superseded trace is conservative and safe; if it
** wins, no new VM-dispatched entry or recorder/assembler link can validate the
** optimized-next trace after ITERC becomes visible. Pre-existing direct native
** links remain safe because the body stays allocated until a later scoped flush
** closes dependencies and crosses the EXIT_TRACES boundary.
*/
BCIns LJ_FASTCALL lj_trace_invalidate_itern(jit_State *J, const BCIns *pc,
					     TraceNo traceno, lua_State *L)
{
  global_State *g = J2G(J);
  GCproto *owner = NULL;
  BCIns shadow, startins = 0;

  if (trace_test_take_startins_retry())
    return LJ_TRACE_STARTINS_RETRY;
  shadow = trace_stale_startins_shadow(L, pc, &owner);

  if (!lj_gc2_smr_read_try(g)) {
    if (shadow && bc_op(shadow) == BC_ITERN &&
        gc2_smr_reclaiming_acq(g) == LJ_GC2_SMR_META_EXCLUSIVE) {
      LJGC2Lease body;
      GCtrace *T;
      int status = trace_published_read_lease(J, traceno, &T, &body);
      if (status == 0) return shadow;
      if (status > 0) {
        /* The Lua frame owns the original instruction. Only the trace with
        ** this exact PC can be affected by the VM's ensuing JLOOP -> ITERC
        ** CAS. Its fixed header is sufficient to gate future native entry. */
        if (trace_startpc_acq(T) == pc) {
          if (trace_startpt_acq(T) == owner && trace_startins_acq(T) == shadow)
            (void)trace_entry_mark_invalidated(T);
          else
            shadow = LJ_TRACE_STARTINS_RETRY;
        }
        lj_gc2_lease_release(&body);
        return shadow;
      }
    }
    (void)lj_thr_retry_yield(NULL);
    return LJ_TRACE_STARTINS_RETRY;
  }
  if (traceno > 0 && traceno < trace_sizetrace_acq(J)) {
    GCtrace *T = traceref_safe(J, traceno);
    startins = trace_stale_startins_match_valid(g, T, pc, owner);
    if (startins != 0 && bc_op(startins) == BC_ITERN &&
	T && trace_traceno_acq(T) == traceno &&
	la_load64_acq(&T->retire_epoch) == 0)
      (void)trace_entry_mark_invalidated(T);
  }
  lj_gc2_smr_read_leave(g);

  if (startins != 0)
    return startins;
  /* A missing exact live body means the JLOOP generation is already stale.
  ** Its prototype sidecar is sufficient for static redispatch and no runnable
  ** trace remains to gate. Keep the general retired/root search as the rare
  ** fallback for shifted frame layouts where the sidecar owner was not found.
  */
  return shadow != 0 ? shadow :
    lj_trace_stale_startins(J, pc, traceno, L);
}

/* Flush all traces associated with a prototype. */
static uint32_t trace_flushproto(jit_State *J, GCproto *pt)
{
  TraceNo trace;
  uint32_t flushed = 0;
  for (trace = proto_trace_acq(pt); trace != 0; ) {
    GCtrace *T = traceref_safe(J, trace);
    if (!T || trace_traceno_acq(T) != trace)
      break;
    trace = trace_nextroot_acq(T);
    if (!trace_flushroot(J, T, TRACE_ROOT_GATE))
      break;
    flushed++;
  }
  return flushed;
}

/* Set JIT mode for a single prototype. */
static uint32_t setptmode(jit_State *J, GCproto *pt, int mode)
{
  if ((mode & LUAJIT_MODE_ON)) {  /* (Re-)enable JIT compilation. */
    trace_reenableproto(pt);  /* Unpatch all ILOOP etc. bytecodes. */
    return 0;
  } else {  /* Flush and/or disable JIT compilation. */
    if (!(mode & LUAJIT_MODE_FLUSH))
      (void)la_or32_acqrel(&pt->jit_control, PROTO_NOJIT);
    /* The token excludes a new root. Changing NOJIT alone has no native
    ** edge to unlink and needs no EXIT_TRACES acknowledgement. */
    return trace_flushproto(J, pt);
  }
}

#if LJ_DISPATCH_TG_ONLY
/* The caller holds the state claim that roots pt. A selection with live
** topology, a publishing root or multiple prototypes needs the normal
** transaction. Never change NOJIT on a failed fast path. */
int lj_trace_tryptmode(GCproto *pt, int mode)
{
  int target = mode & LUAJIT_MODE_MASK;
  uint32_t old = proto_jit_control_acq(pt);
  if (target != LUAJIT_MODE_FUNC && (proto_flags_acq(pt) & PROTO_CHILD))
    return 0;
  if (target == LUAJIT_MODE_ALLSUBFUNC)
    return 1;  /* No children in the selection. */
  do {
    if (old & (PROTO_TRACE_MASK|PROTO_TRACE_PUBLISHING))
      return 0;
    if (mode & LUAJIT_MODE_FLUSH)
      return 1;
  } while (!la_cas32(&pt->jit_control, &old, old | PROTO_NOJIT,
		     LA_ACQ_REL, LA_ACQ));
  return 1;
}
#endif

/* Recursively set the JIT mode for all children of a prototype. */
static uint32_t setptmode_all(jit_State *J, GCproto *pt, int mode)
{
  uint32_t flushed = 0;
  ptrdiff_t i;
  if (!(proto_flags_acq(pt) & PROTO_CHILD)) return 0;
  for (i = -(ptrdiff_t)proto_sizekgc_acq(pt); i < 0; i++) {
    GCobj *o = proto_kgc_acq(pt, i);
    if (o->gch.gct == ~LJ_TPROTO) {
      flushed += setptmode(J, gco2pt(o), mode);
      flushed += setptmode_all(J, gco2pt(o), mode);
    }
  }
  return flushed;
}

static void trace_retire_idle(jit_State *J, GCtrace *T, uint64_t epoch)
{
  /* The recorder token excludes physical trace and mcode retirement.
  ** IDLE keeps prototype bodies stable. Publish the retired root before
  ** removing its slot or bytecode edge and before MARK can start. */
  trace_retire_close(T, epoch);
  trace_retired_publish_token(J, T);
  trace_test_idle_flush_published(J2G(J), T);
}

static void trace_scope_clear_slot(jit_State *J, TraceNo traceno, GCtrace *T,
				   uint64_t epoch, int idle)
{
  int arm64_edge;
  lj_assertJ(lj_jit_token_held(J),
	     "scoped trace retirement without recorder-token ownership");
  /* Scoped marking already gates entry and normally detached the exact edge.
  ** Revalidate that authenticated fallback while both generations remain
  ** SMR-pinned, then publish preservation before topology removal. */
  arm64_edge = trace_arm64_first_side_retire_edge(J, T, 0);
  if (arm64_edge == TRACE_ARM64_FIRST_SIDE_RETIRE_RETRY)
    trace_arm64_first_side_retire_failstop(
      J, "pending ARM64 first-side retirement generation was lost");
  if (idle)
    trace_retire_idle(J, T, epoch);
  else
    trace_retire_at_epoch(J2G(J), T, epoch);
  trace_retire_disconnect(J, T, 1);
  (void)lj_gdbjit_deltrace(J, T);
  if (trace_root_acq(T) == 0)
    trace_unpatch(J, T);
  /* Keep the trace number reserved until the retired body is reclaimable. */
  trace_slot_retire(J, T, traceno);
}

static void trace_flushscope_retire(jit_State *J, uint64_t epoch, int idle)
{
  TraceNo i;
  uint32_t retired = 0;
  MSize sizetrace = trace_sizetrace_acq(J);
  lj_assertJ(lj_jit_token_held(J),
             "scoped retirement without recorder token");
#if LJ_TARGET_ARM64
  for (i = 1; i < sizetrace; i++) {
    GCtrace *root = traceref_safe(J, i);
    TraceNo side_no;
    MSize count, j;
    if (root == NULL || trace_traceno_acq(root) != i ||
	trace_root_acq(root) != 0 ||
	(count = trace_nchild_acq(root)) == 0)
      continue;
    side_no = trace_nextside_acq(root);
    if (!trace_arm64_side_graph_retire_valid(
	  J, root, i, side_no, count))
      trace_arm64_first_side_retire_failstop(
	J, "scoped ARM64 root side graph is malformed");
    /* Publication prepends each child. A validated list is therefore already
    ** in descendant-before-ancestor order; save the successor before unlink. */
    for (j = 0; j < count; j++) {
      GCtrace *T;
      TraceNo next;
      int pending;
      if (side_no == 0 || (MSize)side_no >= sizetrace)
	trace_arm64_first_side_retire_failstop(
	  J, "scoped ARM64 side graph ended early");
      T = traceref_safe(J, side_no);
      if (T == NULL || trace_traceno_acq(T) != side_no)
	trace_arm64_first_side_retire_failstop(
	  J, "scoped ARM64 side slot generation changed");
      next = trace_nextside_acq(T);
      pending = trace_arm64_side_scope_pending_held(
	J, root, i, T, count);
      if (pending < 0)
	trace_arm64_first_side_retire_failstop(
	  J, "scoped ARM64 side ancestry changed during retirement");
      if (pending) {
	trace_scope_clear_slot(J, side_no, T, epoch, idle);
	retired++;
      }
      side_no = next;
    }
    if (side_no != 0)
      trace_arm64_first_side_retire_failstop(
	J, "scoped ARM64 side graph has trailing members");
  }
#else
  for (i = 1; i < sizetrace; i++) {
    GCtrace *T = traceref_safe(J, i);
    if (T && trace_root_acq(T) != 0 && trace_traceno_acq(T) == i) {
      TraceNo rootno = trace_root_acq(T);
      GCtrace *root = traceref_safe(J, rootno);
      if (trace_scope_pending_acq(T) ||
	  (root && trace_traceno_acq(root) == rootno &&
	   trace_scope_pending_acq(root))) {
	trace_scope_clear_slot(J, i, T, epoch, idle);
	retired++;
      }
    }
  }
#endif
  for (i = 1; i < sizetrace; i++) {
    GCtrace *T = traceref_safe(J, i);
    if (T && trace_root_acq(T) == 0 && trace_traceno_acq(T) == i &&
	trace_scope_pending_acq(T)) {
      trace_scope_clear_slot(J, i, T, epoch, idle);
      retired++;
    }
  }
  if (retired)
    gc2_jit_scoped_slots_retired_add(J2G(J), retired);
}

/* Return 1 for a retained vector, 0 for an empty directory and -1 when its
** generation changed or could not be retained. */
static int tracevec_read_lease(jit_State *J, TraceVec **out, LJGC2Lease *lease)
{
  TraceVec *tv = tracevec_acq(J);
  size_t span, header = offsetof(TraceVec, slot);
  if (!tv) return 0;
  if (!lj_gc2_storage_lease_try(J2G(J), tv, header, lease, &span))
    return -1;
  if (tracevec_acq(J) != tv || tv->sizetrace > (span - header) / sizeof(GCRef)) {
    lj_gc2_lease_release(lease);
    return -1;
  }
  *out = tv;
  return 1;
}

/* The caller retains tv. A retired reservation still contains an address,
** but its body no longer owns the public trace number. */
static int trace_slot_read_lease(jit_State *J, TraceVec *tv, TraceNo tr,
                                 GCtrace **out, LJGC2Lease *lease)
{
  TValue edge;
  GCobj *obj = gcref_acq(tv->slot[tr]);
  if ((uintptr_t)obj <= LJ_TRACE_PENDING) return 0;
  if (!checkptrGC(obj)) return -1;
  setgcVraw(&edge, obj, LJ_TTRACE);
  if (lj_gc2_tv_lease_acquire(J2G(J), &edge, lease) != LJ_GC2_TV_EDGE_VALID)
    return -1;
  if (gcref_acq(tv->slot[tr]) != obj || tracevec_acq(J) != tv) {
    lj_gc2_lease_release(lease);
    return -1;
  }
  if (trace_traceno_acq((GCtrace *)obj) != tr) {
    lj_gc2_lease_release(lease);
    return 0;
  }
  *out = (GCtrace *)obj;
  return 1;
}

/* Distinguish an empty or retired reservation from an inconclusive admission.
** A mutator may act on absence only in the directory generation it checked.
** A body still owning its number may have more retirement work pending. */
static int trace_number_read_lease(jit_State *J, TraceNo tr,
                                   GCtrace **out, LJGC2Lease *body)
{
  LJGC2Lease vector;
  TraceVec *tv;
  GCtrace *T = NULL;
  int status;
  *out = NULL;
  if (!tr) return 0;
  status = tracevec_read_lease(J, &tv, &vector);
  if (status <= 0) return status;
  status = tr < tv->sizetrace ? trace_slot_read_lease(J, tv, tr, &T, body) : 0;
  if (tracevec_acq(J) != tv) {
    if (status > 0) lj_gc2_lease_release(body);
    status = -1;
  } else if (status > 0) {
    *out = T;
  }
  lj_gc2_lease_release(&vector);
  return status;
}

static int trace_published_read_lease(jit_State *J, TraceNo tr,
                                      GCtrace **out, LJGC2Lease *body)
{
  int status = trace_number_read_lease(J, tr, out, body);
  if (status > 0 && la_load64_acq(&(*out)->retire_epoch) != 0) {
    lj_gc2_lease_release(body);
    *out = NULL;
    return 0;
  }
  return status;
}

GCtrace *lj_trace_published_lease(jit_State *J, TraceNo tr, LJGC2Lease *body)
{
  GCtrace *T;
  (void)trace_published_read_lease(J, tr, &T, body);
  return T;
}

static int trace_hasany_leased(jit_State *J)
{
  LJGC2Lease vector, body;
  TraceVec *tv;
  GCtrace *T;
  MSize i;
  int status = tracevec_read_lease(J, &tv, &vector);
  if (status <= 0) return status != 0;
  status = 0;
  for (i = 1; i < tv->sizetrace; i++) {
    status = trace_slot_read_lease(J, tv, i, &T, &body);
    if (status != 0) {
      if (status > 0) lj_gc2_lease_release(&body);
      break;
    }
  }
  /* An inconclusive scan conservatively requires normal invalidation. */
  status = status != 0 || tracevec_acq(J) != tv ||
           lj_trace_state_load(J) != LJ_TRACE_IDLE;
  lj_gc2_lease_release(&vector);
  return status;
}

int lj_trace_hasany(global_State *g)
{
  jit_State *J = G2J(g);
  MSize i, sizetrace = trace_sizetrace_acq(J);
  if (lj_trace_state_load(J) != LJ_TRACE_IDLE)
    return 1;  /* Active recorder must still be aborted by the boundary. */
  if (sizetrace == 0) return 0;
  if (!lj_gc2_smr_read_try(g)) {
    if (gc2_smr_reclaiming_acq(g) == LJ_GC2_SMR_META_EXCLUSIVE)
      return trace_hasany_leased(J);
    lj_gc2_smr_read_enter(g);
  }
  for (i = 1; i < sizetrace; i++) {
    GCtrace *T = traceref_safe(J, i);
    if (T && trace_traceno_acq(T) == i) {
      lj_gc2_smr_read_leave(g);
      return 1;
    }
  }
  lj_gc2_smr_read_leave(g);
  return 0;
}

typedef struct TraceFlushVMEVENTCtx {
  jit_State *J;
  ptrdiff_t oldtop;
  LJJitVMEVENTCallResult result;
  int handed_off;
  int called;
  int closed;
} TraceFlushVMEVENTCtx;

/* Prepare and deliver one standalone TRACE "flush" event. All allocation is
** protected by the surrounding cpcall. Before handoff, every refusal leaves
** the exact low token with the caller; after handoff, only nonthrowing exact
** callback/stream cleanup is legal. */
static TValue *trace_flush_callback_cp(lua_State *L, lua_CFunction dummy,
				       void *ud)
{
  TraceFlushVMEVENTCtx *ctx = (TraceFlushVMEVENTCtx *)ud;
  LJVMEVENTPrepareResult prepared;
  LJJitTraceStreamHandle stream;
  LJJitEventCallbackHandle callback;
  TValue *handler_slot, *arg;
  GCstr *reason;
  GCfunc *handler;
  ptrdiff_t argbase;
  uint32_t trace_slot;
  int prepare_status;
  UNUSED(dummy);

  prepare_status = lj_vmevent_prepare_try(
    L, LJ_VMEVENT_TRACE, &prepared);
  if (prepare_status != LJ_VMEVENT_PREPARE_READY) {
    /* ABSENT and RETRY are bounded dropped instrumentation events. The
    ** preparation contract already restores the entry top; repeat the exact
    ** restoration defensively before the token owner resumes. */
    L->top = restorestack(L, ctx->oldtop);
    return NULL;
  }

  argbase = prepared.argbase;
  if (argbase < ctx->oldtop || argbase != savestack(L, L->top) ||
      argbase - ctx->oldtop !=
	(ptrdiff_t)((1u+LJ_FR2) * sizeof(TValue)) ||
      !lj_jit_event_attachment_clock_slot(
	VMEVENT_HASH(LJ_VMEVENT_TRACE), &trace_slot) ||
      prepared.slot != trace_slot ||
      !lj_vmevent_attachment_identity_valid(
	prepared.attachment_state, prepared.attachment.generation))
    goto drop;

  /* The argument was interned and fixed at bootstrap, so this load cannot
  ** enter the concurrent string-table writer/wait protocol. The prepared
  ** function is rooted at oldtop and recovered after possible relocation. */
  reason = lj_vmevent_trace_flush_reason_acq(G(L));
  if (LJ_UNLIKELY(!reason || reason->gct != (uint8_t)~LJ_TSTR))
    goto drop;
  handler_slot = restorestack(L, argbase) - (1+LJ_FR2);
  if (handler_slot != restorestack(L, ctx->oldtop) || !tvisfunc(handler_slot))
    goto drop;
  handler = funcV(handler_slot);
  arg = restorestack(L, argbase);
  setstrV(L, arg, reason);
  lj_state_stack_pubtv(L, L, arg);
  L->top = arg + 1;

  memset(&stream, 0, sizeof(stream));
  memset(&callback, 0, sizeof(callback));
  if (!lj_jit_trace_flush_callback_admit_l(
	L, ctx->J, prepared.attachment_state,
	prepared.attachment.generation, handler, &stream, &callback))
    goto drop;

  /* Admission has already published the exact rooted session/callback/stream,
  ** cleared J->L and released {tid,0}. Publish this fact before any operation
  ** whose failure path is observed by the outer cpcall. */
  ctx->handed_off = 1;
  if (LJ_UNLIKELY(!lj_jit_vmevent_call_l(
	L, argbase, ctx->oldtop, &callback, &ctx->result)))
    abort();
  ctx->called = 1;
  if (LJ_UNLIKELY(!lj_jit_trace_flush_close_l(L, ctx->J, &stream)))
    abort();
  ctx->closed = 1;
  return NULL;

drop:
  L->top = restorestack(L, ctx->oldtop);
  return NULL;
}

/* Consume responsibility for one newly-acquired disposable low JIT token.
** The wrapper releases it exactly once on absence, retry, admission refusal or
** setup error. Successful admission consumes it itself; callback errors are
** protected and STOPREQ is checked only after owner, stream and session close. */
static void trace_flush_callback_newtoken(lua_State *L, jit_State *J)
{
  TraceFlushVMEVENTCtx ctx;
  int errcode = 0;
  memset(&ctx, 0, sizeof(ctx));
  ctx.J = J;
  ctx.oldtop = savestack(L, L->top);

  lj_assertJ(lj_jit_token_held_l(L, J) && jit_owner_l_acq(J) == L,
	     "FLUSH callback wrapper requires exact disposable token");
  if (vmevmask_load_acq(G(L)) & VMEVENT_MASK(LJ_VMEVENT_TRACE))
    errcode = lj_vm_cpcall(L, NULL, &ctx, trace_flush_callback_cp);

  if (!ctx.handed_off) {
    /* A successful bounded refusal owns no error object. On cpcall failure the
    ** protected frame has left that object on the Lua stack for rethrow. */
    if (!errcode)
      L->top = restorestack(L, ctx.oldtop);
    lj_jit_token_release_l(L, J);
  } else if (LJ_UNLIKELY(errcode || !ctx.called || !ctx.closed)) {
    /* No production operation between handoff and close may escape the
    ** protected callback. Continuing would strand linear callback authority. */
    abort();
  }
  if (LJ_UNLIKELY(errcode))
    lj_err_throw(L, errcode);
  if (ctx.called)
    lj_safepoint_checkstop_fresh(
      L, ctx.result.actions, ctx.result.had_stopreq);
}

#if LJ_TARGET_ARM64 && LJ_ARM64_JIT_EXIT_TARGET_SLOTS
/* Preprocess admitted children while every parent slot/body is still live.
** This makes the exact inverse independent of trace-number allocation order;
** the destructive pass below remains the sole owner of debug and slot
** teardown. */
static void trace_flushall_arm64_first_side_prepass(jit_State *J,
	MSize sizetrace)
{
  global_State *g = J2G(J);
  MSize i;
  /* Each root-owned list is newest-first. Validate the full list before the
  ** first inverse edge, then retire in that same descendant-before-ancestor
  ** order. Saving next before disconnect keeps the walk independent of the
  ** topology mutation performed for the current child. */
  for (i = 1; i < sizetrace; i++) {
    GCtrace *root = traceref_safe(J, (TraceNo)i);
    TraceNo side_no;
    MSize count, j;
    if (root == NULL || trace_traceno_acq(root) != (TraceNo)i ||
	trace_root_acq(root) != 0 || (count = trace_nchild_acq(root)) == 0)
      continue;
    side_no = trace_nextside_acq(root);
    if (!trace_arm64_side_graph_retire_valid(
	  J, root, (TraceNo)i, side_no, count))
      trace_arm64_first_side_retire_failstop(
	J, "full flush ARM64 root side graph is malformed");
    for (j = 0; j < count; j++) {
      GCtrace *T;
      TraceNo next;
      int arm64_edge;
      if (side_no == 0 || (MSize)side_no >= sizetrace)
	trace_arm64_first_side_retire_failstop(
	  J, "full flush ARM64 side graph ended early");
      T = traceref_safe(J, side_no);
      if (T == NULL || trace_traceno_acq(T) != side_no)
	trace_arm64_first_side_retire_failstop(
	  J, "full flush ARM64 side slot generation changed");
      next = trace_nextside_acq(T);
      if (trace_arm64_first_side_retire_candidate(T) &&
	  la_load64_acq(&T->retire_epoch) == 0) {
	if (trace_arm64_side_certificate_depth_held(J, T) == 0)
	  trace_arm64_first_side_retire_failstop(
	    J, "full flush lost ARM64 side certificate during ordered walk");
	arm64_edge = trace_arm64_first_side_retire_edge(J, T, 0);
	if (arm64_edge != TRACE_ARM64_FIRST_SIDE_RETIRE_EXACT)
	  trace_arm64_first_side_retire_failstop(
	    J, "full flush could not detach ARM64 first-side edge");
	trace_retire(g, T);
	trace_retire_disconnect(J, T, 0);
      }
      side_no = next;
    }
    if (side_no != 0)
      trace_arm64_first_side_retire_failstop(
	J, "full flush ARM64 side graph has trailing members");
  }
}
#endif

typedef enum {
  TRACE_FLUSH_DIRECT, TRACE_FLUSH_SMR_HELD, TRACE_FLUSH_LEADER
} TraceFlushScope;

/* Return a full reader or zero for a trace-flush leader that retains IDLE. */
static int trace_flush_read_enter(global_State *g, int leader)
{
#if LJ_TARGET_ARM64 && LJ_ARM64_JIT_EXIT_TARGET_SLOTS
  leader = 0;  /* The authenticated side-edge walk requires full SMR. */
#endif
  while (!lj_gc2_smr_read_try(g)) {
    if (leader && gc2_smr_reclaiming_acq(g) == LJ_GC2_SMR_META_EXCLUSIVE) {
      /* Pair leadership publication with the phase worker's gate close
      ** before ruling out a worker that already passed its admission check. */
      la_fence_seq();
      if (!gc2_worker_active_acq(g) && !gc2_mark_activation_request_acq(g) &&
          gc2_phase_acq(g) == LJ_GC2_IDLE)
        return 0;
    }
    (void)lj_thr_retry_yield(NULL);
  }
  return 1;
}

static int trace_flushall_direct(lua_State *L, int allow_gc_hook,
                                 int send_event, TraceFlushScope scope)
{
  jit_State *J = L2J(L);
  global_State *g = J2G(J);
  ptrdiff_t i;
#if LJ_TARGET_ARM64 && LJ_ARM64_JIT_EXIT_TARGET_SLOTS
  MSize sizetrace;
#endif
  int token, smr = 0, idle = 0;
  /* This raw path has no remote EXIT_TRACES handshake. Keep its conservative
  ** process-wide GC-hook veto; peer callers use trace_flushall_hs_impl(). */
  if (!allow_gc_hook && (hookmask_load(g) & HOOK_GC))
    return 1;
  token = lj_jit_token_acquire_wait(J);
  /* A newly acquired token belongs to this flush, so publish L for retirement
  ** helpers and eventual callback admission. A pre-owned token retains the
  ** enclosing recorder/control transaction's existing J->L identity. */
  if (token)
    jit_owner_l_rel(J, L);
  if (scope != TRACE_FLUSH_SMR_HELD) {
    smr = trace_flush_read_enter(g, scope == TRACE_FLUSH_LEADER);
    idle = !smr;
  }
#if LJ_TARGET_ARM64 && LJ_ARM64_JIT_EXIT_TARGET_SLOTS
  sizetrace = trace_sizetrace_acq(J);
  trace_flushall_arm64_first_side_prepass(J, sizetrace);
  for (i = (ptrdiff_t)sizetrace-1; i > 0; i--) {
#else
  for (i = (ptrdiff_t)trace_sizetrace_acq(J)-1; i > 0; i--) {
#endif
    GCtrace *T = traceref_safe(J, i);
    if (T && trace_traceno_acq(T) == (TraceNo)i) {
#if LJ_TARGET_ARM64 && LJ_ARM64_JIT_EXIT_TARGET_SLOTS
      /* Generic bodies publish preservation before any edge is removed. The
      ** admitted child was already edge-detached, listed and disconnected by
      ** the parent-preserving prepass. */
      if (trace_arm64_first_side_retire_candidate(T) &&
	  la_load64_acq(&T->retire_epoch) != 0)
	lj_assertJ(trace_retired_link_listed_acq(T),
	  "retired full-flush trace is not discoverable");
      else
#endif
      if (idle)
        trace_retire_idle(J, T, lj_gc2_retire_epoch(g));
      else
        trace_retire(J2G(J), T);
      trace_exittab_reset(J, T);
      if (trace_root_acq(T) == 0) {
	trace_flushroot(J, T, TRACE_ROOT_UNLINK_HELD);
	trace_unpatch(J, T);
      }
      (void)lj_gdbjit_deltrace(J, T);
      /* Keep the trace number reserved until the retired body is reclaimable. */
      trace_link_rel(T, 0);
      trace_nextroot_rel(T, 0);
      trace_nextside_rel(T, 0);
      trace_slot_retire(J, T, (TraceNo)i);
      /*
      ** A peer may have fetched a patched JFORL/JITERL before this flush
      ** unpatched bytecode. Keep the body reachable through the retired list
      ** so the interpreter fallback can recover the original loop offset.
      */
    }
  }
  if (smr) lj_gc2_smr_read_leave(g);
  J->cur.traceno = 0;
  J->freetrace = 0;
  J->gc_pressure_traces = 0;
  /* Clear penalty cache. */
  memset(J->penalty, 0, sizeof(J->penalty));
  /* Free the whole machine code and invalidate all exit stub groups. */
  lj_mcode_free(J);
  memset(J->exitstubgroup, 0, sizeof(J->exitstubgroup));
  if (token && send_event)
    trace_flush_callback_newtoken(L, J);  /* Consumes the disposable token. */
  else if (token)
    lj_jit_token_release(J);
  /* token==0 belongs to an enclosing recorder/control transaction. Never
  ** detach it merely to deliver nested FLUSH instrumentation. */
  return 0;
}

int lj_trace_flushall(lua_State *L)
{
  return trace_flushall_direct(L, 0, 1, TRACE_FLUSH_DIRECT);
}

int lj_trace_flushall_gc(lua_State *L)
{
  return trace_flushall_direct(L, 1, 0, TRACE_FLUSH_DIRECT);
}

int lj_trace_flushall_safepoint(lua_State *L)
{
  return trace_flushall_direct(L, 1, 0, TRACE_FLUSH_LEADER);
}

/* Request a leader-owned full trace flush through the safepoint protocol.
** Internal policy transitions use the eventless form: invoking a user TRACE
** callback while their lifecycle state is transitional permits a same-thread
** reentrant operation to self-wait forever. Public flushes retain the event. */
static int trace_flushall_hs_impl(lua_State *L, int send_event)
{
  global_State *g = G(L);
  jit_State *J = L2J(L);
  int token, result = 0;
  if ((hookmask_load(g) & HOOK_GC)) {
    if (lj_gc2_finalizer_owned_by_current(g))
      return 1;
    /* HOOK_GC is process-wide, but the stock no-JIT-action rule belongs only
    ** to the TG executing the finalizer. A peer may safely request the normal
    ** trace-exit handshake. Suppress its TRACE callback while the finalizer's
    ** global hook exclusion is active, just as a busy VM event is skipped.
    */
    send_event = 0;
  }
  token = lj_jit_token_acquire_wait(J);
  /* FLUSHJ's nested eventless direct pass sees this token as pre-owned. Give
  ** its retirement/mcode helpers the initiating state before the handshake;
  ** the direct path must preserve, not replace, that exact outer identity. */
  if (token)
    jit_owner_l_rel(J, L);
  if (gc2_n_threads_acq(g) <= 1 && mt_active_acq(g) == 0 &&
      lj_gc2_smr_read_tracked_try(g)) {
    /* A sole mutator can retire directly under this reader. Acquire it before
    ** choosing the path so a concurrent metadata closure uses the handshake.
    ** Release it before calling a user event handler that can itself run GC. */
    result = trace_flushall_direct(L, 0, 0, TRACE_FLUSH_SMR_HELD);
    lj_gc2_smr_read_leave(g);
  } else {
    /* After first attachment even a one-TG gap needs to advance the trace
    ** number reuse grace. The leader also handles a suspended IDLE reclaimer. */
    (void)lj_gc2_handshake(g, LJ_SAFEPOINT_FULL_FLUSH);
  }
  /* The arbitrary safepoint leader uses the eventless GC flush path. A caller
  ** which acquired this disposable token now publishes L, roots the exact
  ** clocked handler in a detached session/stream, and atomically hands the low
  ** token to zero before protected delivery. Exact close is token-free and
  ** never restores J->L over a peer recorder.
  */
  if (!result && token && send_event) {
    trace_flush_callback_newtoken(L, J);  /* Consumes the disposable token. */
  } else if (token) {
    lj_jit_token_release(J);
  }
  /* A pre-owned token is part of an enclosing recorder/control transaction.
  ** The handshake may retire its traces, but nested FLUSH instrumentation is a
  ** bounded drop and must not release or overwrite that outer ownership. */
  return result;
}

int lj_trace_flushall_hs(lua_State *L)
{
  return trace_flushall_hs_impl(L, 1);
}

int lj_trace_flushall_hs_noevent(lua_State *L)
{
  return trace_flushall_hs_impl(L, 0);
}

/*
** A resize descriptor has already made the raw mt_active word nonzero before
** entering here, preventing new pre-MT direct-store traces. Retire all traces
** assembled before that publication without a wait, callback, STOPREQ check,
** or error path: the caller already owns an install transaction which must be
** explicitly unwound on contention.
*/
int lj_trace_flushall_try_noevent(lua_State *L, int allow_entering)
{
  global_State *g = G(L);
  jit_State *J = L2J(L);
  int acquired = 0;
  int retry;

  if (mt_active_acq(g) != 0)
    return 0;  /* First MT activation already retired pre-MT traces. */
  if (!allow_entering && mt_entering_acq(g) != 0)
    return 1;  /* Let that activation own the trace transition. */
  if (lj_trace_state_load(J) != LJ_TRACE_IDLE)
    return 1;  /* Never dismantle an in-progress pre-guard recording. */
  if (!lj_jit_token_held_l(L, J)) {
    if (!lj_jit_token_try_l(L, J))
      return 1;
    acquired = 1;
    jit_owner_l_rel(J, L);
  }

  /*
  ** Close races with a first entrant after token acquisition. A published
  ** latch proves its mandatory flush completed. Runtime resize can do the
  ** flush itself while a first entrant is still inactive. Both use this
  ** token, and the installed guard forbids new unguarded stores.
  */
  if (mt_active_acq(g) != 0)
    retry = 0;
  else if (!allow_entering && mt_entering_acq(g) != 0)
    retry = 1;
  else if (lj_trace_state_load(J) != LJ_TRACE_IDLE)
    retry = 1;
  else
    retry = trace_flushall_direct(L, 0, 0, TRACE_FLUSH_SMR_HELD);

  if (acquired)
    lj_jit_token_release_l(L, J);
  return retry;
}

/* The state claim roots the selected prototype tree. A flush also retains
** trace storage through its read scope or its IDLE safepoint. */
static uint32_t trace_select_scope(jit_State *J, const LJTraceFlushRequest *req)
{
  uint32_t work = 0;
  int target = req->mode & LUAJIT_MODE_MASK;
  if (!req->pt) return trace_flush_number(J, req->trace);
  if (target != LUAJIT_MODE_ALLSUBFUNC) work = setptmode(J, req->pt, req->mode);
  if (target != LUAJIT_MODE_FUNC) work += setptmode_all(J, req->pt, req->mode);
  return work;
}

void lj_trace_flushscope_safepoint(global_State *g, LJTraceFlushRequest *req,
                                  uint64_t epoch)
{
  jit_State *J = G2J(g);
  int smr;
  lj_assertJ(lj_jit_token_held(J) &&
             gc2_hs_actions_acq(g) == LJ_SAFEPOINT_SCOPED_FLUSH,
             "scoped flush without its recorder token and safepoint");
  smr = trace_flush_read_enter(g, 1);
  if (!req->work) req->work = trace_select_scope(J, req);
  if (req->work) {
    trace_flushscope_mark_deps(J);
    trace_flushscope_retire(J, epoch, !smr);
  }
  if (smr) lj_gc2_smr_read_leave(g);
}

static void trace_flush_selected(jit_State *J, LJTraceFlushRequest *req)
{
  global_State *g = J2G(J);
  if (lj_gc2_smr_read_tracked_try(g)) {
    /* Gate entry immediately and skip a handshake for an empty selection.
    ** Under a metadata closure the leader can select the same targets once
    ** all native users have acknowledged and IDLE is retained. */
    req->work = trace_select_scope(J, req);
    lj_gc2_smr_read_leave(g);
    if (!req->work) return;
  }
  lj_safepoint_flush_scope(g, req);
}

void lj_trace_setptmode(global_State *g, GCproto *pt, int mode)
{
  LJTraceFlushRequest req = {pt, 0, mode, 0};
  if (mode & LUAJIT_MODE_ON)
    (void)trace_select_scope(G2J(g), &req);
  else
    trace_flush_selected(G2J(g), &req);
}

uint32_t lj_trace_flushscope(jit_State *J, TraceNo traceno)
{
  LJTraceFlushRequest req = {NULL, traceno, 0, 0};
  int token = 0;
  if (traceno == 0 || traceno >= trace_sizetrace_acq(J))
    return 0;
  if (!lj_jit_token_held(J)) {
    token = lj_jit_token_try(J);
    if (!token) {
      GCtrace *T;
      LJGC2Lease body;
      int status = trace_number_read_lease(J, traceno, &T, &body);
      /* A vacant number can be flushed at the slot observation, even if a
      ** stopped recorder is preparing a trace for it. An inconclusive read or
      ** a body still owning this number requires the ordinary transaction. */
      if (status == 0) return 0;
      if (status > 0) lj_gc2_lease_release(&body);
      token = lj_jit_token_acquire_wait(J);
    }
  }
  if (traceno < trace_sizetrace_acq(J))
    trace_flush_selected(J, &req);
  if (token) lj_jit_token_release(J);
  return req.work;
}

/* Initialize JIT compiler state. */
void lj_trace_initstate(global_State *g)
{
  jit_State *J = G2J(g);
  TValue *tv;

#if LJ_TARGET_ARM64
  lj_trace_arm64_side_parent_clear(J);
#endif
#if LJ_TARGET_ARM64 && defined(LUAJIT_USE_GDBJIT)
  J->gdbjit_pending_abort = NULL;
#endif
  J->trace_reclaim_epoch = 0;
  J->mcode_reclaim_epoch = 0;
  J->trace_pin_release_seq = 0;
  J->trace_reclaim_pin_seq = 0;
  J->mcode_reclaim_pin_seq = 0;

  /* Initialize aligned SIMD constants. */
  tv = LJ_KSIMD(J, LJ_KSIMD_ABS);
  tv[0].u64 = U64x(7fffffff,ffffffff);
  tv[1].u64 = U64x(7fffffff,ffffffff);
  tv = LJ_KSIMD(J, LJ_KSIMD_NEG);
  tv[0].u64 = U64x(80000000,00000000);
  tv[1].u64 = U64x(80000000,00000000);

  /* Initialize 32/64 bit constants. */
#if LJ_TARGET_X64 || LJ_TARGET_MIPS64
  J->k64[LJ_K64_M2P64].u64 = U64x(c3f00000,00000000);
#endif
#if LJ_TARGET_X86ORX64
  J->k64[LJ_K64_TOBIT].u64 = U64x(43380000,00000000);
  J->k64[LJ_K64_2P64].u64 = U64x(43f00000,00000000);
#endif
#if LJ_TARGET_MIPS64
  J->k64[LJ_K64_2P63].u64 = U64x(43e00000,00000000);
#endif
#if LJ_TARGET_MIPS
  J->k64[LJ_K64_2P31].u64 = U64x(41e00000,00000000);
#endif

#if LJ_TARGET_X86ORX64 || LJ_TARGET_MIPS64
  J->k32[LJ_K32_M2P64] = 0xdf800000;
#endif
#if LJ_TARGET_MIPS64
  J->k32[LJ_K32_2P63] = 0x5f000000;
#endif
#if LJ_TARGET_PPC
  J->k32[LJ_K32_2P52_2P31] = 0x59800004;
  J->k32[LJ_K32_2P52] = 0x59800000;
#endif
#if LJ_TARGET_PPC
  J->k32[LJ_K32_2P31] = 0x4f000000;
#endif

#if LJ_TARGET_PPC || LJ_TARGET_MIPS32
  J->k32[LJ_K32_VM_EXIT_HANDLER] = (uintptr_t)(void *)lj_vm_exit_handler;
  J->k32[LJ_K32_VM_EXIT_INTERP] = (uintptr_t)(void *)lj_vm_exit_interp;
#endif
#if LJ_TARGET_ARM64 || LJ_TARGET_MIPS64
  J->k64[LJ_K64_VM_EXIT_HANDLER].u64 = (uintptr_t)lj_ptr_sign((void *)lj_vm_exit_handler, 0);
  J->k64[LJ_K64_VM_EXIT_INTERP].u64 = (uintptr_t)lj_ptr_sign((void *)lj_vm_exit_interp, 0);
#endif
}

static void trace_terminal_pin_preflight(global_State *g)
{
  jit_State *J = G2J(g);
  TraceVec *tv = tracevec_acq(J);
  GCtrace *T;
  TraceNo i, sizetrace = trace_sizetrace_acq(J);
#if LJ_TARGET_ARM64
  if (J->arm64_side_parent.body != NULL) {
    lj_assertG(0, "ARM64 side-parent certificate survived terminal release");
    abort();
  }
#endif
#if LJ_TARGET_ARM64 && defined(LUAJIT_USE_GDBJIT)
  if (J->gdbjit_pending_abort != NULL) {
    lj_assertG(0, "GDBJIT preparation survived terminal release");
    abort();
  }
#endif
  if (J->curfinal && trace_native_pins_acq(J->curfinal) != 0) {
    lj_assertG(0, "unfinished recorder body pinned at VM close");
    abort();
  }
  if (tv) {
    for (i = 1; i < sizetrace; i++) {
      T = traceref_safe(J, i);
      if (T && trace_native_pins_acq(T) != 0) {
	lj_assertG(0, "trace slot retains native execution pin at VM close");
	abort();
      }
    }
  }
  for (T = trace_retired_head_acq(J); T != NULL;
       T = trace_retired_next_acq(T)) {
    if (LJ_UNLIKELY(!lj_gc2_mem_registered(g, T))) {
      lj_assertG(0, "invalid retired trace during terminal pin preflight");
      abort();
    }
    if (trace_retired_unpublished_acq(T) &&
	LJ_UNLIKELY(!trace_unpublished_scratch_valid(T))) {
      lj_assertG(0, "invalid unpublished trace during terminal preflight");
      abort();
    }
    if (trace_native_pins_acq(T) != 0) {
      lj_assertG(0, "retired trace retains native execution pin at VM close");
      abort();
    }
  }
}

/* Free everything associated with the JIT compiler state. */
void lj_trace_freestate(global_State *g)
{
  jit_State *J = G2J(g);
  if (LJ_UNLIKELY(jit_owner_word_acq(g) != jit_owner_pack(0, 0))) {
    lj_assertG(0, "JIT owner word remained reserved at VM close");
    abort();
  }
  if (LJ_UNLIKELY(!lj_jit_trace_stream_idle(g))) {
    lj_assertG(0, "JIT TRACE stream remained live at VM close");
    abort();
  }
  /* Main-TG teardown may bypass lj_tg_fini() for the embedded arena path.
  ** Close and free retained raw views while trace slots are still available,
  ** and fail before trace retirement could invalidate a leaked source pin. */
  if (g->main_tg && !lj_jit_event_sessions_fini(g, g->main_tg)) {
    lj_assertG(0, "JIT event session remained live at VM close");
    abort();
  }
  /* Fail before buffers or the active vector disappear. A live native frame is
  ** a universe-lifetime violation, not terminal garbage to repair by force. */
  trace_terminal_pin_preflight(g);
#ifdef LUA_USE_ASSERT
  {  /* Live slots are gone. Reserved retired slots may still name bodies until
      ** the active vector is freed below and the retire list drains. */
    ptrdiff_t i;
    ptrdiff_t sizetrace = (ptrdiff_t)trace_sizetrace_acq(J);
    for (i = 1; i < sizetrace; i++) {
      GCtrace *T = traceref_safe(J, (TraceNo)i);
      lj_assertG(i == (ptrdiff_t)J->cur.traceno || T == NULL ||
		 (trace_traceno_acq(T) == 0 &&
		  la_load64_acq(&T->retire_epoch) != 0 &&
		  trace_retired_link_listed_acq(T)),
		 "live trace remained at VM close");
    }
  }
#endif
#if LJ_TARGET_ARM64
  lj_mem_freevec(g, J->arm64_side_ancestry, J->arm64_side_ancestry_size,
    LJArm64SideAncestor);
#endif
  lj_mem_freevec(g, J->snapmapbuf, J->sizesnapmap, SnapEntry);
  lj_mem_freevec(g, J->snapbuf, J->sizesnap, SnapShot);
  if (J->irbuf)
    lj_mem_freevec(g, J->irbuf + J->irbotlim, J->irtoplim - J->irbotlim, IRIns);
  {
    TraceVec *tv = tracevec_acq(J);
    if (tv) {
      trace_sizetrace_rel(J, 0);
      tracevec_rel(J, NULL);
      tracevec_free(g, tv);
    }
  }
  lj_trace_freeretired(g);
  lj_mcode_freeall(g);
}

/* -- Penalties and blacklisting ------------------------------------------ */

/* Blacklist a bytecode instruction. */
static void blacklist_pc(GCproto *pt, BCIns *pc)
{
  BCIns ins = (BCIns)la_load32_acq((const uint32_t *)pc);
  BCOp op = bc_op(ins);
  if (op == BC_ITERN || op == BC_ITERC) {
    BCIns *bc = proto_bc(pt);
    int target_generic = op == BC_ITERC;
    if (pc < bc || pc >= bc + pt->sizebc - 1)
      return;
    if (!target_generic) {
      BCIns desired = ins;
      setbc_op(&desired, BC_ITERC);
      target_generic = bc_publish_cas(pc, (uint32_t *)&ins, desired) ||
		       bc_op(ins) == BC_ITERC;
    }
    if (target_generic) {
      BCIns iterl = (BCIns)la_load32_acq((const uint32_t *)(pc + 1));
      BCOp iop = bc_op(iterl);
      BCPos pcpos = proto_bcpos(pt, pc);
      int32_t guardpos;
      if (iop == BC_JITERL)
	iterl = proto_jit_startins_acq(pt, pc + 1);
      iop = bc_op(iterl);
      /* ITERL branches to the first loop-body instruction. ISNEXT is the
      ** immediately preceding guard, so step back one word from that target. */
      guardpos = (int32_t)pcpos + 1 + (int32_t)bc_j(iterl);
      if ((iop == BC_ITERL || iop == BC_IITERL) &&
	  bc_a(iterl) == bc_a(ins) && guardpos >= 0 &&
	  (uint32_t)guardpos < pt->sizebc) {
	BCIns *guardpc = &bc[guardpos];
	BCIns guard =
	  (BCIns)la_load32_acq((const uint32_t *)guardpc);
	if (bc_op(guard) == BC_ISNEXT && bc_a(guard) == bc_a(ins) &&
	    (int64_t)guardpos + 1 + (int64_t)bc_j(guard) ==
	      (int64_t)pcpos)
	  (void)bc_publish_op_cas(guardpc, (uint32_t *)&guard, BC_JMP);
      }
    }
  } else if (op == BC_FORL || op == BC_ITERL || op == BC_LOOP ||
	     op == BC_FUNCF) {
    BCOp disabled = (BCOp)((int)op + (int)BC_ILOOP - (int)BC_LOOP);
    if (bc_publish_op_cas(pc, (uint32_t *)&ins, disabled))
      (void)la_or32_acqrel(&pt->jit_control, PROTO_ILOOP);
  }
}

/* Penalize a bytecode instruction. */
static void penalty_pc(jit_State *J, GCproto *pt, BCIns *pc, TraceError e)
{
  lua_State *owner_L = jit_owner_l_acq(J);
  TGState *owner_tg = hotcount_ownertg(J2G(J), owner_L);
  uint32_t i, val = PENALTY_MIN;
  for (i = 0; i < PENALTY_SLOTS; i++)
    if (mref(J->penalty[i].pc, const BCIns) == pc) {  /* Cache slot found? */
      /* First try to bump its hotcount several times. */
      val = ((uint32_t)J->penalty[i].val << 1) +
	    (owner_tg ?
	     (lj_prng_u64(&owner_tg->prng) & ((1u<<PENALTY_RNDBITS)-1)) : 0);
      if (val > PENALTY_MAX) {
	blacklist_pc(pt, pc);  /* Blacklist it, if that didn't help. */
	return;
      }
      goto setpenalty;
    }
  /* Assign a new penalty cache slot. */
  i = J->penaltyslot;
  J->penaltyslot = (J->penaltyslot + 1) & (PENALTY_SLOTS-1);
  setmref(J->penalty[i].pc, pc);
setpenalty:
  J->penalty[i].val = (uint16_t)val;
  J->penalty[i].reason = e;
  (void)hotcount_setl(J2G(J), owner_L, pc+1, val);
}

static void trace_mark_active_startpt(jit_State *J)
{
  global_State *g;
  GCobj *o;
  if (!J || !J->L || !J->pt || !checkptrGC(J->pt) ||
      J->pt->gct != ~LJ_TPROTO)
    return;
  g = J2G(J);
  o = obj2gco(J->pt);
  /*
  ** The recorder starts with only J->pt; J->cur.startpt is published later after
  ** trace-number allocation. The start prototype is already a semantic root in
  ** that setup window, and remains one until recording publishes or aborts.
  */
  if (gc2_phase_acq(g) != LJ_GC2_IDLE)
    (void)lj_gc2_trace_sweep_root(g, o);
  lj_gc2_barrier_marked_proto(J->L, J->pt);
}

/* -- Trace compiler state machine ---------------------------------------- */

/* Validate one complete root-start generation captured under the JIT token.
** Stitched CALL/ITERC roots carry their parent trace in exitno; an ordinary
** hot root or down-recursion root must use one of the unpatched start opcodes.
*/
static int trace_root_startins_valid(BCIns ins, ExitNo exitno)
{
#if LJ_TARGET_ARM64
  /* ARM64 admits ordinary BC_LOOP, separately gated integer BC_FORL roots,
  ** and the separately gated fixed-function root surface. This also rejects
  ** down-recursion and stitched roots which reach trace_start() without
  ** passing through lj_trace_hot(). */
  return exitno == 0 &&
         (bc_op(ins) == BC_LOOP ||
          (bc_op(ins) == BC_ITERL && !LJ_ARM64_JIT_ITERL_RECORDER_FAIL_CLOSED) ||
          (bc_op(ins) == BC_FORL &&
           !LJ_ARM64_JIT_FORL_RECORDER_FAIL_CLOSED) ||
          (bc_op(ins) == BC_FUNCF &&
           !LJ_ARM64_JIT_FUNCF_RECORDER_FAIL_CLOSED));
#else
  if (exitno != 0) {
    BCOp op = bc_op(ins);
    return op == BC_CALLM || op == BC_CALL || op == BC_ITERC;
  }
  switch (bc_op(ins)) {
  case BC_FORL:
  case BC_ITERL:
  case BC_ITERN:
  case BC_LOOP:
  case BC_FUNCF:
  case BC_RET:
  case BC_RET0:
  case BC_RET1:
    return 1;
  default:
    return 0;
  }
#endif
}

/* Capture the fixed ISNEXT ... ITERN ITERL tuple before callbacks. A peer may
** independently despecialize ITERN, so recheck the two words which define the
** root after validating the immutable branch geometry. */
static int trace_root_itern_tuple(GCproto *pt, const BCIns *pc,
				  BCIns startins, BCIns *iterlp)
{
  const BCIns *bc;
  BCIns iterl, guard;
  BCPos pcpos;
  int64_t bodypos, guardpos, targetpos;
  if (!pt || !pc || !iterlp || pt->sizebc < 2)
    return 0;
  bc = proto_bc(pt);
  if (pc < bc || pc >= bc + pt->sizebc - 1)
    return 0;
  pcpos = proto_bcpos(pt, pc);
  iterl = (BCIns)la_load32_acq((const uint32_t *)&pc[1]);
  if (bc_op(iterl) != BC_ITERL || bc_a(iterl) != bc_a(startins))
    return 0;
  bodypos = (int64_t)pcpos + 2 + (int64_t)bc_j(iterl);
  guardpos = bodypos - 1;
  if (guardpos < 0 || bodypos < 0 || bodypos > (int64_t)pcpos ||
      bodypos >= (int64_t)pt->sizebc)
    return 0;
  guard = (BCIns)la_load32_acq(
    (const uint32_t *)&bc[(BCPos)guardpos]);
  targetpos = guardpos + 1 + (int64_t)bc_j(guard);
  if (bc_op(guard) != BC_ISNEXT || bc_a(guard) != bc_a(startins) ||
      targetpos != (int64_t)pcpos)
    return 0;
  if ((BCIns)la_load32_acq((const uint32_t *)pc) != startins ||
      (BCIns)la_load32_acq((const uint32_t *)&pc[1]) != iterl)
    return 0;
  *iterlp = iterl;
  return 1;
}

#if LJ_TARGET_ARM64
/* Validate the paired FORI/FORL generation before rec_setup_root() follows
** the negative FORL displacement. FORI remains deliberately unpatched for
** lockless ARM64 publication, so both words can be rechecked exactly. */
static int trace_root_forl_tuple(GCproto *pt, const BCIns *pc,
	BCIns startins)
{
  const BCIns *bc;
  BCPos pcpos;
  int64_t bodypos, foripos, exitpos;
  BCIns fori;
  BCReg ra;
  if (!pt || !pc || bc_op(startins) != BC_FORL || pt->sizebc == 0)
    return 0;
  bc = proto_bc(pt);
  if (!trace_pc_in_proto_range(pc, bc, pt->sizebc))
    return 0;
  pcpos = proto_bcpos(pt, pc);
  bodypos = (int64_t)pcpos+1+(int64_t)bc_j(startins);
  foripos = bodypos-1;
  ra = bc_a(startins);
  if (bc_j(startins) >= 0 || bodypos <= 0 ||
      bodypos > (int64_t)pcpos || foripos < 0 ||
      foripos >= (int64_t)pt->sizebc ||
      (MSize)ra+FORL_EXT >= (MSize)pt->framesize)
    return 0;
  fori = (BCIns)la_load32_acq((const uint32_t *)&bc[(BCPos)foripos]);
  exitpos = foripos+1+(int64_t)bc_j(fori);
  if (bc_op(fori) != BC_FORI || bc_a(fori) != ra || bc_j(fori) <= 0 ||
      exitpos != (int64_t)pcpos+1)
    return 0;
  return (BCIns)la_load32_acq((const uint32_t *)pc) == startins &&
         (BCIns)la_load32_acq((const uint32_t *)&bc[(BCPos)foripos]) == fori;
}

/* Admit a fixed function only when its bytecode is a bounded scalar program.
** The recorder and allocator validators independently prove the resulting IR
** and snapshot dataflow; this check binds the admitted trace to one bytecode
** generation and rejects effects before recording starts. */
static int trace_root_funcf_shape(GCproto *pt, const BCIns *pc,
	BCIns startins)
{
	if (!pt || !pc || pc != proto_bc(pt) ||
	    (proto_flags_acq(pt) & PROTO_VARARG) != 0)
	  return 0;
	return lj_asm_arm64_funcf_bytecode(pt, startins, startins, 1);
}

static int trace_root_arm64_generation_valid(GCproto *pt, const BCIns *pc,
	BCIns startins)
{
  BCOp op = bc_op(startins);
  if (op == BC_LOOP)
    return 1;
  if (op == BC_ITERL) {
    LJArm64IteratorSource source;
    return !LJ_ARM64_JIT_ITERL_RECORDER_FAIL_CLOSED &&
      lj_asm_arm64_iterl_tuple(pt, pc, startins, startins, 1, &source);
  }
  if (op == BC_FORL)
    return !LJ_ARM64_JIT_FORL_RECORDER_FAIL_CLOSED &&
	   trace_root_forl_tuple(pt, pc, startins);
  if (op == BC_FUNCF)
    return !LJ_ARM64_JIT_FUNCF_RECORDER_FAIL_CLOSED &&
	   trace_root_funcf_shape(pt, pc, startins);
  return 0;
}
#endif

typedef enum TraceStartResult {
  TRACE_START_RESULT_ACTIVE = 0,
  TRACE_START_RESULT_IDLE,
  TRACE_START_RESULT_FLUSH_ALL,
  TRACE_START_RESULT_PARKED
} TraceStartResult;

#define TRACE_HOT_GC_RETRY	16

/* Start tracing. Terminal work is returned to trace_state(), which first
** publishes IDLE and releases the recorder token before dispatch repair or a
** full flush. */
static TraceStartResult trace_start(jit_State *J)
{
  TraceNo traceno;
  uint32_t gc2phase = gc2_phase_acq(J2G(J));
  BCIns root_startins = 0;
  BCIns root_iterl = 0;

  lj_assertJ(lj_jit_token_held(J),
	     "trace start without recorder-token ownership");
#if LJ_TARGET_ARM64 && defined(LUAJIT_USE_GDBJIT)
  if (LJ_UNLIKELY(J->gdbjit_pending_abort != NULL)) {
    lj_assertJ(0, "trace start retained a GDBJIT preparation");
    abort();
  }
#endif
#if LJ_TARGET_ARM64
  /* Every fresh recorder setup starts without a prior ASM attempt's private
  ** parent identity. Future side admission must capture again after setup. */
  lj_trace_arm64_side_parent_clear(J);
#endif
  J->root_startins_pending = 0;

  /* The TRACE-start callback may execute this prototype and mutate shared
  ** bytecode before recorder setup. Capture one whole generation now and use
  ** it through setup; a later final patch CAS either publishes this trace or
  ** retires it. A transition which already won simply cancels this attempt. */
  if (J->parent == 0) {
    root_startins =
      (BCIns)la_load32_acq((const uint32_t *)J->pc);
    if (!trace_root_startins_valid(root_startins, J->exitno))
      return TRACE_START_RESULT_IDLE;
#if LJ_TARGET_ARM64
    if (bc_op(root_startins) == BC_FORL &&
	!trace_root_forl_tuple(J->pt, J->pc, root_startins))
      return TRACE_START_RESULT_IDLE;
#endif
    if (bc_op(root_startins) == BC_ITERN &&
	!trace_root_itern_tuple(J->pt, J->pc, root_startins, &root_iterl))
      return TRACE_START_RESULT_IDLE;
  }

  /* Cooperative MARK admits recording only after activation installed black
  ** allocation and mutation barriers on every TG. A root-snapshot close
  ** asynchronously aborts any still-active recorder and reopens the mark round;
  ** token-private J->cur construction edges are never a persistent certificate.
  ** SWEEP still rejects recording: J->cur KGC/snapshot construction edges are
  ** intentionally NOBARRIER, so a post-bridge recorder would need its own
  ** sweep-rescue publication before physical reclaim could remain concurrent.
  ** Published native traces still execute during READY SWEEP; the short
  ** hotcount retry below lets compilation resume naturally in IDLE.
  */
  if (gc2phase != LJ_GC2_IDLE &&
      !(gc2phase == LJ_GC2_MARK && lj_gc2_jit_entry_open(J2G(J)))) {
    /* This is a transient collector gate, not a recorder penalty. Leaving the
    ** ordinary full hotloop reset in place can consume every hot event while a
    ** peer-owned MARK/WEAK cycle is active, so a finite loop never records even
    ** after GC2 returns to IDLE. Keep a root edge on a short retry backoff; the
    ** token acquisition remains a bounded try and trace_start() still refuses
    ** to publish anything until the phase is safe. */
    if (J->parent == 0 && J->pc != NULL)
      (void)hotcount_setl(J2G(J), jit_owner_l_acq(J), J->pc+1,
                         TRACE_HOT_GC_RETRY);
    return TRACE_START_RESULT_IDLE;
  }
  trace_mark_active_startpt(J);
  if (proto_jit_disabled_acq(J->pt)) {
    if (J->parent == 0 && J->exitno == 0) {
      /* Lazy bytecode patching to disable hotcount events. */
      BCOp op = bc_op(root_startins);
      if (op == BC_FORL || op == BC_ITERL || op == BC_LOOP ||
	  op == BC_FUNCF) {
	BCIns expected = root_startins;
	BCOp disabled =
	  (BCOp)((int)op + (int)BC_ILOOP - (int)BC_LOOP);
	/* Advertise a possible patch before installing it. Order the
	** completed instruction against jit.on's fetch-and on the same
	** control word. Either its scan sees the patch or we undo it here. */
	if ((la_or32_acqrel(&J->pt->jit_control, PROTO_ILOOP) & PROTO_NOJIT) &&
	    bc_publish_op_cas(J->pc, &expected, disabled) &&
	    !(la_or32_acqrel(&J->pt->jit_control, 0) & PROTO_NOJIT)) {
	  setbc_op(&expected, disabled);
	  (void)bc_publish_cas(J->pc, &expected, root_startins);
	}
      }
    }
    return TRACE_START_RESULT_IDLE;  /* Silently ignored. */
  }

#if LJ_TARGET_ARM64
  /* Keep the existing lazy NOJIT bytecode patch ahead of the ARM64 root
  ** capability gate. A disabled FUNCF still reaches its hot opcode once,
  ** and the VM has already decremented the shared bucket before trace_start. */
  if (J->parent == 0 &&
      !trace_root_arm64_generation_valid(J->pt, J->pc, root_startins))
    return TRACE_START_RESULT_IDLE;
#endif

  /* Get a new trace number. */
  traceno = trace_findfree(J);
  if (LJ_UNLIKELY(traceno == 0)) {  /* No free trace? */
    lj_assertJ((hookmask_load(J2G(J)) & HOOK_GC) == 0,
	       "recorder called from GC hook");
    return TRACE_START_RESULT_FLUSH_ALL;  /* Silently ignored. */
  }
  traceslot_pending(J, traceno);

  /* Setup enough of the current trace to be able to send the vmevent. */
  memset(&J->cur, 0, sizeof(GCtrace));
  J->cur.traceno = traceno;
  J->cur.nins = J->cur.nk = REF_BASE;
  J->cur.ir = J->irbuf;
  J->cur.snap = J->snapbuf;
  J->cur.snapmap = J->snapmapbuf;
  if (J->parent == 0)
    J->cur.startins = root_startins;
  J->mergesnap = 0;
  J->needsnap = 0;
  J->bcskip = 0;
  J->guardemit.irt = 0;
  J->postproc = LJ_POST_NONE;
  lj_resetsplit(J);
  J->retryrec = 0;
  J->ktrace = 0;
  trace_startpt_rel(&J->cur, J->pt);
  trace_mark_active_startpt(J);

  lj_vmevent_send_l_(J->L, TRACE,
    TGState *event_tg = L2TG(V);
    TValue savetv = event_tg->tmptv;
    TValue savetv2 = event_tg->tmptv2;
    TValue savetv3 = event_tg->tmptv3;
    TraceNo parent = J->parent;
    ExitNo exitno = J->exitno;
    setstrV(V, V->top++, lj_str_newlit(V, "start"));
    setintV(V->top++, traceno);
    setfuncV(V, V->top++, J->fn);
    setintV(V->top++, proto_bcpos(J->pt, J->pc));
    if (J->parent) {
      setintV(V->top++, J->parent);
      setintV(V->top++, J->exitno);
    } else {
      BCOp op = bc_op(J->cur.startins);
      if (op == BC_CALLM || op == BC_CALL || op == BC_ITERC) {
	setintV(V->top++, J->exitno);  /* Parent of stitched trace. */
	setintV(V->top++, -1);
      }
    }
    trace_event_park_begin(V);
  ,
    if (trace_event_park_end())
      return TRACE_START_RESULT_PARKED;
    event_tg->tmptv = savetv;
    event_tg->tmptv2 = savetv2;
    event_tg->tmptv3 = savetv3;
    J->parent = parent;
    J->exitno = exitno;
  );
  lj_record_setup(J, root_iterl);
  return TRACE_START_RESULT_ACTIVE;
}

/* Admit the exact bodies needed for a side/stitch publication. This lookup is
** still speculative: neither mcode nor the final trace has been committed.
** Once a runnable slot is validated, the already-held recorder token excludes
** its peer retirement claim, slot teardown and physical destruction until the
** link publication below completes. The remaining publication core cannot
** retire trace graphs or call arbitrary Lua; optional debug allocation/I/O
** follows the link so same-owner GC assistance cannot retire an admitted parent
** early. A paused unrelated reclaimer may own metadata SMR while being unable
** to retire these token-retained bodies, so do not reacquire it after save.
** Nor may the reader span native sync, optional debugger allocation, perf-map
** I/O, or the eventual user event callback.
*/
static void trace_stop_admit(jit_State *J, TraceNo parentno, TraceNo rootno,
			     ExitNo exitno, GCtrace **parentp, GCtrace **rootp)
{
  global_State *g = J2G(J);
  GCtrace *parent, *root = NULL;
  int valid;
  lj_assertJ(lj_jit_token_held(J),
	     "trace publication without recorder-token ownership");
  if (LJ_UNLIKELY(!lj_gc2_smr_read_try(g)))
    lj_trace_err(J, LJ_TRERR_RETRY);
  parent = traceref_safe(J, parentno);
  valid = trace_runnable_acq(parent, parentno);
  if (rootno != 0) {
    root = traceref_safe(J, rootno);
    valid = valid && trace_runnable_acq(root, rootno) &&
      exitno < trace_nsnap_acq(parent) && trace_snap_acq(parent) != NULL &&
      trace_exittab_acq(parent) != NULL;
  }
  if (valid) {
    *parentp = parent;
    *rootp = root;
  }
  lj_gc2_smr_read_leave(g);
  if (LJ_UNLIKELY(!valid))
    lj_trace_err(J, LJ_TRERR_RETRY);
}

#define TRACE_STOP_PARKED (-1)

#if LJ_DISPATCH_TG_ONLY
/* Keep the cold prototype available through protection changes and the
** native instruction sync. The CAS after those actions orders the actual
** publication against a token-free jit.off on the same prototype. */
static void trace_commit_first_root(jit_State *J, GCproto *pt)
{
  LJMCodeCommitPlan plan;
  uint32_t old;
  if (LJ_UNLIKELY(!lj_mcode_commit_prepare(J, J->cur.mcode, &plan))) {
    lj_assertJ(0, "invalid mcode commit reservation");
    abort();
  }
  lj_mcode_sync_core(J);
  if (!(jit_flags_acq(J) & JIT_F_ON) ||
      lj_trace_state_aborted(lj_trace_state_load(J)))
    lj_trace_err(J, LJ_TRERR_RETRY);
  trace_test_stop_checkpoint(J, 5);  /* Before first-root publication claim. */
  old = proto_jit_control_acq(pt);
  if ((old & (PROTO_NOJIT|PROTO_TRACE_MASK|PROTO_TRACE_PUBLISHING)) ||
      !la_cas32(&pt->jit_control, &old, old | PROTO_TRACE_PUBLISHING,
		LA_ACQ_REL, LA_ACQ))
    lj_trace_err(J, LJ_TRERR_RETRY);
  /* The token excludes retirement and the claim is visible until the anchor
  ** is published. Everything up to that publication is nonthrowing. */
  lj_mcode_commit_publish(J, &plan);
}
#endif

/* Stop tracing. Return the GC pressure hint or TRACE_STOP_PARKED. */
static int trace_stop(jit_State *J)
{
  BCIns *pc = mref(J->cur.startpc, BCIns);
  BCOp op = bc_op(J->cur.startins);
  GCproto *pt = trace_startpt_acq(&J->cur);
  TraceNo traceno = J->cur.traceno;
  TraceNo parentno = 0, rootno = 0;
  ExitNo exitno = J->exitno;
  GCtrace *T = J->curfinal;
  BCIns *patchpc = NULL;
  BCIns patchins = 0;
  GCtrace *parent = NULL;
  GCtrace *root = NULL;
  SnapShot *snap = NULL;
  MSize topslot;
  int addroot = 0;
  int root_patch_lost = 0;

#if LJ_TARGET_ARM64
  /* Every ARM64 side must either own the exact first-child certificate and its
  ** finite transaction or abort before publication. The generic side path has
  ** blocking SMR and non-transactional topology stores and is unreachable. */
  if (op == BC_JMP) {
    if (trace_arm64_first_side_publish_enabled(J)) {
      int sr = trace_stop_arm64_first_side(J);

      return sr;
    }
    lj_trace_err(J, LJ_TRERR_RETRY);
  }
#endif

  trace_test_stop_checkpoint(J, 1);  /* Before speculative parent admission. */
  switch (op) {
  case BC_FORL:
    /* The matching FORI is patched after trace publication. */
    /* fallthrough */
  case BC_LOOP:
  case BC_ITERL:
  case BC_FUNCF:
    patchpc = pc;
    patchins = BCINS_AD((int)op+(int)BC_JLOOP-(int)BC_LOOP,
			bc_a(J->cur.startins), traceno);
  addroot:
    J->cur.nextroot = (TraceNo1)proto_trace_acq(pt);
    addroot = 1;
    break;
  case BC_ITERN:
  case BC_RET:
  case BC_RET0:
  case BC_RET1:
    patchpc = pc;
    patchins = BCINS_AD(BC_JLOOP, J->cur.snap[0].nslots, traceno);
    goto addroot;
  case BC_JMP:
    parentno = J->parent;
    rootno = J->cur.root;
    lj_assertJ(parentno != 0 && rootno != 0, "not a side trace");
    trace_stop_admit(J, parentno, rootno, exitno, &parent, &root);
    /* Avoid compiling a side trace twice (stack resizing uses parent exit). */
    J->cur.nextside = (TraceNo1)trace_nextside_acq(root);
    break;
  case BC_CALLM:
  case BC_CALL:
  case BC_ITERC:
    parentno = (TraceNo)J->exitno;
    trace_stop_admit(J, parentno, 0, exitno, &parent, &root);
    break;
  default:
    lj_assertJ(0, "bad stop bytecode %d", op);
    break;
  }

  trace_test_stop_checkpoint(J, 2);  /* Admission transferred to token lifetime. */
#if LJ_DISPATCH_TG_ONLY
  /* A controller can disable the engine during parent admission. Honor
  ** the abort up to the last reversible point. A later disable leaves
  ** committed traces intact, including the publication suffix below. */
  if (!(jit_flags_acq(J) & JIT_F_ON) ||
      lj_trace_state_aborted(lj_trace_state_load(J)))
    lj_trace_err(J, LJ_TRERR_RETRY);
  if (addroot && J->cur.nextroot == 0)
    trace_commit_first_root(J, pt);
  else
#endif
  /* Commit and publish the final trace before enabling bytecode/exits. */
  {
    lj_mcode_commit(J, J->cur.mcode);
    lj_mcode_sync_core(J);
  }
  J->postproc = LJ_POST_NONE;
  trace_save(J, T);
  trace_test_stop_checkpoint(J, 3);  /* Before the runnable parent link. */

  switch (op) {
  case BC_FORL:
    /* Leave FORI unpatched. JFORL carries the trace number by itself; avoiding
    ** the paired JFORI/JFORL publication race preserves numeric-for semantics
    ** when another TG is currently executing the first-iteration opcode.
    */
    /* fallthrough */
  case BC_LOOP:
  case BC_ITERL:
  case BC_FUNCF:
  case BC_ITERN:
  case BC_RET:
  case BC_RET0:
  case BC_RET1:
    if (addroot)
      proto_trace_rel(pt, traceno);
    if (patchpc) {
      /* Publish a prototype-owned immutable recovery copy before replacing the
      ** opcode. It survives trace-slot/mcode retirement, so a gate-denied VM
      ** can interpret RET/ITERN/FORL/ITERL without touching exclusive SMR state
      ** or waiting for the IDLE retire owner. */
      proto_jit_startins_rel(pt, patchpc, J->cur.startins);
      /* Root publication and VM/blacklist despecialization are competing
      ** terminal transitions from this exact original generation. Never
      ** overwrite ILOOP/IITERL/IFUNCF, or ISNEXT's terminal ITERC, with a
      ** trace compiled for the superseded instruction. The VM wrapper is also
      ** the deterministic collision point used by the regression fixture. */
      {
	BCIns observed = lj_bc_publish_cas_vm(patchpc, J->cur.startins,
					    patchins);
	root_patch_lost = observed != patchins;
	if (LJ_UNLIKELY(root_patch_lost)) {
	  /* Publish the exact reserved-slot cleanup request before optional
	  ** metadata or Lua can reenter. This newly committed body has never
	  ** enabled entry, and this uninterrupted recorder token excludes peer
	  ** retirement until the descriptor is visible. IDLE/MARK recording
	  ** and current-trace root retry exclude sweep before publication;
	  ** future root scans preserve pending slots until ordinary retirement
	  ** transfers ownership to the existing epoch/list protocol. */
	  (void)la_or8_acqrel(&T->unused1,
	    TRACE_ENTRY_INVALIDATED|TRACE_RETIRE_PENDING);
	}
      }
    }
    break;
  case BC_JMP:
    /* Exact admitted bodies remain live under this unchanged recorder token. */
    lj_assertJ(lj_jit_token_held(J), "side publication lost recorder token");
    snap = &trace_snap_acq(parent)[exitno];
    topslot = trace_topslot_acq(T);
    if (topslot > snap_topslot_acq(snap)) snap_topslot_rel(snap, topslot);
    trace_nchild_inc_acqrel(root);
    trace_nextside_rel(root, traceno);
    snap_count_rel(snap, SNAPCOUNT_DONE);
    /*
    ** The parent exit target is the runnable side-trace gate. Publish it only
    ** after the parent/root metadata above can be observed by other threads.
    */
#if LJ_TARGET_ARM64 && LJ_ARM64_JIT_EXIT_TARGET_SLOTS
    trace_exittarget_arm64_rel(J2G(J), parent, exitno, trace_mcode_acq(T));
#else
    trace_exittarget_rel(parent, exitno, trace_mcode_acq(T));
#endif
    break;
  case BC_CALLM:
  case BC_CALL:
  case BC_ITERC:
    lj_assertJ(lj_jit_token_held(J), "stitch publication lost recorder token");
    trace_link_rel(parent, traceno);
    break;
  default:
    break;
  }

  /* Optional metadata can allocate, assist GC or cross a native boundary.
  ** Finish every exact parent/root use before this possible same-owner
  ** retirement/reentry, while preserving metadata-before-event ordering. */
  trace_test_stop_checkpoint(J, 4);
  lj_gdbjit_addtrace(J, T);
#ifdef LUAJIT_USE_PERFTOOLS
  perftools_addtrace(J, T);
#endif

  if (LJ_UNLIKELY(root_patch_lost)) {
    /* Keep ordinary abort inspection while the recorder is active. Cleanup is
    ** already a durable reserved-slot request, so this callback may flush,
    ** collect or reuse the number without any later raw T access here. */
    lj_vmevent_send_l_(J->L, TRACE,
      setstrV(V, V->top++, lj_str_newlit(V, "abort"));
      setintV(V->top++, traceno);
      setfuncV(V, V->top++, J->fn);
      setintV(V->top++, proto_bcpos(pt, pc));
      setintV(V->top++, LJ_TRERR_RETRY);
      setnilV(V->top++);
      trace_event_park_begin(V);
    ,
      if (trace_event_park_end())
	return TRACE_STOP_PARKED;
    );
    return 0;
  }

  lj_vmevent_send_l_(J->L, TRACE,
    setstrV(V, V->top++, lj_str_newlit(V, "stop"));
    setintV(V->top++, traceno);
    setfuncV(V, V->top++, J->fn);
    trace_event_park_begin(V);
  ,
    if (trace_event_park_end())
      return TRACE_STOP_PARKED;
  );
  /* Count only completely published traces. The caller releases the recorder
  ** token before converting this hint into an ordinary GC2 cycle request. */
  if (++J->gc_pressure_traces >= TRACE_GC_PRESSURE_BATCH) {
    J->gc_pressure_traces = 0;
    /* Publication churn which continually reuses a small namespace is not
    ** heap pressure. Request only when the token-owned free cursor proves the
    ** live/reserved high-water has crossed this batch. */
    return J->freetrace > TRACE_GC_PRESSURE_BATCH;
  }
  return 0;
}

/* Start a new root trace for down-recursion. */
static TraceStartResult trace_downrec(jit_State *J)
{
  BCIns ins;
  /* Restart recording at the return instruction. */
  lj_assertJ(J->pt != NULL, "no active prototype");
  ins = (BCIns)la_load32_acq((const uint32_t *)J->pc);
  lj_assertJ(bc_isret(bc_op(ins)), "not at a return bytecode");
#if LJ_TARGET_ARM64
  /* Every down-recursion outcome ends the side attempt. Clear before the RETM
  ** early return or any root-selector repurpose. */
  trace_arm64_first_side_publish_test_cancel(J);
  lj_trace_arm64_side_parent_clear(J);
#endif
  if (bc_op(ins) == BC_RETM)
    return TRACE_START_RESULT_IDLE;  /* NYI: down-recursion with RETM. */
  J->parent = 0;
  J->exitno = 0;
  if (lj_trace_state_aborted(lj_trace_state_store_active(J, LJ_TRACE_RECORD)))
    return TRACE_START_RESULT_IDLE;
  return trace_start(J);
}

typedef enum TraceAbortResult {
  TRACE_ABORT_DONE = 0,
  TRACE_ABORT_RETRY,
  TRACE_ABORT_FLUSH_ALL,
  TRACE_ABORT_PARKED
} TraceAbortResult;

/* Abort tracing. Return any work which must run only after terminal recorder
** state has been published and the JIT token has been released. */
static TraceAbortResult trace_abort(jit_State *J)
{
  lua_State *L = J->L;
  TraceError e = LJ_TRERR_RECERR;
  TraceNo traceno;

#if LJ_TARGET_ARM64
  /* Close the exact ASM-attempt identity before mcode/scratch teardown. An
  ** MCODELM restart is a new attempt and must capture a fresh certificate. */
  lj_trace_arm64_side_parent_clear(J);
  memset(&J->arm64_child_return, 0, sizeof(J->arm64_child_return));
#endif
  J->postproc = LJ_POST_NONE;
  J->root_startins_pending = 0;
  lj_mcode_abort(J);
  if (J->curfinal) {
    GCtrace *scratch = J->curfinal;
    /* Close the token-private observation before publishing the raw retire
    ** descriptor. A pre-clear observer is covered by the retirement epoch. */
    J->curfinal = NULL;
    lj_trace_free_unpublished(J2G(J), scratch);
  }
  if (tvisnumber(L->top-1))
    e = (TraceError)numberVint(L->top-1);
  trace_test_note_abort_error(e);
  /* MCODELM retries rebuild per-trace exit stubs in a fresh mcode area. */
  trace_exittab_free(J2G(J), &J->cur, J->cur.nsnap);
  if (e == LJ_TRERR_MCODELM) {
    trace_test_note_mcode_retry();
    if (!lj_trace_state_aborted(
	  lj_trace_state_store_active(J, LJ_TRACE_ASM))) {
      L->top--;  /* Remove error object. */
      return TRACE_ABORT_RETRY;  /* Retry ASM with new MCode area. */
    }
    /* An asynchronous abort won before the restart. Continue through ordinary
    ** slot/error cleanup; publishing IDLE here would leak J->cur's reservation. */
    e = LJ_TRERR_RETRY;
    setintV(L->top-1, (int32_t)e);
  }
  /* A collector may abort before record_setup has bound the bytecode PC.
  ** Only a current, initialized attempt owns a hotcount or a self-link. */
  traceno = J->cur.traceno;
  if (traceno && mref(J->cur.startpc, BCIns) != NULL && J->parent == 0 &&
      !bc_isret(bc_op(J->cur.startins))) {
    if (J->exitno == 0) {
      BCIns *startpc = mref(J->cur.startpc, BCIns);
      if (e == LJ_TRERR_RETRY || e == LJ_TRERR_SMRRETRY)
	(void)hotcount_setl(J2G(J), jit_owner_l_acq(J), startpc+1, 1);
      else
	penalty_pc(J, trace_startpt_acq(&J->cur), startpc, e);
    } else if (e != LJ_TRERR_RETRY && e != LJ_TRERR_SMRRETRY) {
      TraceNo selflink = (TraceNo)J->exitno;
      GCtrace *T;
      /* Blacklisting is a retry-suppression optimization. Error cleanup still
      ** owns the recorder token, so it must not wait behind an exclusive body
      ** reclaimer which may need that token to finish. */
      if (lj_gc2_smr_read_try(J2G(J))) {
	T = traceref_safe(J, selflink);
	if (T && trace_traceno_acq(T) == selflink) {
	  trace_test_note_abort_selflink(selflink);
	  trace_link_rel(T, selflink);  /* Self-link is blacklisted. */
	}
	lj_gc2_smr_read_leave(J2G(J));
      }
    }
  }

  /* Is there anything to abort? */
  if (traceno) {
    J->cur.link = 0;
    J->cur.linktype = LJ_TRLINK_NONE;
    /* SMRRETRY is the exact fail-closed transition raised when trace-body SMR
    ** is already exclusively closed. The abort event is observational and
    ** arbitrary handler code can enter another reader while this callback
    ** still owns the recorder token, so only this collision path suppresses
    ** instrumentation. Ordinary RETRY remains API-visible. */
    if (e != LJ_TRERR_SMRRETRY) {
      lj_vmevent_send_l_(L, TRACE,
	cTValue *bot = tvref(L->stack)+LJ_FR2;
	cTValue *frame;
	const BCIns *pc;
	BCPos pos = 0;
	setstrV(V, V->top++, lj_str_newlit(V, "abort"));
	setintV(V->top++, traceno);
	/* Find original Lua function call to generate a better error message. */
	for (frame = L->base-1, pc = J->pc; ; frame = frame_prev(frame)) {
	  if (isluafunc(frame_func(frame))) {
	    pos = proto_bcpos(funcproto(frame_func(frame)), pc);
	    break;
	  } else if (frame_prev(frame) <= bot) {
	    break;
	  } else if (frame_iscont(frame)) {
	    pc = frame_contpc(frame) - 1;
	  } else {
	    pc = frame_pc(frame) - 1;
	  }
	}
	setfuncV(V, V->top++, frame_func(frame));
	setintV(V->top++, pos);
	copyTV(V, V->top++, restorestack(L, vmevtop)-1);
	copyTV(V, V->top++, &J->errinfo);
	trace_event_park_begin(V);
      ,
	if (trace_event_park_end()) {
	  L->top--;  /* Remove the recorder error after the callback unwinds. */
	  return TRACE_ABORT_PARKED;
	}
      );
    }
    /* Drop aborted trace after the optional vmevent (which may still access it). */
    traceslot_clear(J, traceno);
    if (traceno < J->freetrace)
      J->freetrace = traceno;
    J->cur.traceno = 0;
  }
  L->top--;  /* Remove error object */
  if (e == LJ_TRERR_DOWNREC) {
    TraceStartResult start_result = trace_downrec(J);
    if (start_result == TRACE_START_RESULT_PARKED)
      return TRACE_ABORT_PARKED;
    if (start_result == TRACE_START_RESULT_FLUSH_ALL)
      return TRACE_ABORT_FLUSH_ALL;
    if (start_result == TRACE_START_RESULT_ACTIVE &&
	lj_trace_state_load(J) != LJ_TRACE_IDLE)
      return TRACE_ABORT_RETRY;
    return TRACE_ABORT_DONE;
  } else if (e == LJ_TRERR_MCODEAL) {
    if (!J->mcarea) {  /* Disable JIT compiler if first mcode alloc fails. */
      jit_flags_setmask(J, JIT_F_ON, 0);
    }
    /* Full flush may cross a safepoint boundary and reacquire the recorder
    ** token. Defer it to trace_state() after terminal token release. */
    return TRACE_ABORT_FLUSH_ALL;
  }
  return TRACE_ABORT_DONE;
}

/* Perform pending re-patch of a bytecode instruction. */
static LJ_AINLINE void trace_pendpatch(jit_State *J, int force)
{
  if (LJ_UNLIKELY(J->patchpc)) {
    if (force || J->bcskip == 0) {
      BCIns patchins = J->patchins;
      BCOp op = bc_op(patchins);
      if (op == BC_JFORL || op == BC_JITERL || op == BC_JLOOP ||
	  op == BC_JFUNCF) {
	TraceNo traceno = bc_d(patchins);
	GCtrace *T;
	/* Re-patching is optional for correctness: on contention, retaining the
	** immutable original bytecode merely leaves this trace detached from its
	** root entry. Never loop on SMR here—the synchronous recorder-error path
	** still owns the JIT token and a peer reclaimer may be waiting for it. */
	if (lj_gc2_smr_read_try(J2G(J))) {
	  T = traceref_safe(J, traceno);
	  if (trace_runnable_acq(T, traceno)) {
	    BCIns expected = trace_startins_acq(T);
	    /* A failed ISNEXT may have terminally despecialized ITERN while the
	    ** recorder used a temporary original instruction. Never resurrect the
	    ** saved JLOOP over that newer ITERC generation. */
	    (void)bc_publish_cas(J->patchpc, (uint32_t *)&expected, patchins);
	  }
	  lj_gc2_smr_read_leave(J2G(J));
	}
      } else {
	bc_publish(J->patchpc, patchins);
      }
      J->patchpc = NULL;
    } else {
      J->bcskip = 0;
    }
  }
}

/* Publish terminal recorder state before any operation which may itself need
** the JIT token or enter a safepoint/dispatch refresh. The release helper also
** clears jit_owner_l while IDLE, so ordinary dispatch rebuilding cannot expose
** a stale detachable owner. */
static void trace_terminal_release(lua_State *L, jit_State *J)
{
  global_State *g = J2G(J);
  TGState *tg = L ? L2TG(L) : NULL;
#if LJ_HASJIT_FFI_CALLXS
  J->pending_cdata_call_pc = NULL;
  J->pending_cdata_call_pt = NULL;
  J->pending_cdata_call_target = 0;
  J->pending_cdata_call_func = 0;
  J->pending_cdata_call_kind = JIT_CDATA_CALL_NONE;
#endif
#if LJ_TARGET_ARM64 && defined(LUAJIT_USE_GDBJIT)
  GDBJITPrepared *gdbjit_pending_abort = J->gdbjit_pending_abort;
  /* Detach token-private ownership before IDLE exposes J to a new recorder. */
  J->gdbjit_pending_abort = NULL;
#endif
#if LJ_TARGET_ARM64
  /* A completed first-side transaction moved its one-shot seam to DONE.
  ** Every other terminal path converts a retained ACTIVE claim to ABORTED. */
  trace_arm64_first_side_publish_test_cancel(J);
  memset(&J->arm64_child_return, 0, sizeof(J->arm64_child_return));
  /* Successful/abort transactions must close their exact identity before the
  ** generic terminal transition. Keep a defensive release-build clear so a
  ** stale dormant value can never cross IDLE or token handoff. */
  lj_assertJ(J->arm64_side_parent.body == NULL,
	     "ARM64 side-parent certificate reached terminal release");
  lj_trace_arm64_side_parent_clear(J);
#endif
  /* lj_vm_cpcall returns through the C unwind landing even though recorder
  ** completion resumes the interrupted Lua interpreter frame. Restore both
  ** VM-state mirrors before making IDLE/token handoff visible; otherwise an
  ** in-call side abort can make the next checked native entry look like C. */
  if (tg != NULL)
    lj_tg_vmstate_store_rel(tg, (int32_t)~LJ_VMST_INTERP);
  setvmstate(g, INTERP);
  lj_trace_state_store(J, LJ_TRACE_IDLE);
  lj_jit_token_release_l(L, J);
  lj_dispatch_update(g, 0);
#if LJ_TARGET_ARM64 && defined(LUAJIT_USE_GDBJIT)
  if (gdbjit_pending_abort != NULL)
    lj_gdbjit_aborttrace(g, gdbjit_pending_abort);
#endif
}

#ifdef LJ_TRACE_TEST_HELPERS
static void (*trace_test_recorded_hook)(jit_State *J, const BCIns *pc);

void lj_trace_test_set_recorded_hook(
  void (*hook)(jit_State *J, const BCIns *pc))
{
  trace_test_recorded_hook = hook;
}
#endif

/* State machine for the trace compiler. Protected callback. */
static TValue *trace_state(lua_State *L, lua_CFunction dummy, void *ud)
{
  jit_State *J = (jit_State *)ud;
  UNUSED(dummy);
  trace_test_admission_inject(L, J, J->pc,
			      LJ_TRACE_TEST_ADMISSION_TRACE_STATE);
  if (lj_safepoint_owner_poll_pending(L)) {
    /* This callback is the first protected boundary after publishing START.
    ** A fresh STOPREQ must unwind through lj_trace_ins(), whose external-error
    ** cleanup retires the unpublished recorder and releases its exact owner. */
    trace_test_admission_note_protected_poll();
    (void)lj_safepoint_ack_check(L);
  }
  do {
  retry:
    switch ((uint32_t)lj_trace_state_load(J)) {
    case LJ_TRACE_START:
      {
	TraceStartResult start_result;
#if LJ_DISPATCH_TG_ONLY
	/* Root and side admissions can both observe ON, then be paused
	** before publishing START. Recheck under the published recorder
	** state so a concurrent engine disable either stops us here or
	** aborts the active recording. */
	if (!(jit_flags_acq(J) & JIT_F_ON)) {
	  trace_terminal_release(J->L, J);
	  return NULL;
	}
#endif
	if (lj_trace_state_aborted(
	      lj_trace_state_store_active(J, LJ_TRACE_RECORD)))
	  goto retry;
	start_result = trace_start(J);
	if (start_result == TRACE_START_RESULT_PARKED)
	  return NULL;
	if (start_result != TRACE_START_RESULT_ACTIVE) {
	  trace_terminal_release(J->L, J);
	  if (start_result == TRACE_START_RESULT_FLUSH_ALL)
	    (void)lj_trace_flushall_hs(L);
	  return NULL;
	}
	if (!lj_dispatch_record_start(J->L, J)) {
	  lj_trace_state_abort(J);
	  goto retry;
	}
	if (lj_trace_state_aborted(lj_trace_state_load(J)))
	  goto retry;
	if (lj_trace_state_load(J) != LJ_TRACE_RECORD_1ST)
	  break;
      }
      /* fallthrough */

    case LJ_TRACE_RECORD_1ST:
      if (lj_trace_state_aborted(
	    lj_trace_state_store_active(J, LJ_TRACE_RECORD)))
	goto retry;
      /* fallthrough */
    case LJ_TRACE_RECORD:
      trace_pendpatch(J, 0);
      setvmstate(J2G(J), RECORD);
      lj_vmevent_send_l_(J->L, RECORD,
	/* Save/restore state for trace recorder. */
	TGState *event_tg = L2TG(V);
	TValue savetv = event_tg->tmptv;
	TValue savetv2 = event_tg->tmptv2;
	TValue savetv3 = event_tg->tmptv3;
	TraceNo parent = J->parent;
	ExitNo exitno = J->exitno;
	setintV(V->top++, J->cur.traceno);
	setfuncV(V, V->top++, J->fn);
	setintV(V->top++, J->pt ? (int32_t)proto_bcpos(J->pt, J->pc) : -1);
	setintV(V->top++, J->framedepth);
	trace_event_park_begin(V);
      ,
	if (trace_event_park_end())
	  return NULL;
	event_tg->tmptv = savetv;
	event_tg->tmptv2 = savetv2;
	event_tg->tmptv3 = savetv3;
	J->parent = parent;
	J->exitno = exitno;
      );
      {
#ifdef LJ_TRACE_TEST_HELPERS
        const BCIns *recorded_pc = J->pc;
#endif
        lj_record_ins(J);
#ifdef LJ_TRACE_TEST_HELPERS
        if (trace_test_recorded_hook)
          trace_test_recorded_hook(J, recorded_pc);
#endif
      }
      break;

    case LJ_TRACE_END:
      trace_pendpatch(J, 1);
      J->loopref = 0;
      if ((J->record_flags & JIT_F_OPT_LOOP) &&
	  J->cur.link == J->cur.traceno && J->framedepth + J->retdepth == 0) {
	setvmstate(J2G(J), OPT);
	lj_opt_dce(J);
	if (lj_opt_loop(J)) {  /* Loop optimization failed? */
	  J->cur.link = 0;
	  J->cur.linktype = LJ_TRLINK_NONE;
	  J->loopref = J->cur.nins;
	  if (lj_trace_state_aborted(
		lj_trace_state_store_active(J, LJ_TRACE_RECORD)))
	    goto retry;  /* Try to continue recording. */
	  break;
	}
	J->loopref = J->chain[IR_LOOP];  /* Needed by assembler. */
      }
      lj_opt_split(J);
      lj_opt_sink(J);
      if (!J->loopref) J->cur.snap[J->cur.nsnap-1].count = SNAPCOUNT_DONE;
      if (lj_trace_state_aborted(
	    lj_trace_state_store_active(J, LJ_TRACE_ASM)))
	goto retry;
      break;

    case LJ_TRACE_ASM:
      {
        int gc_pressure;
        setvmstate(J2G(J), ASM);
        lj_asm_trace(J, &J->cur);
        if (lj_trace_state_aborted(lj_trace_state_load(J)))
	  goto retry;
        gc_pressure = trace_stop(J);
        if (gc_pressure == TRACE_STOP_PARKED)
          return NULL;
        trace_terminal_release(J->L, J);
        if (gc_pressure)
	  (void)lj_gc2_request_cycle_pressure(G(L), L2TG(L));
        if (gc2_phase_acq(G(L)) != LJ_GC2_IDLE || lj_gc_should_step(G(L)))
	  lj_gc_step(L);
        return NULL;
      }

    default:
      /* A collector or peer can interrupt an otherwise recordable loop.
      ** Leave it eligible for the next hot execution after this request. */
      setintV(L->top++, (int32_t)LJ_TRERR_RETRY);
      /* fallthrough */
    /* lj_err_throw() clears ACTIVE for synchronous errors other than the
    ** owner-local MCODELM retry handled by trace_sync_mcode_retry_owner. */
    case (LJ_TRACE_ERR & ~LJ_TRACE_ACTIVE):
    case LJ_TRACE_ERR:
      {
      TraceAbortResult abort_result;
      trace_pendpatch(J, 1);
      abort_result = trace_abort(J);
      if (abort_result == TRACE_ABORT_PARKED)
	return NULL;
      if (abort_result == TRACE_ABORT_RETRY)
	goto retry;
      trace_terminal_release(J->L, J);
      if (abort_result == TRACE_ABORT_FLUSH_ALL)
	(void)lj_trace_flushall_hs(L);
      return NULL;
      }
    }
  } while (lj_trace_state_load(J) > LJ_TRACE_RECORD);
  if (lj_trace_state_aborted(lj_trace_state_load(J)))
    goto retry;
  if (lj_trace_state_load(J) == LJ_TRACE_IDLE)
    lj_jit_token_release_l(J->L, J);
  return NULL;
}

/* Cancel unpublished recorder state before its owning TG detaches. */
void lj_trace_abort_owner(lua_State *L)
{
  jit_State *J;
  global_State *g;
  TraceNo traceno;
  if (!L)
    return;
  J = L2J(L);
  /* Prove ownership before reading or mutating any token-private recorder
  ** field. J->L may name a coroutine on this TG, not necessarily L itself.
  */
  if (!lj_jit_token_held_l(L, J))
    return;
  g = J2G(J);
#if LJ_TARGET_ARM64
  /* Detach teardown invalidates the scratch/selectors below. End their private
  ** parent identity while this exact token owner is still established. */
  lj_trace_arm64_side_parent_clear(J);
#endif
  lj_trace_state_abort(J);
  trace_pendpatch(J, 1);
  J->postproc = LJ_POST_NONE;
  lj_mcode_abort(J);
  if (J->curfinal) {
    GCtrace *scratch = J->curfinal;
    /* Detach teardown may release the recorder token immediately below. Make
    ** the raw retire node, not J->curfinal, the sole lifetime descriptor. */
    J->curfinal = NULL;
    lj_trace_free_unpublished(g, scratch);
  }
  trace_exittab_free(g, &J->cur, J->cur.nsnap);
  traceno = J->cur.traceno;
  if (traceno) {
    J->cur.link = 0;
    J->cur.linktype = LJ_TRLINK_NONE;
    traceslot_clear(J, traceno);
    if (traceno < J->freetrace)
      J->freetrace = traceno;
  }
  memset(&J->cur, 0, sizeof(J->cur));
  J->patchpc = NULL;
  J->patchins = 0;
  J->bcskip = 0;
  J->root_startins_pending = 0;
  J->mergesnap = 0;
  J->needsnap = 0;
  J->guardemit.irt = 0;
  J->retryrec = 0;
  J->loopref = 0;
  J->ktrace = 0;
  J->parent = 0;
  J->exitno = 0;
  /* Do not run trace_abort(): teardown occurs after lua_pcall has unwound the
  ** recorded frame, so penalty, down-recursion and TRACE-abort event paths must
  ** not inspect J->pc or walk L's now-different frame chain.
  */
  trace_terminal_release(L, J);
  trace_test_admission_maybe_clobber_cleanup_oserr();
}

/* A recorder callback can park while a peer is trying to flush. Cancel only
** the recorder whose protected continuation accepts detachment. The callback
** owns its Lua arguments independently of the compiler scratch. */
void lj_trace_abort_owner_before_park(lua_State *L)
{
  global_State *g;
  if (!L)
    return;
  g = G(L);
  if (vmevent_owner_acq(g) == lj_thr_current_id(g)) {
    TraceEventPark *park = trace_event_park;
    jit_State *J = G2J(g);
    if (TRACE_EVENT_PARK_SUPPORTED && park && park->active &&
	jit_owner_l_acq(J) == park->owner) {
      TGState *owner_tg = lj_jit_owner_tg_l(park->owner, J);
      /* The callback may have resumed another Lua coroutine. Only its
      ** physical recorder owner may discard the suspended compiler frame. */
      if (owner_tg && owner_tg == L2TG(L) &&
	  jit_token_acq(g) == lj_tg_tid_acq(owner_tg)) {
	park->active = 0;
	park->detached = 1;
	lj_trace_abort_owner(park->owner);
      }
    }
    return;
  }
  lj_trace_abort_owner(L);
}

/* -- Event handling ------------------------------------------------------ */

#if LJ_TARGET_ARM64
enum { LJ_TRACE_ARM64_MAX_LEAF_DEPTH = 2 };

static int lj_trace_arm64_lua_leaf_call(const GCproto *pt, BCIns ins,
                                         const uint8_t *defined)
{
  BCReg a = bc_a(ins), nargs = bc_c(ins), i;
  if (bc_op(ins) != BC_CALL || bc_b(ins) != 2 || nargs < 2u ||
      (MSize)a+1u+LJ_FR2+nargs-1u > pt->framesize)
    return 0;
  if (!defined[a]) return 0;
  for (i = 0; i < nargs-1u; i++)
    if (!defined[(MSize)a+1u+LJ_FR2+i]) return 0;
  return 1;
}

static int lj_trace_arm64_lua_leaf_range(const GCproto *pt,
                                         const BCIns *words,
                                         const MSize *next, MSize first,
                                         MSize join, MSize terminal, MSize size,
                                         uint8_t *defined)
{
  MSize pos = first, steps = 0;
  while (pos != join && pos != terminal && steps++ < size) {
    BCIns ins = words[pos];
    BCOp op = bc_op(ins);
    BCReg a = bc_a(ins), b = bc_b(ins), c = bc_c(ins);
    MSize kn = UINT32_MAX;
    if (next[pos] == UINT32_MAX || next[pos] <= pos || next[pos] > join)
      return 0;
    if (op == BC_JMP) {
      if (a > pt->framesize) return 0;
      pos = next[pos]; continue;
    }
    if (a >= pt->framesize || (a < pt->numparams && op != BC_CSET))
      return 0;
    if (op == BC_VARG) {
      MSize nresults = bc_b(ins) ? bc_b(ins)-1u : UINT32_MAX;
      MSize reg;
      if (!(pt->flags & PROTO_VARARG) || pos != 1u || a != 0u ||
          bc_b(ins) < 2u || nresults == UINT32_MAX || bc_c(ins) != 0u ||
          (MSize)a+nresults > pt->framesize) return 0;
      for (reg = a; reg < (MSize)a+nresults; reg++) defined[reg] = 1;
      pos = next[pos];
      continue;
    }
    if (op == BC_CGET || op == BC_MOV || op == BC_CSET) {
      BCReg from = bc_d(ins);
      if (from >= pt->framesize || !defined[from] ||
          (op == BC_CSET && !defined[a])) return 0;
    } else if (op == BC_KSHORT) {
      /* Literal */
    } else if (op == BC_KPRI) {
      if (bc_d(ins) > 2u) return 0;
    } else if (op == BC_KNUM) {
      kn = bc_d(ins);
    } else if (op == BC_CALL) {
      if (!lj_trace_arm64_lua_leaf_call(pt, ins, defined)) return 0;
    } else if (op == BC_ADDVV || op == BC_SUBVV || op == BC_MULVV ||
               op == BC_DIVVV) {
      if (b >= pt->framesize || c >= pt->framesize ||
          !defined[b] || !defined[c]) return 0;
    } else if (op == BC_ADDVN || op == BC_SUBVN || op == BC_MULVN ||
               op == BC_DIVVN || op == BC_ADDNV || op == BC_SUBNV ||
               op == BC_MULNV || op == BC_DIVNV) {
      if (b >= pt->framesize || !defined[b]) return 0;
      kn = c;
    } else if (op == BC_UNM) {
      BCReg source = bc_d(ins);
      if (source >= pt->framesize || !defined[source]) return 0;
    } else {
      return 0;
    }
    if (kn != UINT32_MAX) {
      TValue value;
      if (kn >= pt->sizekn) return 0;
      proto_knumtv_load_acq(&value, pt, kn);
      if (!tvisnumber(&value)) return 0;
    }
    defined[a] = 1;
    if (op == BC_CALL) {
      MSize reg, first = (MSize)a+1u+LJ_FR2;
      MSize end = first+bc_c(ins)-1u;
      for (reg = first; reg < end; reg++) defined[reg] = 0;
    }
    pos = next[pos];
  }
  if (terminal != UINT32_MAX && pos == terminal) {
    if (bc_op(words[pos]) == BC_RET0)
      return bc_a(words[pos]) == 0u && bc_d(words[pos]) == 1u;
    return bc_op(words[pos]) == BC_RET1 && bc_d(words[pos]) == 2u &&
           bc_a(words[pos]) < pt->framesize && defined[bc_a(words[pos])];
  }
  return pos == join;
}

/* Bounded straight-line decision chains. Every comparison has one pure
** early-return arm and one forward continuation to the next comparison (or
** final return). Keeping this grammar separate leaves the established single
** diamond proof unchanged. */
static int lj_trace_arm64_lua_leaf_chain(const GCproto *pt,
                                         const BCIns *words,
                                         MSize *next, MSize size,
                                         uint8_t *defined)
{
  MSize cmp[4], ncmp = 0, p, start = 1u, i;
  if (size < 3u || bc_op(words[size-1u]) != BC_RET1 ||
      bc_d(words[size-1u]) != 2u || pt->sizeuv ||
      (la_load8_acq(&pt->flags) & PROTO_VARARG)) return 0;
  for (p = 1u; p+1u < size; p++) {
    BCOp op = bc_op(words[p]);
    if (op >= BC_ISLT && op <= BC_ISGT) {
      if (ncmp == sizeof(cmp)/sizeof(cmp[0])) return 0;
      cmp[ncmp++] = p;
    } else if (op == BC_CALL || op == BC_UGET) {
      return 0;
    }
  }
  if (ncmp < 2u) return 0;
  /* The ordinary one-diamond recognizer builds successors later. The chain
  ** path needs its own bounded forward-successor map before replaying ranges. */
  for (p = 1u; p+1u < size; p++) {
    BCOp op = bc_op(words[p]);
    if (op == BC_JMP) {
      ptrdiff_t target = (ptrdiff_t)p+1+bc_j(words[p]);
      if (target <= (ptrdiff_t)p || target >= (ptrdiff_t)size ||
          bc_a(words[p]) > pt->framesize) return 0;
      next[p] = (MSize)target;
    } else if ((op >= BC_ISLT && op <= BC_ISGT) ||
               op == BC_RET1 || op == BC_RET0) {
      next[p] = UINT32_MAX;
    } else {
      next[p] = p+1u;
    }
  }
  for (i = 0; i < ncmp; i++) {
    MSize at = cmp[i], continuation, retpos;
    BCIns compare = words[at], jump;
    ptrdiff_t target;
    uint8_t returned[UINT8_MAX+1u];
    if (at < start || at+2u >= size ||
        !lj_trace_arm64_lua_leaf_range(pt, words, next, start, at,
                                       UINT32_MAX, size, defined)) return 0;
    if (bc_a(compare) >= pt->framesize || bc_d(compare) >= pt->framesize ||
        !defined[bc_a(compare)] || !defined[bc_d(compare)]) return 0;
    jump = words[at+1u];
    if (bc_op(jump) != BC_JMP || bc_a(jump) > pt->framesize) return 0;
    target = (ptrdiff_t)at+2+bc_j(jump);
    if (target <= (ptrdiff_t)(at+2u) || target >= (ptrdiff_t)size)
      return 0;
    continuation = (MSize)target;
    retpos = continuation-1u;
    if (bc_op(words[retpos]) != BC_RET1 || bc_d(words[retpos]) != 2u ||
        bc_a(words[retpos]) >= pt->framesize) return 0;
    for (p = at+2u; p < continuation; p++)
      if (bc_op(words[p]) == BC_JMP ||
          (bc_op(words[p]) >= BC_ISLT && bc_op(words[p]) <= BC_ISGT) ||
          (p+1u < continuation &&
           (bc_op(words[p]) == BC_RET1 || bc_op(words[p]) == BC_RET)))
        return 0;
    memcpy(returned, defined, pt->framesize);
    if (!lj_trace_arm64_lua_leaf_range(pt, words, next, at+2u, retpos,
                                       retpos, size, returned) ||
        !returned[bc_a(words[retpos])]) return 0;
    if (i+1u < ncmp) {
      if (cmp[i+1u] < continuation) return 0;
      start = continuation;
    } else {
      if (continuation > size-1u ||
          !lj_trace_arm64_lua_leaf_range(pt, words, next, continuation,
              size-1u, UINT32_MAX, size, defined) ||
          !defined[bc_a(words[size-1u])]) return 0;
    }
  }
  return 1;
}

/* Bounded source for a zero-formal vararg tail forwarder. The immutable
** closure cell fixes the target; the caller still supplies and snapshots the
** exact fixed argument window. */
static int trace_arm64_lua_leaf_forward_source(const GCfunc *fn,
						       const GCfunc **targetp,
						       MSize *nargsp)
{
	const GCproto *pt, *targetpt;
	const BCIns *bc;
	BCIns uget, varg, callmt;
	GCupval *uv;
	TValue value;
	GCfunc *target;
	if (!fn || !isluafunc(fn) || lj_funcL_nupvalues(&fn->l) != 1u)
	  return 0;
	pt = funcproto(fn);
	if (!(la_load8_acq(&pt->flags) & PROTO_VARARG) || pt->numparams != 0 ||
	    pt->sizeuv != 1u || pt->sizebc != 4u ||
	    (proto_flags_acq(pt) & PROTO_FFI) || proto_jit_disabled_acq(pt))
	  return 0;
	bc = proto_bc(pt);
	uget = (BCIns)la_load32_acq((const uint32_t *)&bc[1]);
	varg = (BCIns)la_load32_acq((const uint32_t *)&bc[2]);
	callmt = (BCIns)la_load32_acq((const uint32_t *)&bc[3]);
	if (bc_op(uget) != BC_UGET || bc_a(uget) != 0u || bc_d(uget) != 0u ||
	    bc_op(varg) != BC_VARG || bc_a(varg) != 1u+LJ_FR2 ||
	    bc_b(varg) != 0u || bc_c(varg) != 0u ||
	    bc_op(callmt) != BC_CALLMT || bc_a(callmt) != 0u ||
	    bc_b(callmt) != 0u || bc_c(callmt) != 0u ||
	    !((BCIns)la_load32_acq((const uint32_t *)&bc[0]) ==
	        BCINS_AD(BC_FUNCV, pt->framesize, 0) ||
	      (bc_op((BCIns)la_load32_acq((const uint32_t *)&bc[0])) == BC_JFUNCV &&
	       bc_a((BCIns)la_load32_acq((const uint32_t *)&bc[0])) == pt->framesize &&
	       bc_d((BCIns)la_load32_acq((const uint32_t *)&bc[0])) != 0u &&
	       proto_jit_startins_acq(pt, bc) ==
	         BCINS_AD(BC_FUNCV, pt->framesize, 0)))) return 0;
	uv = func_uv_acq(&fn->l, 0);
	if (!lj_uv_immutable(uv)) return 0;
	lj_tv_load_acq(&value, uvval(uv));
	if (!tvisfunc(&value) || !isluafunc(funcV(&value))) return 0;
	target = funcV(&value);
	targetpt = funcproto(target);
	if ((la_load8_acq(&targetpt->flags) & PROTO_VARARG) ||
	    targetpt->numparams < 1u || targetpt->numparams > LJ_MAX_JSLOTS ||
	    (MSize)bc_a(callmt)+1u+LJ_FR2+targetpt->numparams >= LJ_MAX_JSLOTS ||
	    !lj_trace_arm64_lua_leaf(target)) return 0;
	if (targetp) *targetp = target;
	if (nargsp) *nargsp = targetpt->numparams;
	return 1;
}

int lj_trace_arm64_lua_leaf(const GCfunc *fn)
{
  const GCproto *pt;
  const BCIns *bc;
  BCIns words[UINT8_MAX+1u];
  uint8_t defined[UINT8_MAX+1u] = { 0 };
  MSize pos, size, frame, cmp_pos = UINT32_MAX, cond_jump = UINT32_MAX;
  MSize first_arm = 0, second_arm = 0, join = UINT32_MAX;
  MSize first_ret = UINT32_MAX, second_ret = UINT32_MAX;
  MSize first_ret0 = UINT32_MAX, second_ret0 = UINT32_MAX;
  int early_return = 0;
  MSize next[UINT8_MAX+1u];
  uint8_t first_reach[UINT8_MAX+1u] = {0};
  uint8_t second_reach[UINT8_MAX+1u] = {0};
  int has_call = 0;
  int has_upvalue_get = 0;
  MSize ncompare = 0;
  int isvararg;
  int forward_varg = 0;
  if (!fn || !isluafunc(fn)) return 0;
  pt = funcproto(fn);
  if (!checkptrGC(obj2gco((GCproto *)pt)) ||
      pt->gct != (uint32_t)~LJ_TPROTO || proto_sizekgc_acq(pt) ||
      (proto_flags_acq(pt) & (PROTO_CHILD|PROTO_FFI)) ||
      proto_jit_disabled_acq(pt))
    return 0;
  isvararg = (proto_flags_acq(pt) & PROTO_VARARG) != 0;
  if (isvararg && pt->numparams != 0) return 0;
  size = pt->sizebc; frame = pt->framesize; bc = proto_bc(pt);
  if (isvararg && size > 1u &&
      bc_op((BCIns)la_load32_acq((const uint32_t *)&bc[1])) != BC_VARG) {
    MSize nargs;
    if (!trace_arm64_lua_leaf_forward_source(fn, NULL, &nargs) ||
	nargs < 1u || nargs > LJ_MAX_JSLOTS)
      return 0;
    forward_varg = 1;
  }
  if (size < 3 || size > UINT8_MAX || !frame || frame > UINT8_MAX ||
      pt->numparams > frame)
    return 0;
  memset(defined, 1, pt->numparams);
  for (pos = 0; pos < size; pos++)
    words[pos] = (BCIns)la_load32_acq((const uint32_t *)&bc[pos]);
  for (pos = 0; pos < size; pos++) next[pos] = UINT32_MAX;
  if (isvararg ?
      !(words[0] == BCINS_AD(BC_FUNCV, frame, 0) ||
        (bc_op(words[0]) == BC_JFUNCV && bc_a(words[0]) == frame &&
         bc_d(words[0]) != 0 &&
         proto_jit_startins_acq(pt, bc) == BCINS_AD(BC_FUNCV, frame, 0))) :
      !(words[0] == BCINS_AD(BC_FUNCF, frame, 0) ||
        (bc_op(words[0]) == BC_JFUNCF && bc_a(words[0]) == frame &&
         bc_d(words[0]) != 0 &&
         proto_jit_startins_acq(pt, bc) == BCINS_AD(BC_FUNCF, frame, 0))))
    return 0;
  for (pos = 1; pos+1u < size; pos++) {
    BCOp op = bc_op(words[pos]);
    if (op == BC_CALL) has_call = 1;
    if (op >= BC_ISLT && op <= BC_ISGT) {
      ncompare++;
      if (cmp_pos != UINT32_MAX) continue;
      cmp_pos = pos;
    }
  }
  if (ncompare > 1u) {
    if (has_call || !lj_trace_arm64_lua_leaf_chain(pt, words, next, size,
                                                   defined)) return 0;
    for (pos = 0; pos < size; pos++)
      if ((BCIns)la_load32_acq((const uint32_t *)&bc[pos]) != words[pos])
        return 0;
    return 1;
  }
  if (cmp_pos != UINT32_MAX) {
    if (has_call) return 0;
    ptrdiff_t target;
    cond_jump = cmp_pos+1u;
    if (cond_jump >= size || cmp_pos+2u >= size ||
        bc_op(words[cond_jump]) != BC_JMP ||
        bc_a(words[cond_jump]) > frame) return 0;
    target = (ptrdiff_t)cond_jump+1+bc_j(words[cond_jump]);
    if (target <= (ptrdiff_t)(cmp_pos+2u) || target >= (ptrdiff_t)size)
      return 0;
    first_arm = cmp_pos+2u; second_arm = (MSize)target;
  } else {
    for (pos = 1; pos+1u < size; pos++)
      if (bc_op(words[pos]) == BC_JMP) return 0;
  }
  for (pos = 1; pos+1u < size; pos++) {
    BCOp op = bc_op(words[pos]);
    ptrdiff_t target;
    if (pos == cmp_pos || pos == cond_jump) continue;
    if (op == BC_JMP) {
      target = (ptrdiff_t)pos+1+bc_j(words[pos]);
      if (target <= (ptrdiff_t)pos || target >= (ptrdiff_t)size ||
          bc_a(words[pos]) > frame) return 0;
      next[pos] = (MSize)target;
    } else if (op == BC_RET1 || op == BC_RET0) {
      next[pos] = UINT32_MAX;
    } else if (op >= BC_ISLT && op <= BC_ISGT) return 0;
    else next[pos] = pos+1u;
  }
  if (cmp_pos != UINT32_MAX) {
    MSize p;
    first_reach[first_arm] = 1;
    second_reach[second_arm] = 1;
    for (p = first_arm; p < size; p++) {
      if (next[p] != UINT32_MAX) {
        if (first_reach[p]) first_reach[next[p]] = 1;
        if (second_reach[p]) second_reach[next[p]] = 1;
      }
    }
    for (p = first_arm; p < size; p++)
      if (first_reach[p] && second_reach[p]) { join = p; break; }
    if (join != UINT32_MAX && join < second_arm) return 0;
    if (join != UINT32_MAX) {
      for (p = first_arm; p < join; p++)
        if (first_reach[p] == second_reach[p] || next[p] == UINT32_MAX ||
            next[p] > join) return 0;
    } else {
      unsigned nfirst = 0, nsecond = 0;
      if (bc_op(words[size-1u]) != BC_RET0 ||
          bc_a(words[size-1u]) != 0u || bc_d(words[size-1u]) != 1u)
        return 0;
      for (p = first_arm; p+1u < size; p++) {
        if (first_reach[p] && second_reach[p]) return 0;
        if (first_reach[p]) {
          if (bc_op(words[p]) == BC_RET1) {
            if (bc_d(words[p]) != 2u || next[p] != UINT32_MAX) return 0;
            first_ret = p; nfirst++;
          } else if (next[p] == UINT32_MAX || next[p] <= p || next[p] >= size)
            return 0;
        } else if (second_reach[p]) {
          if (bc_op(words[p]) == BC_RET1) {
            if (bc_d(words[p]) != 2u || next[p] != UINT32_MAX) return 0;
            second_ret = p; nsecond++;
          } else if (next[p] == UINT32_MAX || next[p] <= p || next[p] >= size)
            return 0;
        } else if (bc_op(words[p]) != BC_JMP || next[p] != size-1u) {
          return 0;
        }
      }
      if (first_reach[size-1u] && second_reach[size-1u]) return 0;
      if (first_reach[size-1u]) first_ret0 = size-1u;
      if (second_reach[size-1u]) second_ret0 = size-1u;
      if ((first_ret0 != UINT32_MAX && first_arm != size-1u) ||
          (second_ret0 != UINT32_MAX && second_arm != size-1u)) return 0;
      if (!((nfirst == 1u && nsecond == 1u &&
             first_ret0 == UINT32_MAX && second_ret0 == UINT32_MAX &&
             first_ret != second_ret) ||
            (nfirst == 1u && nsecond == 0u &&
             first_ret0 == UINT32_MAX && second_ret0 == size-1u) ||
            (nfirst == 0u && nsecond == 1u &&
             first_ret0 == size-1u && second_ret0 == UINT32_MAX))) return 0;
      early_return = 1;
    }
  }
  for (pos = 1; pos < size; pos++) {
    BCIns ins = words[pos];
    BCOp op = bc_op(ins);
    BCReg a = bc_a(ins), b = bc_b(ins), c = bc_c(ins);
    MSize kn = UINT32_MAX;
    if (pos+1u == size) {
      if (forward_varg && op == BC_CALLMT && a == 0u && b == 0u &&
	  c == 0u) continue;
      if (early_return && op == BC_RET0) continue;
      if (a >= frame) return 0;
      if (op == BC_RET1) {
        if (bc_d(ins) != 2u || !defined[a]) return 0;
      } else if (op == BC_RET && cmp_pos == UINT32_MAX) {
        MSize nresults = bc_d(ins) >= 2u ? bc_d(ins)-1u : 0u;
        if (!nresults ||
            nresults > LJ_TRACE_ARM64_LUA_LEAF_MAX_RESULTS ||
            (MSize)a+nresults > frame) return 0;
        for (MSize i = 0; i < nresults; i++)
          if (!defined[a+i]) return 0;
      } else {
        return 0;
      }
    } else if (op >= BC_ISLT && op <= BC_ISGT) {
      uint8_t first_defined[UINT8_MAX+1u], second_defined[UINT8_MAX+1u];
      if (bc_a(ins) >= frame ||
          bc_d(ins) >= frame || !defined[bc_a(ins)] ||
          !defined[bc_d(ins)])
	return 0;
      memcpy(first_defined, defined, frame);
      memcpy(second_defined, defined, frame);
      if (!lj_trace_arm64_lua_leaf_range(pt, words, next, first_arm, join,
              early_return ? (first_ret != UINT32_MAX ? first_ret : first_ret0) :
                UINT32_MAX, size, first_defined) ||
          !lj_trace_arm64_lua_leaf_range(pt, words, next, second_arm, join,
              early_return ? (second_ret != UINT32_MAX ? second_ret : second_ret0) :
                UINT32_MAX, size, second_defined))
        return 0;
      if (early_return) {
        pos = size-2u;
        continue;
      }
      for (MSize reg = 0; reg < frame; reg++)
        defined[reg] = first_defined[reg] && second_defined[reg];
      pos = join-1u;
      continue;
    } else if (op == BC_JMP) {
      if (pos != cond_jump)
        return 0;
      continue;
    } else if (a >= frame) {
	return 0;
    } else if (a < pt->numparams && op != BC_CSET) {
      /* Parameter assignments use the fork's cell-aware CSET. Arithmetic
      ** and copies produce temporaries before that assignment. */
      return 0;
    } else if (op == BC_UGET) {
      if (bc_d(ins) >= pt->sizeuv) return 0;
      has_upvalue_get = 1;
    } else if (op == BC_CGET || op == BC_MOV || op == BC_CSET) {
      BCReg from = bc_d(ins);
      if (from >= frame || !defined[from]) return 0;
      /* CSET examines the old destination tag before deciding between a raw
      ** local and a closed cell. A preceding definition is required;
      ** function entry does not clear unused stack slots. */
      if (op == BC_CSET && !defined[a]) return 0;
    } else if (op == BC_VARG) {
      MSize nresults = bc_b(ins) ? bc_b(ins)-1u : UINT32_MAX;
      MSize reg;
      if (!isvararg || bc_c(ins) != 0u) return 0;
      if (forward_varg) {
	if (pos != 2u || a != 1u+LJ_FR2 || bc_b(ins) != 0u ||
	    (MSize)a+3u >= LJ_MAX_JSLOTS) return 0;
	for (reg = a; reg < (MSize)a+3u; reg++) defined[reg] = 1;
      } else {
	if (pos != 1u || a != 0u || bc_b(ins) < 2u ||
	    nresults == UINT32_MAX || (MSize)a+nresults > frame) return 0;
	for (reg = a; reg < (MSize)a+nresults; reg++) defined[reg] = 1;
      }
    } else if (op == BC_KSHORT) {
      /* Snapshot admission separately proves any surviving overflow exits. */
    } else if (op == BC_KPRI) {
      if (bc_d(ins) > 2u) return 0;
    } else if (op == BC_KNUM) {
      kn = bc_d(ins);
    } else if (op == BC_CALL) {
      if (!lj_trace_arm64_lua_leaf_call(pt, ins, defined)) return 0;
    } else if (op == BC_UNM) {
      BCReg source = bc_d(ins);
      if (source >= frame || !defined[source]) return 0;
    } else if (op == BC_ADDVV || op == BC_SUBVV || op == BC_MULVV ||
               op == BC_DIVVV) {
      if (b >= frame || c >= frame || !defined[b] || !defined[c]) return 0;
    } else if (op == BC_ADDVN || op == BC_SUBVN || op == BC_MULVN ||
               op == BC_DIVVN || op == BC_ADDNV || op == BC_SUBNV ||
               op == BC_MULNV || op == BC_DIVNV) {
      if (b >= frame || !defined[b]) return 0;
      kn = c;
    } else {
      return 0;  /* No upvalue writes, boxing or heap access. */
    }
    if (kn != UINT32_MAX) {
      TValue value;
      if (kn >= pt->sizekn) return 0;
      proto_knumtv_load_acq(&value, pt, kn);
      if (!tvisnumber(&value)) return 0;
    }
    defined[a] = 1;
    if (op == BC_CALL) {
      MSize first = (MSize)a+1u+LJ_FR2;
      MSize end = first+bc_c(ins)-1u;
      for (MSize reg = first; reg < end; reg++) defined[reg] = 0;
    }
  }
  if (pt->sizeuv && !has_upvalue_get) return 0;
  if (bc_op(words[size-1u]) == BC_RET && bc_d(words[size-1u]) == 3u &&
      (has_call || pt->sizeuv)) return 0;
  /* The body contains no patch sites. An independently compiled entry may
  ** replace FUNCF with JFUNCF, whose saved source must still be canonical.
  ** Recheck this complete generation without borrowing that trace's verdict. */
  for (pos = 0; pos < size; pos++)
    if ((BCIns)la_load32_acq((const uint32_t *)&bc[pos]) != words[pos]) return 0;
  if ((bc_op(words[0]) == BC_JFUNCF &&
       proto_jit_startins_acq(pt, bc) != BCINS_AD(BC_FUNCF, frame, 0)) ||
      (bc_op(words[0]) == BC_JFUNCV &&
       proto_jit_startins_acq(pt, bc) != BCINS_AD(BC_FUNCV, frame, 0))) return 0;
  return 1;
}

static void trace_arm64_abort_exact_owner(jit_State *J, lua_State *owner)
{
  if (owner != NULL && jit_owner_l_acq(J) == owner &&
      lj_jit_token_held_l(owner, J))
    lj_trace_abort_owner(owner);
}

/* Fixed result arity in the bounded source leaf grammar. */
static MSize trace_arm64_lua_leaf_nresults(const GCproto *pt)
{
  BCIns ret = (BCIns)la_load32_acq(
    (const uint32_t *)&proto_bc(pt)[pt->sizebc-1u]);
  if (bc_op(ret) == BC_RET1 && bc_d(ret) == 2u) return 1u;
  if (bc_op(ret) == BC_RET && bc_d(ret) == 3u) return 2u;
  if (bc_op(ret) == BC_RET && bc_d(ret) == 4u) return 3u;
  if (bc_op(ret) == BC_RET0) return 1u;  /* Source proof binds both RET1 arms. */
  return 0;
}

MSize lj_trace_arm64_lua_leaf_nresults(const GCfunc *fn)
{
	const GCfunc *target;
	MSize nargs, nresults;
	if (!fn || !isluafunc(fn)) return 0;
	nresults = trace_arm64_lua_leaf_nresults(funcproto(fn));
	if (nresults) return nresults;
	if (!trace_arm64_lua_leaf_forward_source(fn, &target, &nargs) ||
	    nargs < 1u || nargs > LJ_MAX_JSLOTS) return 0;
	return trace_arm64_lua_leaf_nresults(funcproto(target));
}

int lj_trace_arm64_lua_leaf_forward_call(const GCfunc *forward,
                                          const GCfunc *target,
                                          MSize nargs)
{
	const GCfunc *source_target;
	MSize source_nargs;
	return nargs >= 1u && nargs <= LJ_MAX_JSLOTS &&
	       trace_arm64_lua_leaf_forward_source(forward, &source_target,
	                                            &source_nargs) &&
	       source_target == target && source_nargs == nargs;
}

/* Runtime counterpart of the bounded CALL -> CALLM source geometry. The
** semantic and post-RA gates separately bind the returned values. */
static int trace_arm64_lua_leaf_callm_pair(const GCproto *pt,
						 const BCIns *producer, MSize nresults)
{
	const BCIns *bc;
	uintptr_t p = (uintptr_t)producer, lo, hi;
	MSize limit;
	BCIns call, next;
	if (!pt || !producer || nresults < 1u ||
	    nresults > LJ_TRACE_ARM64_LUA_LEAF_MAX_RESULTS) return 0;
	bc = proto_bc(pt); lo = (uintptr_t)bc;
	hi = (uintptr_t)(bc+pt->sizebc);
	if (p < lo || p >= hi || p-lo >= pt->sizebc*sizeof(BCIns) ||
	    hi-p < 2u*sizeof(BCIns)) return 0;
	call = (BCIns)la_load32_acq((const uint32_t *)producer);
	next = (BCIns)la_load32_acq((const uint32_t *)(producer+1));
	if (bc_op(call) != BC_CALL || bc_b(call) != 0u || !bc_c(call) ||
	    bc_op(next) != BC_CALLM || bc_b(next) != 2u || bc_c(next) != 0u ||
	    bc_a(call) != bc_a(next)+1u+LJ_FR2 ||
	    (MSize)bc_a(call)+bc_c(call)+LJ_FR2 > pt->framesize) return 0;
	limit = (MSize)pt->framesize+(bc_c(call) == 1u ? LJ_FR2 : 0u);
	return (MSize)bc_a(call)+nresults <= limit &&
	       (MSize)bc_a(next)+1u+LJ_FR2+nresults <= limit &&
	       1u+LJ_FR2+(MSize)bc_a(call)+nresults < LJ_MAX_JSLOTS;
}

/* The consumer CALLM has no encoded argument count. At consumer entry the
** live recorder maxslot supplies it; after rec_func_setup or after the
** consumer returns, maxslot has a different meaning. Those later checks use
** this structural pair only, while semantic and post-RA admission bind the
** exact result vector independently. */
static int trace_arm64_lua_leaf_callm_shape(const GCproto *pt,
						 const BCIns *callpc)
{
	uintptr_t p = (uintptr_t)callpc, lo, hi;
	const BCIns *bc;
	BCIns call, prev;
	if (!pt || !callpc) return 0;
	bc = proto_bc(pt); lo = (uintptr_t)bc;
	hi = (uintptr_t)(bc+pt->sizebc);
	if (p < lo || p >= hi || p-lo < sizeof(BCIns) || hi-p < sizeof(BCIns))
	  return 0;
	call = (BCIns)la_load32_acq((const uint32_t *)callpc);
	prev = (BCIns)la_load32_acq((const uint32_t *)(callpc-1));
	return bc_op(prev) == BC_CALL && bc_b(prev) == 0u && bc_c(prev) > 0u &&
	       bc_op(call) == BC_CALLM && bc_b(call) == 2u && bc_c(call) == 0u &&
	       bc_a(prev) == bc_a(call)+1u+LJ_FR2 &&
	       (MSize)bc_a(prev)+bc_c(prev)+LJ_FR2 <= pt->framesize &&
	       (MSize)bc_a(call)+1u+LJ_FR2 <= pt->framesize;
}

static int trace_arm64_lua_leaf_callm_source(const GCproto *pt,
						 const BCIns *callpc, MSize nresults)
{
	uintptr_t p = (uintptr_t)callpc, lo, hi;
	if (!pt || !callpc) return 0;
	lo = (uintptr_t)proto_bc(pt);
	hi = (uintptr_t)(proto_bc(pt)+pt->sizebc);
	if (p < lo || p >= hi || p-lo < sizeof(BCIns)) return 0;
	if (nresults == 0u)
	  return trace_arm64_lua_leaf_callm_shape(pt, callpc);
	if (nresults > LJ_TRACE_ARM64_LUA_LEAF_MAX_RESULTS) return 0;
	return trace_arm64_lua_leaf_callm_pair(pt,
		(const BCIns *)(p-sizeof(BCIns)), nresults);
}

/* During CALL return, the VM has already popped the child frame while the
** recorder still names that child in J->fn/J->pt. Bind that transient state
** to the exact CALL immediately before the caller continuation. Keep the
** runtime case deliberately small: the callee is copied from a live Lua
** register and CALL returns a fixed source arity. Semantic and post-RA
** admission replay the complete caller result flow independently. */
static int trace_arm64_lua_leaf_returned_call(jit_State *J, lua_State *owner,
	GCfunc *parent, const BCIns *pc)
{
  GCproto *pt;
  const BCIns *proto;
  BCIns call;
  MSize cp, i;
  BCReg fslot, source;
  int open_consumer = 0;
  TValue value;
  if (!isluafunc(parent) || J->fn == parent || J->fn == NULL || !isluafunc(J->fn) ||
      J->pt != funcproto(J->fn) || !lj_trace_arm64_lua_leaf(J->fn)) {
    return 0;
  }
  pt = funcproto(parent);
  proto = proto_bc(pt);
  if (!trace_pc_in_proto_range(pc, proto, pt->sizebc) || pc == proto ||
	  frame_func(owner->base-1) != parent) return 0;
  cp = (MSize)(pc-proto)-1u;
  call = (BCIns)la_load32_acq((const uint32_t *)&proto[cp]);
  {
    MSize nresults = trace_arm64_lua_leaf_nresults(J->pt);
    MSize nargs = bc_c(call) ? bc_c(call)-1u : 0u;
    MSize limit;
    int open_producer = bc_op(call) == BC_CALL && bc_b(call) == 0u &&
      trace_arm64_lua_leaf_callm_pair(pt, proto+cp, nresults);
    open_consumer = bc_op(call) == BC_CALLM && bc_b(call) == 2u &&
      bc_c(call) == 0u &&
      trace_arm64_lua_leaf_callm_source(pt, proto+cp, 0u);
    /* CALLM's input vector has already been consumed when this return
    ** callback runs. J->maxslot is now the caller's result high-water mark,
    ** not the argument count, so retain only the minimum CALLM slot bound. */
    if (open_consumer) nargs = 0u;
    limit = (MSize)pt->framesize+
      ((open_producer && bc_c(call) == 1u) ||
       (open_consumer && bc_c((BCIns)la_load32_acq(
          (const uint32_t *)&proto[cp-1u])) == 1u) ? LJ_FR2 : 0u);
    if (!nresults || (bc_op(call) != BC_CALL && !open_consumer) ||
        (!open_producer && !open_consumer && bc_b(call) != nresults+1u) ||
        (open_consumer && nresults != 1u) ||
        (nresults > 2u && !open_producer) ||
	(MSize)bc_a(call)+nargs+1u+LJ_FR2 > limit ||
	(open_producer ? (MSize)bc_a(call)+nresults :
	 (MSize)bc_a(call)+nresults+LJ_FR2) > pt->framesize)
      return 0;
  }
  fslot = bc_a(call);
  /* Find the last definition of the function slot. MOV and CGET copy a live
  ** caller TValue; UGET names the exact rooted-upvalue read emitted by the
  ** recorder. The return has overwritten the function slot in that case;
  ** leave value binding to the independent IR proofs without dereferencing
  ** the shared upvalue cell here. */
  for (i = cp; i-- > 1; ) {
    BCIns ins = (BCIns)la_load32_acq((const uint32_t *)&proto[i]);
    BCOp op = bc_op(ins);
    if (op != BC_MOV && op != BC_CGET && op != BC_UGET &&
        !(open_consumer && op == BC_CALL && i+1u == cp)) {
      return 0;
    }
    if (open_consumer && op == BC_CALL && i+1u == cp) continue;
    if (bc_a(ins) != fslot) continue;
    if (op == BC_UGET) {
      /* The call return overwrites its function register. Keep this runtime
      ** check source-only; semantic and post-RA walks bind the call guard to
      ** the exact rooted UGET result and index independently. */
      return bc_d(ins) < pt->sizeuv;
    } else {
      source = bc_d(ins);
    }
    if (op == BC_MOV && source == fslot) continue;
    if (source >= pt->framesize) return 0;
    if (op == BC_CGET) {
      TValue *cell = &owner->base[source];
      /* A TUPVAL is an identity/lease-bearing cell; never sample its body
      ** without the rooted-helper protocol. This call-shape proof only
      ** accepts a direct TValue already rooted in the live parent frame. */
      if (tvisgcv(cell) && itype(cell) == LJ_TUPVAL) return 0;
      value.u64 = tv_rawload_acq(cell);
    } else {
      value.u64 = tv_rawload_acq(&owner->base[source]);
    }
    if (!tvisfunc(&value) || funcV(&value) != J->fn) return 0;
    return 1;
  }
  return 0;
}

/* Prove that a VM recorder dispatch still belongs to an admitted exact root.
** No unproved J->L value is passed to destructive recorder cleanup. */
#if !LJ_ARM64_JIT_ROOT_RECORDER_FAIL_CLOSED
static int trace_arm64_lua_leaf_frame(jit_State *J, lua_State *owner,
                                    GCproto *rootpt, GCfunc *fn,
                                    const BCIns *pc)
{
  const TValue *physicalframe, *currentframe, *frame;
  const TValue *caller, *currentcaller;
  const BCIns *returnpc, *currentreturnpc;
  GCfunc *currentfn = fn;
  BCIns calls[LJ_TRACE_ARM64_MAX_LEAF_DEPTH];
  GCproto *pt = NULL, *parentpt, *currentparentpt;
  TValue *stackbase, *stacklimit;
  uintptr_t stacklo, stackhi, baseaddr, frameaddr;
  GCfunc *parentfn;
  BCIns call;
  MSize base = 0, depth = 0, i, nresults, recorded_depth;
  MSize vargslots = 0;
  MSize jitbase = 0;
  int isvarg, varg_setup, frame_slots_live;
  int open_result_call = 0, open_consumer_call = 0;
  int iterator = bc_op(J->cur.startins) == BC_ITERL;
  LJArm64IteratorSource iter;
  TRef callee, link;
  IRRef ref;
  if (!owner || !fn || !isluafunc(fn) || !rootpt || !pc) return 0;
  pt = funcproto(fn);
  stackbase = mref_acq(owner->stack, TValue);
  stacklimit = mref_acq(owner->maxstack, TValue);
  stacklo = (uintptr_t)stackbase;
  stackhi = (uintptr_t)stacklimit;
  baseaddr = (uintptr_t)owner->base;
  if (!stackbase || !stacklimit || stackhi <= stacklo ||
      baseaddr < stacklo || baseaddr >= stackhi ||
      baseaddr-stacklo < (1u+LJ_FR2)*sizeof(TValue) ||
      (baseaddr-stacklo) % sizeof(TValue) != 0)
    return 0;
  frameaddr = baseaddr-sizeof(TValue);
  physicalframe = (const TValue *)frameaddr;
  currentframe = physicalframe;
  isvarg = frame_isvarg(physicalframe);
  varg_setup = (la_load8_acq(&pt->flags) & PROTO_VARARG) != 0 &&
               bc_op((BCIns)la_load32_acq((const uint32_t *)pc)) == BC_FUNCV;
  if (isvarg) {
    /* IFUNCV installs an extra delta frame after the ordinary Lua CALL
    ** header. Normalize only after checking its encoded extent is bounded. */
    ptrdiff_t delta = frame_delta(physicalframe);
    ptrdiff_t span = frame_sized(physicalframe);
    if (!(la_load8_acq(&pt->flags) & PROTO_VARARG) || pt->numparams != 0 ||
        delta <= 0 || (uintptr_t)delta > LJ_MAX_JSLOTS ||
        span != delta*(ptrdiff_t)sizeof(TValue) ||
        (uintptr_t)span > frameaddr-stacklo-LJ_FR2*sizeof(TValue))
      return 0;
    vargslots = (MSize)delta;
    currentframe = (const TValue *)(frameaddr-(uintptr_t)span);
  } else if ((la_load8_acq(&pt->flags) & PROTO_VARARG) && !varg_setup) {
    return 0;  /* Only the pre-rec_func_vararg FUNCV lacks FRAME_VARG. */
  }
  frame = currentframe;
  if (J->framedepth < 1 ||
      J->framedepth > LJ_TRACE_ARM64_MAX_LEAF_DEPTH) return 0;
  recorded_depth = (MSize)J->framedepth;
  if (iterator && (recorded_depth != 1u || isvarg || varg_setup ||
      pt->numparams != 2u ||
      !lj_asm_arm64_iterl_tuple(rootpt, trace_startpc_acq(&J->cur),
                              J->cur.startins, J->cur.startins, 1, &iter)))
    return 0;
  if ((!iterator && bc_op(J->cur.startins) != BC_FORL &&
       !(bc_op(J->cur.startins) == BC_FUNCF &&
         trace_root_funcf_shape(rootpt, trace_startpc_acq(&J->cur),
                                J->cur.startins))) ||
      J->retdepth || J->postproc != LJ_POST_NONE || !frame_islua(currentframe) ||
      currentframe < stackbase || currentframe >= stacklimit ||
      frame_func(currentframe) != fn || !lj_trace_arm64_lua_leaf(fn)) return 0;
  frame_slots_live = !isvarg || varg_setup ||
    bc_op((BCIns)la_load32_acq((const uint32_t *)pc)) == BC_VARG;
  currentreturnpc = frame_pc(currentframe);
  currentcaller = frame_prevl(currentframe);
  if (currentcaller < stackbase || currentcaller >= stacklimit ||
      !isluafunc(frame_func(currentcaller))) return 0;
  currentparentpt = funcproto(frame_func(currentcaller));
  for (i = 0; i < LJ_TRACE_ARM64_MAX_LEAF_DEPTH; i++) {
    if (!frame_islua(frame)) return 0;
    currentfn = frame_func(frame);
    if (!isluafunc(currentfn) || !lj_trace_arm64_lua_leaf(currentfn)) return 0;
    returnpc = frame_pc(frame);
    caller = frame_prevl(frame);
    if (!isluafunc(frame_func(caller))) return 0;
    parentfn = frame_func(caller);
    parentpt = funcproto(parentfn);
    if (!trace_pc_in_proto_range(returnpc, proto_bc(parentpt),
                                 parentpt->sizebc) ||
        returnpc == proto_bc(parentpt)) return 0;
    call = (BCIns)la_load32_acq((const uint32_t *)(returnpc-1));
    {
	      MSize nresults = lj_trace_arm64_lua_leaf_nresults(currentfn);
      int open_producer = bc_op(call) == BC_CALL && bc_b(call) == 0u &&
        trace_arm64_lua_leaf_callm_pair(parentpt, returnpc-1u, nresults);
      BCOp entryop = bc_op((BCIns)la_load32_acq((const uint32_t *)pc));
      int consumer_entry = entryop == BC_FUNCF || entryop == BC_JFUNCF;
      int open_consumer = bc_op(call) == BC_CALLM && bc_b(call) == 2u &&
        bc_c(call) == 0u && !(la_load8_acq(&funcproto(currentfn)->flags) &
                              PROTO_VARARG) &&
        trace_arm64_lua_leaf_callm_source(parentpt, returnpc-1u, 0u);
      MSize forwarded_nargs = 0;
      int forwarded = trace_arm64_lua_leaf_forward_source(currentfn, NULL,
								 &forwarded_nargs);
      MSize callnargs = open_consumer ?
        (consumer_entry && i == 0u ? J->maxslot : 0u) :
        (bc_c(call) ? bc_c(call)-1u : 0u);
      MSize limit = (MSize)parentpt->framesize+
        ((open_producer && bc_c(call) == 1u) ||
         (open_consumer && bc_c((BCIns)la_load32_acq(
            (const uint32_t *)(returnpc-2u))) == 1u) ? LJ_FR2 : 0u);
      if (open_consumer && consumer_entry && i == 0u &&
          (callnargs < 1u ||
           callnargs > LJ_TRACE_ARM64_LUA_LEAF_MAX_RESULTS ||
           !trace_arm64_lua_leaf_callm_source(parentpt, returnpc-1u,
                                               callnargs)))
        return 0;
      if (!nresults || (iterator ?
          (i != 0u || parentpt != rootpt || nresults != 1u ||
           returnpc-1 != proto_bc(rootpt)+iter.call_pc ||
           call != iter.callins) :
          (bc_op(call) != BC_CALL && !open_consumer)) ||
          (!open_producer && !open_consumer && bc_b(call) != nresults+1u) ||
          (open_producer && nresults > LJ_TRACE_ARM64_LUA_LEAF_MAX_RESULTS) ||
          (open_consumer && nresults != 1u) ||
          (nresults > 1u && (i != 0u || recorded_depth != 1u)) ||
          (nresults > 2u && !open_producer) ||
          (!open_consumer && !bc_c(call)) ||
          (MSize)bc_a(call)+callnargs+1u+LJ_FR2 > limit ||
          (open_consumer && consumer_entry && i != 0u))
        return 0;
      if (forwarded && (bc_op(call) != BC_CALL || bc_b(call) != 2u ||
			callnargs != forwarded_nargs)) return 0;
      if (open_producer ?
          (MSize)bc_a(call)+nresults > limit :
          (MSize)bc_a(call)+nresults+LJ_FR2 > parentpt->framesize)
        return 0;
      if (open_producer) open_result_call = 1;
      if (parentpt == rootpt && open_consumer) open_consumer_call = 1;
    }
    calls[i] = call;
    depth++;
    if (parentpt == rootpt) {
      if (i+1u+(MSize)(isvarg && !varg_setup) != recorded_depth)
        return 0;
      break;
    }
    if (i+1u >= LJ_TRACE_ARM64_MAX_LEAF_DEPTH) return 0;
    frame = caller;
  }
  if (depth + (MSize)(isvarg && !varg_setup) != recorded_depth ||
      parentpt != rootpt) return 0;
	  nresults = lj_trace_arm64_lua_leaf_nresults(fn);
  if (!nresults || (depth > 1u && nresults != 1u)) return 0;
  /* A fixed pair is admitted only for the direct root-to-leaf frame. Every
  ** nested captured call in this checkpoint remains a one-result call. */
  if (depth == 1u) {
    call = calls[0];
    if ((bc_b(call) != nresults+1u &&
         !(bc_op(call) == BC_CALL && bc_b(call) == 0u &&
           nresults <= LJ_TRACE_ARM64_LUA_LEAF_MAX_RESULTS &&
           open_result_call)) ||
        (open_result_call ? (MSize)bc_a(call)+nresults :
         (MSize)bc_a(call)+nresults+LJ_FR2) >
          (MSize)rootpt->framesize+
            (open_result_call && bc_c(call) == 1u ? LJ_FR2 : 0u))
      return 0;
  } else {
    for (i = 0; i < depth; i++)
      if (bc_b(calls[i]) != 2u) return 0;
  }
  if (isvarg) {
    MSize expected = bc_c(calls[0])-1u+1u+LJ_FR2;
    if (vargslots != expected ||
        frame_func(physicalframe) != fn ||
        !trace_pc_in_proto_range(currentreturnpc, proto_bc(currentparentpt),
                                 currentparentpt->sizebc) ||
        bc_op((BCIns)la_load32_acq((const uint32_t *)(currentreturnpc-1))) !=
          BC_CALL)
      return 0;
  } else if (varg_setup) {
    /* Preflight sees FUNCV before rec_func_vararg has copied the caller
    ** function/arguments and shifted J->base by this exact synthetic extent. */
    vargslots = bc_c(calls[0])-1u+1u+LJ_FR2;
  }
  base = 1u+LJ_FR2;
  for (i = depth; i-- > 0; )
    base += bc_a(calls[i])+1u+LJ_FR2;
  base += vargslots;
  jitbase = base-(varg_setup ? vargslots : 0u);
  if (base >= LJ_MAX_JSLOTS || J->baseslot != jitbase ||
      J->base != J->slot+jitbase ||
      owner->base != currentcaller+1u+bc_a(calls[0])+1u+LJ_FR2+
                     (isvarg ? vargslots : 0u))
    return 0;
  if (frame_slots_live) {
    link = J->slot[jitbase-1u];
    if ((link & (TREF_FRAME|TREF_CONT)) != TREF_FRAME) return 0;
    /* snapshot_slots materializes a frame link as a KNUM containing its raw
    ** return PC. Accept only that exact link or the initial empty marker. */
    ref = tref_ref(link);
    if (isvarg && !varg_setup) {
      TRef lower = J->slot[jitbase-vargslots-1u];
      TRef lowerfn = J->slot[jitbase-vargslots-1u-LJ_FR2];
      TRef upperfn = J->slot[jitbase-1u-LJ_FR2];
      IRRef lowerref = tref_ref(lower);
      if ((ref && (!tref_isk(link) || ref < J->cur.nk ||
                   ref+1u >= REF_TRUE || ref+1u >= J->cur.nins ||
                   J->cur.ir[ref].o != IR_KNUM ||
                   J->cur.ir[ref+1u].tv.u64 != physicalframe->u64)) ||
          (lower & (TREF_FRAME|TREF_CONT)) != TREF_FRAME ||
          (lowerref == 0 ? lower != TREF_FRAME :
           (!tref_isk(lower) || lowerref < J->cur.nk ||
            lowerref+1u >= REF_TRUE || lowerref+1u >= J->cur.nins ||
            J->cur.ir[lowerref].o != IR_KNUM ||
            J->cur.ir[lowerref+1u].tv.u64 != currentframe->u64)) ||
          lowerfn != upperfn) {
        return 0;
      }
    } else if (ref && (!tref_isk(link) || ref < J->cur.nk ||
                       ref+1u >= REF_TRUE ||
                       J->cur.ir[ref].o != IR_KNUM ||
                       J->cur.ir[ref+1u].tv.u64 != currentframe->u64)) {
      return 0;
    }
    callee = J->slot[(varg_setup ? jitbase : base)-1u-LJ_FR2];
    ref = tref_ref(callee);
    if (!tref_isfunc(callee)) return 0;
    if (tref_isk(callee)) {
      if (ref < J->cur.nk || ref >= REF_TRUE ||
          J->cur.ir[ref].o != IR_KGC ||
          ir_kgc_acq(&J->cur.ir[ref]) != obj2gco(fn)) return 0;
    } else {
      IRRef guard;
      int exact = 0;
      for (guard = REF_FIRST; guard < J->cur.nins; guard++) {
        IRIns *ir = &J->cur.ir[guard];
        IRRef constant;
        if (ir->o != IR_EQ || ir->t.irt != (IRT_FUNC|IRT_GUARD) ||
            (ir->op1 != ref && ir->op2 != ref)) continue;
        constant = ir->op1 == ref ? ir->op2 : ir->op1;
        if (constant >= J->cur.nk && constant < REF_TRUE &&
            J->cur.ir[constant].o == IR_KGC &&
            ir_kgc_acq(&J->cur.ir[constant]) == obj2gco(fn)) {
          exact = 1;
          break;
        }
      }
      if (!exact) return 0;
    }
  }
  if (J->fn == frame_func(currentcaller) && J->pt == funcproto(J->fn) &&
      J->pc == currentreturnpc-1 &&
      recorded_depth == depth+(MSize)(isvarg && !varg_setup) &&
      (J->maxslot == bc_c(calls[0])-1u ||
       (open_consumer_call && J->maxslot >= 1u &&
        J->maxslot <= LJ_TRACE_ARM64_LUA_LEAF_MAX_RESULTS)))
    return 1;
  if (recorded_depth == depth+(MSize)(isvarg && !varg_setup) &&
      trace_arm64_lua_leaf_returned_call(J, owner, fn, pc)) return 1;
  /* CALLMT replaces the exact zero-formal forwarder's vararg frame with its
  ** immutable fixed target. The target is now physically adjacent to the
  ** root caller, so validate both source identities and every copied arg. */
  if (depth == 1u && recorded_depth == 1u && !isvarg && !varg_setup &&
      J->fn && isluafunc(J->fn) && J->fn != fn &&
      J->pt == funcproto(J->fn) && J->pc &&
      trace_pc_in_proto_range(J->pc, proto_bc(J->pt), J->pt->sizebc) &&
      bc_op((BCIns)la_load32_acq((const uint32_t *)J->pc)) == BC_CALLMT &&
      bc_a((BCIns)la_load32_acq((const uint32_t *)J->pc)) == 0u &&
      bc_b((BCIns)la_load32_acq((const uint32_t *)J->pc)) == 0u &&
      bc_c((BCIns)la_load32_acq((const uint32_t *)J->pc)) == 0u &&
      J->framedepth == 1 && J->maxslot == funcproto(fn)->numparams &&
      bc_op(calls[0]) == BC_CALL && bc_b(calls[0]) == 2u &&
      bc_c(calls[0]) == funcproto(fn)->numparams+1u &&
      (MSize)bc_a(calls[0])+1u+LJ_FR2+funcproto(fn)->numparams <=
	rootpt->framesize &&
      currentcaller+bc_a(calls[0])+2u+LJ_FR2+funcproto(fn)->numparams <=
	stacklimit &&
      tvisfunc(&currentcaller[bc_a(calls[0])+1u]) &&
      funcV(&currentcaller[bc_a(calls[0])+1u]) == fn &&
      lj_trace_arm64_lua_leaf_forward_call(J->fn, fn,
					    funcproto(fn)->numparams) &&
      (uintptr_t)owner->base + funcproto(fn)->numparams*sizeof(TValue) <= stackhi) {
    MSize i;
    for (i = 0; i < funcproto(fn)->numparams; i++)
      if (tv_rawload_acq(&owner->base[i]) !=
          tv_rawload_acq(&currentcaller[bc_a(calls[0])+2u+LJ_FR2+i]))
        break;
    if (i == funcproto(fn)->numparams) return 1;
  }
  return J->fn == fn && J->pt == pt;
}


/* A terminal CALLT removes the root Lua frame before the recorder dispatches
** the callee. Certify that one transition from the exact root source and
** specialized target, then bind the surviving physical frame to the caller
** CALL which entered that root. The ordinary frame-chain proof above cannot
** represent this shape because the tail-called root has no physical frame. */
static int trace_arm64_lua_leaf_tail_frame(jit_State *J, lua_State *owner,
                                    GCproto *rootpt, GCfunc *fn,
                                    const BCIns *pc)
{
  const TValue *physicalframe, *caller;
  const BCIns *returnpc;
  GCproto *pt, *callerpt;
  GCfunc *callerfn;
  TValue *stackbase, *stacklimit;
  uintptr_t stacklo, stackhi, baseaddr, frameaddr, calleraddr;
  MSize callpos;
  BCIns outercall, innercall;
  BCReg outera;
  TRef callee;
  IRRef ref, guard;
  int exact;

  if (!owner || !fn || !isluafunc(fn) || !rootpt || !pc ||
      J->parent != 0 || J->exitno != 0 || J->framedepth != 0 ||
      J->retdepth != 0 || J->postproc != LJ_POST_NONE ||
      J->cur.traceno == 0 || J->cur.root != 0 ||
      trace_startptgco_acq(&J->cur) != obj2gco(rootpt) ||
      bc_op(trace_startins_acq(&J->cur)) != BC_FUNCF ||
      !trace_root_funcf_shape(rootpt, trace_startpc_acq(&J->cur),
                              trace_startins_acq(&J->cur)))
    return 0;
  callpos = rootpt->sizebc-1u;

  pt = funcproto(fn);
  if (!trace_pc_in_proto_range(pc, proto_bc(pt), pt->sizebc) ||
      !lj_trace_arm64_lua_leaf(fn) ||
      trace_arm64_lua_leaf_nresults(pt) != 1u)
    return 0;

  /* The interpreter's current child frame is the reused root frame. Check
  ** its stack address before decoding the Lua caller frame below. */
  stackbase = mref_acq(owner->stack, TValue);
  stacklimit = mref_acq(owner->maxstack, TValue);
  stacklo = (uintptr_t)stackbase;
  stackhi = (uintptr_t)stacklimit;
  baseaddr = (uintptr_t)owner->base;
  if (!stackbase || !stacklimit || stackhi <= stacklo ||
      baseaddr < stacklo || baseaddr >= stackhi ||
      baseaddr-stacklo < sizeof(TValue) ||
      (baseaddr-stacklo) % sizeof(TValue) != 0)
    return 0;
  frameaddr = baseaddr-sizeof(TValue);
  physicalframe = (const TValue *)frameaddr;
  if (frame_type(physicalframe) != FRAME_LUA ||
      frame_func(physicalframe) != fn)
    return 0;

  innercall = (BCIns)la_load32_acq(
    (const uint32_t *)&proto_bc(rootpt)[callpos]);
  /* The source recognizer fixes one forwarded formal. The CALLT's recorded
  ** function slot is the exact specialized target, not a free-standing PGC
  ** value inferred from the surviving C stack. */
  if (bc_op(innercall) != BC_CALLT || bc_b(innercall) != 0 ||
      bc_c(innercall) != 2 ||
      (MSize)bc_a(innercall)+1u+LJ_FR2 >= rootpt->framesize ||
      J->baseslot < 1u+LJ_FR2 || J->base != J->slot+J->baseslot)
    return 0;
  callee = J->base[-1-LJ_FR2];
  if (!tref_isfunc(callee)) return 0;
  ref = tref_ref(callee);
  if (tref_isk(callee)) {
    if (ref < J->cur.nk || ref >= J->cur.nins ||
        J->cur.ir[ref].o != IR_KGC ||
        ir_kgc_acq(&J->cur.ir[ref]) != obj2gco(fn)) return 0;
  } else {
    exact = 0;
    for (guard = REF_FIRST; guard < J->cur.nins; guard++) {
      IRIns *ir = &J->cur.ir[guard];
      IRRef constant;
      if (ir->o != IR_EQ || ir->t.irt != (IRT_FUNC|IRT_GUARD) ||
          (ir->op1 != ref && ir->op2 != ref)) continue;
      constant = ir->op1 == ref ? ir->op2 : ir->op1;
      if (constant >= J->cur.nk && constant < REF_TRUE &&
          J->cur.ir[constant].o == IR_KGC &&
          ir_kgc_acq(&J->cur.ir[constant]) == obj2gco(fn)) {
        exact = 1;
        break;
      }
    }
    if (!exact) return 0;
  }
  /* The root frame is gone, but the outer caller's frame remains. Its
  ** function slot and first argument must identify the same root invocation
  ** whose frame was replaced by the tail call. CALLM is allowed only with
  ** the first argument physically present; the fixed root formal ignores
  ** any additional arguments exactly as the interpreter does. */
  returnpc = frame_pc(physicalframe);
  caller = frame_prevl(physicalframe);
  calleraddr = (uintptr_t)caller;
  if (calleraddr < stacklo || calleraddr >= stackhi ||
      calleraddr-stacklo < (1u+LJ_FR2)*sizeof(TValue) ||
      (calleraddr-stacklo) % sizeof(TValue) != 0)
    return 0;
  callerfn = frame_func(caller);
  if (!isluafunc(callerfn)) return 0;
  callerpt = funcproto(callerfn);
  if (!trace_pc_in_proto_range(returnpc, proto_bc(callerpt),
                               callerpt->sizebc) ||
      returnpc == proto_bc(callerpt)) return 0;
  outercall = (BCIns)la_load32_acq((const uint32_t *)(returnpc-1));
  if ((bc_op(outercall) != BC_CALL && bc_op(outercall) != BC_CALLM) ||
      (bc_op(outercall) == BC_CALL &&
       (bc_b(outercall) != 2 || bc_c(outercall) != 2)) ||
      (bc_op(outercall) == BC_CALLM && bc_b(outercall) != 0 &&
       bc_b(outercall) != 2))
    return 0;
  outera = bc_a(outercall);
  if ((MSize)outera+1u+LJ_FR2 >= callerpt->framesize ||
      (MSize)outera+2u+LJ_FR2 >=
        (MSize)(stackhi-calleraddr)/sizeof(TValue)) {
    return 0;
  }
  /* CALLT reuses the caller's function slot for the tail-called function.
  ** The root closure itself is no longer in this physical frame; the exact
  ** source root and guarded CALLT target above prove how this slot changed. */
  if (!tvisfunc(&caller[outera+1u]) ||
      funcV(&caller[outera+1u]) != fn) {
    return 0;
  }
  if (baseaddr != calleraddr+
        ((uintptr_t)1u+(uintptr_t)outera+1u+(uintptr_t)LJ_FR2)*
          sizeof(TValue) ||
      tv_rawload_acq(&owner->base[0]) !=
        tv_rawload_acq(&caller[outera+2u+LJ_FR2])) {
    return 0;
  }
  return 1;
}



static int trace_arm64_root_recorder_preflight(jit_State *J,
	const BCIns *pc, lua_State **ownerp, GCfunc **fnp)
{
  lua_State *owner = jit_owner_l_acq(J);
  global_State *g;
  GCfunc *fn;
  GCproto *pt;
  TraceState state;
  *ownerp = owner;
  *fnp = NULL;
  if (owner == NULL)
    return 0;
  g = G(owner);
  if (g == NULL || g != J2G(J) || L2J(owner) != J ||
      jit_owner_l_acq(J) != owner || !lj_jit_token_held_l(owner, J) ||
      (lj_tg_hookmask_combined_load(g, L2TG(owner)) &
	(HOOK_GC|HOOK_VMEVENT)) != 0 || J->parent != 0 || J->exitno != 0)
    return 0;
  state = lj_trace_state_load(J);
  if (state == LJ_TRACE_START) {
    BCIns ins;
    fn = curr_func(owner);
    if (!isluafunc(fn))
      return 0;
    pt = funcproto(fn);
    if (!trace_pc_in_proto_range(pc, proto_bc(pt), pt->sizebc))
      return 0;
    ins = (BCIns)la_load32_acq((const uint32_t *)pc);
    /* A PROTO_NOJIT FUNCF reaches this preflight from the hot-call
    ** dispatcher before trace_start() can lazily patch it to IFUNCF. Let
    ** only the exact function-entry generation reach that existing patch
    ** path; JIT-enabled functions still need the full source proof here. */
    if (proto_jit_disabled_acq(pt) && bc_op(ins) == BC_FUNCF) {
      if (pc != proto_bc(pt))
	return 0;
    } else if (!trace_root_arm64_generation_valid(pt, pc, ins)) {
      return 0;
    }
  } else if (state == LJ_TRACE_RECORD) {
    GCobj *startpt = trace_startptgco_acq(&J->cur);
    const BCIns *startpc = trace_startpc_acq(&J->cur);
    BCIns startins = trace_startins_acq(&J->cur);
    GCproto *rootpt;
    if (J->cur.traceno == 0 || J->cur.root != 0 || startpt == NULL ||
	!checkptrGC(startpt) || startpt->gch.gct != (uint32_t)~LJ_TPROTO) {
      return 0;
    }
    rootpt = gco2pt(startpt);
    fn = curr_func(owner);
    if (isluafunc(fn)) {
      pt = funcproto(fn);
      if (!trace_pc_in_proto_range(pc, proto_bc(pt), pt->sizebc))
        return 0;
      if (pt != rootpt) {
        int accepted;
        accepted = (bc_op(startins) == BC_FUNCF &&
            trace_arm64_lua_leaf_tail_frame(J, owner, rootpt, fn, pc)) ||
          (bc_op(startins) == BC_FUNCF &&
            trace_arm64_lua_leaf_returned_call(J, owner, fn, pc)) ||
          trace_arm64_lua_leaf_frame(J, owner, rootpt, fn, pc);
        if (!accepted) return 0;
      }
    } else {
#if LJ_HASJIT_FFI_CALLXS || defined(LUAJIT_MT_ARM64_JIT_EXPERIMENTAL)
      const BCIns *fnpc = mref_acq(fn->c.pc, const BCIns);
      uint32_t ffid = lj_func_ffid_acq(fn);
      BCIns ins;
      if (fnpc == NULL || pc != fnpc)
	return 0;
#if defined(LUAJIT_MT_ARM64_JIT_EXPERIMENTAL)
      if (ffid == FF_rawset) {
	const BCIns *returnpc;
	BCIns call;
	/* Only a fixed three-argument call in this root, with zero or one
	** result, has a certified rooted store and caller return. */
	if (!frame_islua(owner->base-1)) return 0;
	returnpc = frame_pc(owner->base-1);
	if (!trace_pc_in_proto_range(returnpc, proto_bc(rootpt),
		rootpt->sizebc) || returnpc == proto_bc(rootpt))
	  return 0;
	call = (BCIns)la_load32_acq((const uint32_t *)(returnpc-1));
	if (bc_op(call) != BC_CALL || bc_c(call) != 4 ||
	    (bc_b(call) != 1 && bc_b(call) != 2) ||
	    (J->postproc == LJ_POST_NONE &&
	     (J->pc != returnpc-1 || J->framedepth != 1 || J->maxslot != 3)))
	  return 0;
      } else if (ffid == FF_string_sub) {
        const BCIns *returnpc;
        BCIns call;
        if ((bc_op(startins) != BC_LOOP && bc_op(startins) != BC_FORL) ||
            !frame_islua(owner->base-1)) return 0;
        returnpc = frame_pc(owner->base-1);
        if (!trace_pc_in_proto_range(returnpc, proto_bc(rootpt), rootpt->sizebc) ||
            returnpc == proto_bc(rootpt)) return 0;
        call = (BCIns)la_load32_acq((const uint32_t *)(returnpc-1));
        if (bc_op(call) != BC_CALL || bc_b(call) != 2u ||
            (bc_c(call) != 3u && bc_c(call) != 4u) ||
            (MSize)bc_a(call)+bc_c(call)+LJ_FR2 > rootpt->framesize ||
            (J->postproc == LJ_POST_NONE &&
             (J->pc != returnpc-1 || J->framedepth != 1 ||
              J->maxslot != bc_c(call)-1u)))
          return 0;
      } else if (ffid == FF_string_byte) {
	const BCIns *returnpc;
	BCIns call;
	unsigned nargs;
	/* string.byte's recorder reads one string and optional start/end indices.
	** Fixed results must fit the caller frame. Each byte's length/offset
	** guards are separately checked in semantic IR and post-RA admission. */
	if ((bc_op(startins) != BC_LOOP && bc_op(startins) != BC_FORL) ||
	    !frame_islua(owner->base-1)) return 0;
	returnpc = frame_pc(owner->base-1);
	if (!trace_pc_in_proto_range(returnpc, proto_bc(rootpt), rootpt->sizebc) ||
	    returnpc == proto_bc(rootpt)) return 0;
	call = (BCIns)la_load32_acq((const uint32_t *)(returnpc-1));
	if (bc_op(call) != BC_CALL ||
	    bc_c(call) < 2 || bc_c(call) > 4 || bc_b(call) < 2 ||
	    (MSize)bc_a(call)+bc_b(call)-1u > rootpt->framesize)
	  return 0;
	nargs = bc_c(call)-1u;
	if (nargs < 1 || nargs > 3 ||
	    (MSize)bc_a(call)+nargs+1u+LJ_FR2 > rootpt->framesize ||
	    (J->postproc == LJ_POST_NONE &&
	     (J->pc != returnpc-1 || J->framedepth != 1 ||
	      J->maxslot != nargs))) return 0;
      } else if (ffid == FF_string_char) {
	const BCIns *returnpc;
	BCIns call;
	/* The fixed one-argument form lowers to a guarded byte formatter. */
	if ((bc_op(startins) != BC_LOOP && bc_op(startins) != BC_FORL) ||
	    !frame_islua(owner->base-1)) return 0;
	returnpc = frame_pc(owner->base-1);
	if (!trace_pc_in_proto_range(returnpc, proto_bc(rootpt), rootpt->sizebc) ||
	    returnpc == proto_bc(rootpt)) return 0;
	call = (BCIns)la_load32_acq((const uint32_t *)(returnpc-1));
	if (bc_op(call) != BC_CALL || bc_b(call) != 2u || bc_c(call) != 2u ||
	    (MSize)bc_a(call)+2u+LJ_FR2 > rootpt->framesize ||
	    (J->postproc == LJ_POST_NONE &&
	     (J->pc != returnpc-1 || J->framedepth != 1 || J->maxslot != 1)))
	  return 0;
      } else if (ffid == FF_tostring) {
	const BCIns *returnpc;
	BCIns call;
	/* The string case of tostring is a pure identity operation: recff_tostring
	** passes its already-guarded string argument through unchanged and ignores
	** the string metatable. Numeric formatting and __tostring are excluded. */
	if ((bc_op(startins) != BC_LOOP && bc_op(startins) != BC_FORL) ||
	    !frame_islua(owner->base-1)) return 0;
	returnpc = frame_pc(owner->base-1);
	if (!trace_pc_in_proto_range(returnpc, proto_bc(rootpt), rootpt->sizebc) ||
	    returnpc == proto_bc(rootpt)) return 0;
	call = (BCIns)la_load32_acq((const uint32_t *)(returnpc-1));
	if (bc_op(call) != BC_CALL || bc_b(call) != 2 || bc_c(call) != 2 ||
	    (MSize)bc_a(call)+2u+LJ_FR2 > rootpt->framesize ||
	    (J->postproc == LJ_POST_NONE &&
	     (J->pc != returnpc-1 || J->framedepth != 1 || J->maxslot != 1)))
	  return 0;
      } else if (ffid == FF_tonumber) {
	const BCIns *returnpc;
	BCIns call;
	/* Only one numeric argument is an identity operation in recff_tonumber.
	** String parsing, cdata conversion, and the optional-base form retain
	** their existing interpreter/recorder behavior. */
	if ((bc_op(startins) != BC_LOOP && bc_op(startins) != BC_FORL) ||
	    !frame_islua(owner->base-1)) return 0;
	returnpc = frame_pc(owner->base-1);
	if (!trace_pc_in_proto_range(returnpc, proto_bc(rootpt), rootpt->sizebc) ||
	    returnpc == proto_bc(rootpt)) return 0;
	call = (BCIns)la_load32_acq((const uint32_t *)(returnpc-1));
	if (bc_op(call) != BC_CALL || bc_b(call) != 2u || bc_c(call) != 2u ||
	    (MSize)bc_a(call)+2u+LJ_FR2 > rootpt->framesize ||
	    (J->postproc == LJ_POST_NONE &&
	     (J->pc != returnpc-1 || J->framedepth != 1 || J->maxslot != 1)))
	  return 0;
      } else if (lj_ff_is_bit_scalar(ffid) ||
                 ffid == FF_math_floor || ffid == FF_math_ceil ||
                 ffid == FF_math_sqrt || ffid == FF_math_abs ||
                 ffid == FF_math_min || ffid == FF_math_max ||
                 ffid == FF_math_log || ffid == FF_math_log10 ||
                 ffid == FF_math_exp || ffid == FF_math_sin ||
                 ffid == FF_math_cos || ffid == FF_math_tan ||
                 ffid == FF_math_asin || ffid == FF_math_acos ||
                 ffid == FF_math_atan || ffid == FF_math_sinh ||
                 ffid == FF_math_cosh || ffid == FF_math_tanh ||
                 ffid == FF_math_atan2 || ffid == FF_math_pow ||
                 ffid == FF_math_ldexp) {
	const BCIns *returnpc;
	BCIns call;
	unsigned nargs;
	unsigned minargs = (ffid >= FF_bit_lshift && ffid <= FF_bit_ror) ? 2 : 1;
        int math_unary = ffid == FF_math_floor || ffid == FF_math_ceil ||
                         ffid == FF_math_sqrt || ffid == FF_math_abs ||
                         ffid == FF_math_log10 || ffid == FF_math_exp ||
                         ffid == FF_math_sin || ffid == FF_math_cos ||
                         ffid == FF_math_tan || ffid == FF_math_asin ||
                         ffid == FF_math_acos || ffid == FF_math_atan ||
                         ffid == FF_math_sinh || ffid == FF_math_cosh ||
                         ffid == FF_math_tanh;
        int math_binary = ffid == FF_math_atan2 || ffid == FF_math_pow ||
                          ffid == FF_math_ldexp;
        int math_minmax = ffid == FF_math_min || ffid == FF_math_max;
	if (math_minmax) minargs = 1;
	/* These recorders return a scalar. Pure libm helpers retain the native
	** phase lease and require a separate allocated call-clobber proof. Admit an
	** ordinary CALL or a CALLM with one trailing scalar from this root.
	** An all-results return is still exactly one result. Tail calls and
	** nested Lua frames keep their separate limits. */
	if ((bc_op(startins) != BC_LOOP && bc_op(startins) != BC_FORL) ||
	    !frame_islua(owner->base-1)) return 0;
	returnpc = frame_pc(owner->base-1);
	if (!trace_pc_in_proto_range(returnpc, proto_bc(rootpt), rootpt->sizebc) ||
	    returnpc == proto_bc(rootpt)) return 0;
	call = (BCIns)la_load32_acq((const uint32_t *)(returnpc-1));
	if (bc_op(call) == BC_CALL && bc_c(call) != 0)
	  nargs = bc_c(call)-1u;
	else if (bc_op(call) == BC_CALLM)
	  nargs = bc_c(call)+1u;
	else return 0;
	if (nargs < minargs || (math_unary && nargs != 1) ||
            (math_binary && nargs != 2) ||
            (ffid == FF_math_log && nargs > 2) || bc_b(call) > 2 ||
	    (MSize)bc_a(call)+nargs+1u+LJ_FR2 > rootpt->framesize ||
	    (J->postproc == LJ_POST_NONE &&
	     (J->pc != returnpc-1 || J->framedepth != 1 ||
	      J->maxslot != nargs))) return 0;
      } else

#endif
      {
#if LJ_HASJIT_FFI_CALLXS
	if (ffid != FF_ffi_meta___call) return 0;
#else
	return 0;
#endif
      }
      ins = (BCIns)la_load32_acq((const uint32_t *)pc);
      if (lj_ff_is_bit_scalar(ffid) || ffid == FF_string_byte ||
          ffid == FF_string_char ||
          ffid == FF_string_sub || ffid == FF_tostring ||
          ffid == FF_tonumber ||
          ffid == FF_math_floor ||
          ffid == FF_math_ceil || ffid == FF_math_sqrt ||
          ffid == FF_math_abs || ffid == FF_math_min ||
          ffid == FF_math_max || ffid == FF_math_log ||
          ffid == FF_math_log10 || ffid == FF_math_exp ||
          ffid == FF_math_sin || ffid == FF_math_cos ||
          ffid == FF_math_tan || ffid == FF_math_asin ||
          ffid == FF_math_acos || ffid == FF_math_atan ||
          ffid == FF_math_sinh || ffid == FF_math_cosh ||
          ffid == FF_math_tanh || ffid == FF_math_atan2 ||
          ffid == FF_math_pow || ffid == FF_math_ldexp) {
	uintptr_t lo = (uintptr_t)&G2GG(g)->bcff[0], at = (uintptr_t)pc;
	uintptr_t bytes = sizeof(G2GG(g)->bcff);
	/* Assembly fast functions use the universe's immutable synthetic
	** bytecode slots, not BC_FUNCC. Verify the exact slot before recording. */
	if (at < lo || at-lo >= bytes || (at-lo) % sizeof(BCIns) ||
	    ins != BCINS_AD(BC__MAX+(at-lo)/sizeof(BCIns), 0, 0)) return 0;
      } else if (bc_op(ins) != BC_FUNCC)
	return 0;
      if (J->postproc == LJ_POST_NONE) {
        /* An admitted exact call enters its recorder fast function before
        ** producing its effect and the pending caller return. */
        if (J->fn == NULL || !isluafunc(J->fn) ||
	    funcproto(J->fn) != rootpt || J->pt != rootpt)
	  return 0;
      } else {
        /* A recorded fast-function return has one transient C frame before
        ** LJ_POST_FFRETRY restores the surrounding Lua recorder view. */
        if (J->postproc != LJ_POST_FFRETRY || J->fn != fn || J->pt != NULL)
	  return 0;
      }
      pt = NULL;
#else
      return 0;
#endif
    }
    if (!trace_root_arm64_generation_valid(rootpt, startpc, startins) ||
	!trace_pc_in_proto_range(startpc, proto_bc(rootpt), rootpt->sizebc) ||
	(BCIns)la_load32_acq((const uint32_t *)startpc) != startins)
	return 0;
  } else {
    return 0;
  }
  if (jit_owner_l_acq(J) != owner || !lj_jit_token_held_l(owner, J))
    return 0;
  *fnp = fn;
  return 1;
}
#endif

#if defined(LJ_TRACE_TEST_HELPERS) && defined(LJ_ARM64_SIDE_ASM_TEST)
/* Dedicated fail-closed test ingress for the one armed first-side assembler
** probe. Repeat the complete owner/generation proof on every recorder
** dispatch; no ordinary helper build or unarmed side can take this path. */
static int trace_arm64_side_asm_test_preflight(jit_State *J,
	const BCIns *pc, lua_State **ownerp)
{
  lua_State *owner = jit_owner_l_acq(J);
  TraceState state = lj_trace_state_load(J);
  const BCIns *continuation;
  *ownerp = owner;
  if (owner == NULL ||
	!lj_asm_arm64_test_side_probe_active(J->parent, J->exitno) ||
	!lj_jit_token_held_l(owner, J))
    return 0;
  if (state == LJ_TRACE_START)
    continuation = pc;
  else if (state == LJ_TRACE_RECORD)
    continuation = trace_startpc_acq(&J->cur);
  else
    return 0;
	return continuation != NULL &&
	lj_trace_arm64_first_side_loop_valid(
	  J, owner, J->parent, J->exitno, continuation, pc,
	  LJ_TRACE_ARM64_SIDE_CONTEXT_OWNER);
}
#endif

#if !LJ_ARM64_JIT_FIRST_SIDE_RECORDER_FAIL_CLOSED || \
    (defined(LJ_TRACE_TEST_HELPERS) && \
     defined(LJ_ARM64_FIRST_SIDE_PUBLISH_TEST))
/* Revalidate the token-owned exact first-side generation on every recorder
** dispatch. START has not initialized scratch; RECORD must retain the exact
** synthetic-JMP child identity produced by lj_record_setup(). */
static int trace_arm64_first_side_recorder_preflight(jit_State *J,
	const BCIns *pc, lua_State **ownerp)
{
  lua_State *owner = jit_owner_l_acq(J);
  TraceState state = lj_trace_state_load(J);
  const BCIns *continuation;
  *ownerp = owner;
  if (owner == NULL || !lj_jit_token_held_l(owner, J))
    return 0;
  if (state == LJ_TRACE_START)
    continuation = pc;
  else if (state == LJ_TRACE_RECORD)
    continuation = trace_startpc_acq(&J->cur);
  else
    return 0;
	{
	  int ok = continuation != NULL && lj_trace_arm64_first_side_loop_valid(
	  J, owner, J->parent, J->exitno, continuation, pc,
	  LJ_TRACE_ARM64_SIDE_CONTEXT_OWNER);
	  return ok;
	}
}
#endif

#if defined(LJ_TRACE_TEST_HELPERS) && \
    defined(LJ_ARM64_FIRST_SIDE_PUBLISH_TEST)
/* The one-shot seam adds observation state, never production authority. */
static int trace_arm64_first_side_publish_test_preflight(jit_State *J,
	const BCIns *pc, lua_State **ownerp)
{
  if (!trace_arm64_first_side_publish_test_active(
	J, J->parent, J->exitno)) {
    *ownerp = jit_owner_l_acq(J);
    return 0;
  }
  return trace_arm64_first_side_recorder_preflight(J, pc, ownerp);
}
#endif
#endif

/* A bytecode instruction is about to be executed. Record it. */
void lj_trace_ins(jit_State *J, const BCIns *pc)
{
#if LJ_ARM64_JIT_ROOT_RECORDER_FAIL_CLOSED
  /* Defensive recorder ingress: direct/stale dispatch must not be able to
  ** bypass lj_trace_hot() and leave an unpublished token-owned trace behind. */
  lua_State *owner = jit_owner_l_acq(J);
  UNUSED(pc);
  UNUSED(trace_state);  /* Keep the complete recorder compiled for this gate. */
  trace_arm64_abort_exact_owner(J, owner);
  return;
#else
#if LJ_TARGET_ARM64
  lua_State *L;
  GCfunc *recordfn = NULL;
#else
  lua_State *L = J->L;
#endif
  int errcode;
  TraceEventPark park;
  TraceEventPark *outer_park;
#if LJ_TARGET_ARM64
#if defined(LJ_TRACE_TEST_HELPERS) && \
    defined(LJ_ARM64_FIRST_SIDE_PUBLISH_TEST)
  if (J->parent != 0) {
    if (!trace_arm64_first_side_publish_test_preflight(J, pc, &L)) {
      trace_arm64_first_side_publish_test_cancel(J);
      trace_arm64_abort_exact_owner(J, L);
      return;
    }
  } else
#elif defined(LJ_TRACE_TEST_HELPERS) && defined(LJ_ARM64_SIDE_ASM_TEST)
  if (J->parent != 0) {
    if (!trace_arm64_side_asm_test_preflight(J, pc, &L)) {
      trace_arm64_abort_exact_owner(J, L);
      return;
    }
  } else
#elif !LJ_ARM64_JIT_FIRST_SIDE_RECORDER_FAIL_CLOSED
  if (J->parent != 0) {
    if (!trace_arm64_first_side_recorder_preflight(J, pc, &L)) {
      trace_arm64_abort_exact_owner(J, L);
      return;
    }
  } else
#endif
  if (!trace_arm64_root_recorder_preflight(J, pc, &L, &recordfn)) {
    trace_arm64_abort_exact_owner(J, L);
    return;
  }
#endif
  /* Note: J->L must already be set. pc is the true bytecode PC here. */
  J->pc = pc;
#if LJ_TARGET_ARM64
  J->fn = recordfn != NULL ? recordfn : curr_func(L);
#else
  J->fn = curr_func(L);
#endif
  J->pt = isluafunc(J->fn) ? funcproto(J->fn) : NULL;
  outer_park = TRACE_EVENT_PARK_SUPPORTED ? trace_event_park : NULL;
  park.owner = L;
  park.detached = 0;
  for (;;) {
    park.active = 0;
    if (TRACE_EVENT_PARK_SUPPORTED)
      trace_event_park = &park;
    errcode = lj_vm_cpcall(L, NULL, (void *)J, trace_state);
    if (TRACE_EVENT_PARK_SUPPORTED)
      trace_event_park = outer_park;
    if (errcode == 0)
      break;
    if (park.detached)
      lj_err_throw(L, errcode);  /* The peer may already own all scratch. */
    /* Recorder failures use an integer LJ_TRERR_* object and are consumed by
    ** trace_state() on the next protected entry. An external VM error (notably
    ** STOPREQ from a native publication boundary) carries its ordinary Lua
    ** error object. Re-entering cpcall with that pending unwind can only throw
    ** again, stranding the recorder token in an infinite ERR loop. We are now
    ** between trace_state() invocations, so discard unpublished owner state
    ** before propagating the original error to the surrounding Lua pcall. */
    if (errcode != LUA_ERRRUN || !tvisnumber(L->top - 1)) {
      LJOSerrState oserr;
      /* cpcall has restored the error-edge errno/LastError pair. Recorder
      ** cleanup may call allocators, dispatch rebuilds or platform teardown;
      ** carry the authoritative pair across it before throwing outward. */
      lj_oserr_save(&oserr);
      lj_trace_abort_owner(L);
      lj_oserr_restore(&oserr);
      lj_err_throw(L, errcode);
    }
    lj_trace_state_store_active(J, LJ_TRACE_ERR);
  }
#endif
}

static int trace_hot_root_start_valid(const BCIns *pc)
{
  /* Hotcount events are edge-triggered against mutable bytecode. Another
  ** thread may publish a JIT or disabled variant while this TG is reaching
  ** the recorder. Only unpatched root-start bytecodes may enter
  ** rec_setup_root(); patched bytecode should redispatch normally.
  */
  BCOp op = bc_op((BCIns)la_load32_acq((uint32_t *)pc));
#if LJ_TARGET_ARM64
  return op == BC_LOOP ||
         (op == BC_ITERL && !LJ_ARM64_JIT_ITERL_RECORDER_FAIL_CLOSED) ||
	 (op == BC_FORL && !LJ_ARM64_JIT_FORL_RECORDER_FAIL_CLOSED) ||
	 (op == BC_FUNCF && !LJ_ARM64_JIT_FUNCF_RECORDER_FAIL_CLOSED);
#else
  return op == BC_FORL || op == BC_ITERL || op == BC_ITERN ||
	 op == BC_LOOP || op == BC_FUNCF;
#endif
}

/* A hotcount triggered. Start recording a root trace. */
void LJ_FASTCALL lj_trace_hot(jit_State *J, const BCIns *pc, lua_State *L)
{
  /* Note: pc is the interpreter bytecode PC here. It's offset by 1. */
  global_State *g = J2G(J);
  ERRNO_SAVE
  trace_test_admission_inject(L, J, pc, LJ_TRACE_TEST_ADMISSION_ENTRY);
  /* vm_hotloop reaches C only after its counter subtraction and deliberately
  ** does not skip or route the underflowing bytecode through vm_safepoint.
  ** Service both counted handshakes and profile-only signals here before the
  ** counter reset or any recorder-token acquisition. */
  if (lj_safepoint_owner_poll_pending(L))
    (void)lj_safepoint_ack_check(L);
  /* Reset hotcount. */
  (void)hotcount_setl(g, L, pc,
	(HotCount)((uint32_t)jit_param_acq(J, JIT_P_hotloop)*HOTCOUNT_LOOP));
#if LJ_ARM64_JIT_ROOT_RECORDER_FAIL_CLOSED
  /* Compile the complete JIT surface without permitting recorder ownership,
  ** trace publication, or native entry when ARM64 recording is disabled. */
  UNUSED(L);
  ERRNO_RESTORE
  return;
#endif
#if LJ_TARGET_ARM64
  /* Reject a stale/non-admitted hot edge before acquiring the recorder token,
  ** then repeat the acquire check below after token publication. */
  if (!trace_hot_root_start_valid(pc-1)) {
    ERRNO_RESTORE
    return;
  }
#endif
  /* Only start a new trace if not recording or inside __gc call or vmevent. */
  if ((jit_flags_acq(J) & JIT_F_ON) &&
      lj_trace_state_load(J) == LJ_TRACE_IDLE &&
      !(lj_tg_hookmask_combined_load(g, L2TG(L)) &
	(HOOK_GC|HOOK_VMEVENT)) &&
      lj_jit_trace_stream_idle(g) &&
      lj_jit_token_try_l(L, J)) {
    jit_owner_l_rel(J, L);
    trace_test_admission_inject(L, J, pc,
				LJ_TRACE_TEST_ADMISSION_AFTER_TOKEN);
    /* Close the pre-admission check/token-CAS race without acknowledging while
    ** an otherwise disposable IDLE token is published. A late STOPREQ may
    ** throw, so clear both the low token and J->L before entering the checked
    ** owner path. A non-throwing request abandons this hot edge and lets normal
    ** dispatch retry later. */
    if (lj_safepoint_owner_poll_pending(L)) {
      lj_jit_token_release_l(L, J);
      trace_test_admission_note_clean_release(L, J);
      (void)lj_safepoint_ack_check(L);
      ERRNO_RESTORE
      return;
    }
    /* Close the idle-snapshot/token-CAS race. A standalone terminal may have
    ** published before releasing the low token we just acquired. */
    if (!lj_jit_trace_stream_idle(g)) {
      lj_jit_token_release_l(L, J);
      ERRNO_RESTORE
      return;
    }
    if (!trace_hot_root_start_valid(pc-1)) {
      lj_jit_token_release_l(L, J);
      ERRNO_RESTORE
      return;
    }
#if LJ_TARGET_LINUX && LJ_TARGET_X64
    /* A cold loop can run indefinitely without allocating while SWEEP
    ** refuses its recorder. Give the interrupted interpreter a bounded GC
    ** turn. Release the recorder before GC can invoke a Lua finalizer. */
    if (gc2_phase_acq(g) == LJ_GC2_SWEEP && lj_gc_auto_running(g) &&
        !gc2_worker_active_acq(g) &&
        !la_load32_acq(&g->gc2.explicit_collectors)) {
      (void)hotcount_setl(g, L, pc, TRACE_HOT_GC_RETRY);
      lj_jit_token_release_l(L, J);
      (void)lj_gc_step(L);
      ERRNO_RESTORE
      return;
    }
#endif
    J->parent = 0;  /* Root trace. */
    J->exitno = 0;
    if (!lj_trace_state_aborted(
		  lj_trace_state_store_active(J, LJ_TRACE_START)))
      lj_trace_ins(J, pc-1);
    else
      lj_jit_token_release_l(L, J);
  }
  ERRNO_RESTORE
}

/* Check for a hot side exit. If yes, start recording a side trace. */
static void trace_hotside(jit_State *J, const BCIns *pc, lua_State *L,
			  TraceNo parent, ExitNo exitno)
{
  global_State *g = J2G(J);
  GCtrace *parentT;
  SnapShot *snap;
  uint32_t hotexit = (uint32_t)jit_param_acq(J, JIT_P_hotexit);
  uint8_t count;
#if LJ_ARM64_JIT_SIDE_RECORDER_FAIL_CLOSED
#if LJ_TARGET_ARM64 && defined(LJ_TRACE_TEST_HELPERS) && \
    defined(LJ_ARM64_FIRST_SIDE_PUBLISH_TEST)
  /* Merely observe the exact armed intent here. The claim is delayed until
  ** the ordinary token and post-token parent generation are both retained. */
  if (!trace_arm64_first_side_publish_test_armed(J, parent, exitno)) {
    UNUSED(pc); UNUSED(L); UNUSED(parent); UNUSED(exitno);
    return;
  }
#elif LJ_TARGET_ARM64 && defined(LJ_TRACE_TEST_HELPERS) && \
    defined(LJ_ARM64_SIDE_ASM_TEST)
  /* The one-shot native assembler probe is the only test-only bypass. It
  ** consumes an exact expected parent/exit and lj_asm_trace() throws before
  ** trace_stop(), so neither child nor parent-exit publication is reachable. */
  if (!lj_asm_arm64_test_side_probe_ingress(parent, exitno)) {
    UNUSED(pc); UNUSED(L); UNUSED(parent); UNUSED(exitno);
    return;
  }
#elif LJ_TARGET_ARM64 && !LJ_ARM64_JIT_FIRST_SIDE_RECORDER_FAIL_CLOSED
  /* The broad gate remains closed. Exact production admission is performed
  ** below only after a nonwaiting SMR reader protects the parent body. */
#else
  UNUSED(pc); UNUSED(L); UNUSED(parent); UNUSED(exitno);
  return;
#endif
#endif

  /* Side recording is speculative. If an exclusive trace reclaimer won the
  ** body gate, stay in the interpreter instead of waiting at a hot exit. */
  if (LJ_UNLIKELY(!lj_gc2_smr_read_try(g)))
    return;
  parentT = traceref_safe(J, parent);
  if (!trace_runnable_acq(parentT, parent) || exitno >= trace_nsnap_acq(parentT))
    goto out;
#if !LJ_TARGET_ARM64
  /* Only ARM64 validates the nested snapshot against the parent cell map.
  ** Keep shared x64 traces with local cells at one level of side replay. */
  {
    TraceNo rootno = trace_root_acq(parentT);
    if (rootno != 0) {
      GCtrace *root = traceref_safe(J, rootno);
      GCproto *pt = root ? trace_startpt_acq(root) : NULL;
      if (!pt || (proto_cellops(pt) && lj_record_mt_runtime_shared(g, L)))
        goto out;
    }
  }
#endif
  snap = &trace_snap_acq(parentT)[exitno];
  /* The outer trace-exit check precedes this SMR/metadata acquisition. Close
  ** that window before the first shared snapshot-count CAS. Service remains
  ** deferred until vm_exit_interp has cleared the jit_base lifetime lease. */
  if (lj_safepoint_owner_poll_pending(L)) {
    lj_gc2_smr_read_leave(g);
    lj_safepoint_owner_rearm_counted_poll(L);
    trace_test_admission_note_side_gate_block();
    return;
  }
#if LJ_TARGET_ARM64 && !LJ_ARM64_JIT_FIRST_SIDE_RECORDER_FAIL_CLOSED
  /* Refuse unsupported side source shapes before mutating the selected
  ** snapshot count. IDLE proves no recorder token is published. */
  if (!lj_trace_arm64_first_side_loop_valid(
	J, L, parent, exitno, pc, pc, LJ_TRACE_ARM64_SIDE_CONTEXT_IDLE)) {
    goto out;
  }

#endif
  if (!(lj_tg_hookmask_combined_load(g, L2TG(L)) &
	(HOOK_GC|HOOK_VMEVENT)) &&
      lj_jit_trace_stream_idle(g) &&
      isluafunc(curr_func(L))) {

    for (;;) {
      count = (uint8_t)snap_count_acq(snap);
      if (count == SNAPCOUNT_DONE)
	goto out;
      if ((uint32_t)count + 1u >= hotexit)
	break;
      /* DONE is a sentinel in the same byte. Large thresholds must stop at
      ** the largest real count instead of wrapping into the sentinel. */
      if (count >= SNAPCOUNT_DONE-1)
	goto out;
      if (snap_count_cas_acqrel(snap, &count, count + 1u))
	goto out;
    }

    if (lj_trace_state_load(J) != LJ_TRACE_IDLE) {
      goto out;
    }
    if (!lj_jit_token_try_l(L, J)) {
      goto out;
    }

    trace_test_side_admission_inject_held(
	L, J, parent, exitno, snap,
	LJ_TRACE_TEST_ADMISSION_SIDE_AFTER_TOKEN);
    /* The pre-exit gate and token CAS are separate publications. Close that
    ** race before revalidating the stream or performing the post-token
    ** side-claim snapshot mutation. Pre-threshold count increments above are
    ** independent atomic CAS operations. Service may throw or park, so first
    ** drop both the disposable IDLE token and this trace-body SMR read lease.
    ** The VM exit landing still owns the published jit_base lifetime lease and
    ** will clear it before servicing TGPOLL; do not acknowledge here. */
    if (lj_safepoint_owner_poll_pending(L)) {
      lj_jit_token_release_l(L, J);
      lj_gc2_smr_read_leave(g);
      lj_safepoint_owner_rearm_counted_poll(L);
      trace_test_admission_note_side_clean_release(L, J);
      return;
    }
    if (!lj_jit_trace_stream_idle(g)) {
      lj_jit_token_release_l(L, J);
      goto out;
    }
    parentT = traceref_safe(J, parent);
    if (!trace_runnable_acq(parentT, parent) ||
	exitno >= trace_nsnap_acq(parentT)) {
      lj_jit_token_release_l(L, J);
      goto out;
    }
    snap = &trace_snap_acq(parentT)[exitno];
#if LJ_TARGET_ARM64 && !LJ_ARM64_JIT_FIRST_SIDE_RECORDER_FAIL_CLOSED
    /* Reprove the complete generation with this TG's token held but before
    ** owner/selectors are published or the terminal count is changed. */
    if (!lj_trace_arm64_first_side_loop_valid(
	  J, L, parent, exitno, pc, pc,
	  LJ_TRACE_ARM64_SIDE_CONTEXT_CLAIM)) {
      lj_jit_token_release_l(L, J);
      if (lj_safepoint_owner_poll_pending(L)) {
	lj_gc2_smr_read_leave(g);
	lj_safepoint_owner_rearm_counted_poll(L);
	trace_test_admission_note_side_clean_release(L, J);
	return;
      }
      goto out;
    }
#endif
#if LJ_TARGET_ARM64 && defined(LJ_TRACE_TEST_HELPERS) && \
    defined(LJ_ARM64_FIRST_SIDE_PUBLISH_TEST)
    if (!trace_arm64_first_side_publish_test_claim(
	  J, parent, exitno)) {
      lj_jit_token_release_l(L, J);
      goto out;
    }
#endif
    for (;;) {
      count = (uint8_t)snap_count_acq(snap);
      if (count == SNAPCOUNT_DONE) {
#if LJ_TARGET_ARM64 && defined(LJ_TRACE_TEST_HELPERS) && \
    defined(LJ_ARM64_FIRST_SIDE_PUBLISH_TEST)
	trace_arm64_first_side_publish_test_cancel(J);
#endif
	lj_jit_token_release_l(L, J);
	goto out;
      }
      if (count >= SNAPCOUNT_DONE-1 ||
	  snap_count_cas_acqrel(snap, &count, count + 1u))
	break;
    }
    jit_owner_l_rel(J, L);
    J->parent = parent;
    J->exitno = exitno;

    /* J->parent is non-zero for a side trace. */
    lj_gc2_smr_read_leave(g);
    if (!lj_trace_state_aborted(
	      lj_trace_state_store_active(J, LJ_TRACE_START))) {
      lj_trace_ins(J, pc);
    } else {

#if LJ_TARGET_ARM64 && defined(LJ_TRACE_TEST_HELPERS) && \
    defined(LJ_ARM64_FIRST_SIDE_PUBLISH_TEST)
      trace_arm64_first_side_publish_test_cancel(J);
#endif
      lj_jit_token_release_l(L, J);
    }
    return;
  }
out:
  lj_gc2_smr_read_leave(g);
}

/* Stitch a new trace to the previous trace. */
uint32_t LJ_FASTCALL lj_trace_stitch_probe(jit_State *J, GCtrace *T)
{
  /*
  ** Stitched fast-function return traces restore across C/VM boundaries where
  ** GC2 stack publication and snapshot reconstruction are still conservative.
  ** Keep these edges interpreted until the stitched-exit state is proven as
  ** complete as ordinary hot-loop exits.
  */
  UNUSED(J); UNUSED(T);
  return 0;
}

void LJ_FASTCALL lj_trace_stitch(jit_State *J, const BCIns *pc, lua_State *L,
				 TraceNo traceno)
{
#if LJ_ARM64_JIT_STITCH_RECORDER_FAIL_CLOSED
  /* This ingress currently has no producer, but keep it independently closed
  ** so a stale continuation cannot start or retain recorder state. */
  UNUSED(pc); UNUSED(traceno);
  lj_trace_abort_owner(L);
  UNUSED(J);
  return;
#else
  UNUSED(L); UNUSED(traceno);
  UNUSED(J); UNUSED(pc);
  return;
#endif
}


/* Tiny struct to pass data to protected call. */
typedef struct ExitDataCP {
  jit_State *J;
  lua_State *L;
  void *exptr;		/* Pointer to exit state. */
  GCtrace *T;		/* Exited trace body resolved before flush races. */
  TraceNo parent;	/* Exited trace. */
  ExitNo exitno;	/* Exited snapshot. */
  const BCIns *pc;	/* Restart interpreter at this PC. */
} ExitDataCP;

/* Need to protect lj_snap_restore because it may throw. */
static TValue *trace_exit_cp(lua_State *L, lua_CFunction dummy, void *ud)
{
  ExitDataCP *exd = (ExitDataCP *)ud;
  /* Always catch error here and don't call error function. */
  cframe_errfunc(L->cframe) = 0;
  cframe_nres(L->cframe) = -2*LUAI_MAXSTACK*(int)sizeof(TValue);
#if LJ_TARGET_X64 || LJ_TARGET_ARM64
  exd->pc = lj_snap_restore_exit(exd->J, exd->exptr, exd->L,
				 exd->T, exd->parent, exd->exitno);
#else
  exd->pc = lj_snap_restore(exd->J, exd->exptr);
#endif
  UNUSED(dummy);
  return NULL;
}

#ifndef LUAJIT_DISABLE_VMEVENT
/* Push all registers from exit state. */
static void trace_exit_regs(lua_State *V, ExitState *ex)
{
  int32_t i;
  setintV(V->top++, RID_NUM_GPR);
  setintV(V->top++, RID_NUM_FPR);
  for (i = 0; i < RID_NUM_GPR; i++) {
    if (sizeof(ex->gpr[i]) == sizeof(int32_t))
      setintV(V->top++, (int32_t)ex->gpr[i]);
    else
      setnumV(V->top++, (lua_Number)ex->gpr[i]);
  }
#if !LJ_SOFTFP
  for (i = 0; i < RID_NUM_FPR; i++) {
    setnumV(V->top, ex->fpr[i]);
    if (LJ_UNLIKELY(tvisnan(V->top)))
      setnanV(V->top);
    V->top++;
  }
#endif
}
#endif

#if defined(EXITSTATE_PCREG) || (LJ_UNWIND_JIT && !EXITTRACE_VMSTATE)
/* Determine trace number from pc of exit instruction. */
static TraceNo trace_exit_find(jit_State *J, MCode *pc, GCtrace **Tp)
{
  TraceNo traceno;
  MSize sizetrace = trace_sizetrace_acq(J);
  for (traceno = 1; traceno < sizetrace; traceno++) {
    GCtrace *T = traceref_safe(J, traceno);
    if (trace_exit_body_match(T, traceno)) {
      MCode *mcode = trace_mcode_acq(T);
      MSize szmcode = trace_szmcode_acq(T);
      if (mcode && pc >= mcode && pc < (MCode *)((char *)mcode + szmcode)) {
	if (Tp) *Tp = T;
	return traceno;
      }
    }
  }
  if (Tp) *Tp = NULL;
  lj_assertJ(0, "bad exit pc");
  return 0;
}
#endif

/* A trace exited. Restore interpreter state. */
#if LJ_TARGET_X64 && LJ_ABI_WIN
int LJ_FASTCALL lj_trace_exit(jit_State *J, void *exptr, lua_State *L,
			      uint32_t exitpair)
#elif LJ_TARGET_X64 || LJ_TARGET_ARM64
int LJ_FASTCALL lj_trace_exit(jit_State *J, void *exptr, lua_State *L,
			      TraceNo parent, ExitNo exitno)
#else
int LJ_FASTCALL lj_trace_exit(jit_State *J, void *exptr)
#endif
{
  ERRNO_SAVE
#if LJ_TARGET_X64 && LJ_ABI_WIN
  /* The x64 exit stub encodes both values in 16 bits and GCtrace stores the
  ** corresponding public trace/snapshot counts in 16-bit fields. Keep the
  ** Win64 four-register ABI without publishing either ID through jit_State.
  */
  LJ_STATIC_ASSERT(sizeof(((GCtrace *)0)->traceno) == sizeof(uint16_t));
  LJ_STATIC_ASSERT(sizeof(((GCtrace *)0)->nsnap) == sizeof(uint16_t));
  TraceNo parent = (TraceNo)(exitpair >> 16);
  ExitNo exitno = (ExitNo)(exitpair & 0xffffu);
#elif !(LJ_TARGET_X64 || LJ_TARGET_ARM64)
  lua_State *L = J->L;
  TraceNo parent = J->parent;
  ExitNo exitno = J->exitno;
#endif
  trace_test_note_exit(parent, exitno);
#if LJ_TARGET_X64 || LJ_TARGET_ARM64
  /* Error unwind publishes exitcode in the currently executing TG, not in the
  ** lua_State's migratable owner hint. A coroutine can move between TGs after
  ** that hint was last sampled; use the same TLS/fallback route as unwind.
  */
  TGState *tg = G2TG(G(L));
#endif
  ExitState *ex = (ExitState *)exptr;
  ExitDataCP exd;
  int errcode;
#if LJ_TARGET_X64 || LJ_TARGET_ARM64
  int exitcode = lj_tg_jit_exitcode_acq(tg);
#else
  int exitcode = J->exitcode;
#endif
  TValue exiterr;
  const BCIns *pc;
  void *cf;
  GCtrace *T;
  global_State *g = G(L);

  setnilV(&exiterr);
  if (exitcode) {  /* Trace unwound with error code. */
#if LJ_TARGET_X64 || LJ_TARGET_ARM64
    lj_tg_jit_exitcode_rel(tg, 0);
#else
    J->exitcode = 0;
#endif
    copyTV(L, &exiterr, L->top-1);
  }

#ifdef EXITSTATE_PCREG
  lj_gc2_smr_read_enter(g);
  parent = trace_exit_find(J, (MCode *)(intptr_t)ex->gpr[EXITSTATE_PCREG],
			   &T);
#else
  lj_gc2_smr_read_enter(g);
  UNUSED(ex);
  T = traceref_safe(J, parent);
#endif
  if (!T)
    T = traceref_safe(J, parent);
  lj_assertJ(trace_exit_body_match(T, parent), "bad trace number");
#ifdef EXITSTATE_CHECKEXIT
  if (exitno == trace_nsnap_acq(T)) {  /* Stack check. */
    IRIns base = ir_load_acq(&trace_ir_acq(T)[REF_BASE]);
    lj_assertJ(trace_root_acq(T) != 0, "stack check in root trace");
    exitno = base.op2;
    parent = base.op1;
    T = traceref_safe(J, parent);
    lj_assertJ(trace_exit_body_match(T, parent), "bad stack-check trace");
  }
#endif
  lj_assertJ(trace_exit_body_match(T, parent) && exitno < trace_nsnap_acq(T),
	     "bad trace or exit number");
  exd.J = J;
  exd.L = L;
  exd.exptr = exptr;
  exd.T = T;
  exd.parent = parent;
  exd.exitno = exitno;
  /*
  ** Trace flush/retire keeps stale slots visible until SMR reclamation. Restore
  ** holds a reader while it walks the trace body and snapshot map, otherwise a
  ** concurrent grace pass can free metadata still needed to compute exd.pc.
  */
  errcode = lj_vm_cpcall(L, NULL, &exd, trace_exit_cp);
#if LJ_HASFFI && LJ_HASJIT
  /* A forced non-replayable foreign call transfers its exact body pin to this
  ** exit. Snapshot restore (or its protected error) has finished, while the
  ** SMR reader still keeps T valid for exact-match cleanup. */
  (void)lj_ffi_native_trace_exit_cleanup(L, T, (uint32_t)parent);
#endif
  lj_gc2_smr_read_leave(g);
  if (errcode) {
    ERRNO_RESTORE
    return -errcode;  /* Return negated error code. */
  }

  if (exitcode) copyTV(L, L->top++, &exiterr);  /* Anchor the error object. */

#if LJ_HASPROFILE
  if (!lj_profile_pending(L))
#endif
    lj_vmevent_send_l(L, TEXIT,
      lj_state_checkstack(V, 4+RID_NUM_GPR+RID_NUM_FPR+LUA_MINSTACK);
      setintV(V->top++, parent);
      setintV(V->top++, exitno);
      trace_exit_regs(V, ex);
    );

  pc = exd.pc;
  cf = cframe_raw(L->cframe);
  setcframe_pc(cf, pc);
  if (exitcode) {
    ERRNO_RESTORE
    return -exitcode;
#if LJ_HASPROFILE
  } else if (lj_profile_pending(L)) {
    /* Just exit to interpreter. */
#endif
  } else {
    int gcdefer = lj_gc2_jit_needs_exit(g);
    if (gcdefer) {
      /* GC-step exits must resume in the interpreter instead of recording a
      ** hot side trace that can stitch back to the same still-due GC check.
      ** Snapshot restore, the TEXIT event and its SMR read section are complete
      ** at this point, so this TG no longer depends on the exiting trace body or
      ** mcode. Publish that quiescence before GC2 starts a handshake: a peer
      ** trace-exit leader may otherwise wait for this jit_base while this TG is
      ** itself waiting to enter the serialized handshake. vm_exit_interp clears
      ** the same field again after this function returns.
      */
#if LJ_TARGET_X64 || LJ_TARGET_ARM64
      lj_tg_store_jit_base(tg, NULL);
#else
      lj_tg_store_jit_base(L2TG(L), NULL);
#endif
      if (gc2_phase_acq(g) == LJ_GC2_MARK)
	(void)lj_gc2_fixpoint_round(g, L, LJ_GC2_WORKER_DRAIN_BATCH);
      if (!(hookmask_load(g) & HOOK_GC))
	lj_gc_step(L);  /* Exited because of GC: drive GC forward. */
    } else if (jit_flags_acq(J) & JIT_F_ON) {
      trace_test_side_admission_inject(
	L, J, parent, exitno, LJ_TRACE_TEST_ADMISSION_SIDE_ENTRY);
      /* Snapshot hotcounts are shared parent metadata. A counted request can
      ** be visible in reqmask before its poll signal, while SIGPROF uses only
      ** profile_request; all three publications must block side mutation. */
      if (lj_safepoint_owner_poll_pending(L)) {
	lj_safepoint_owner_rearm_counted_poll(L);
	trace_test_admission_note_side_gate_block();
      } else {
	trace_hotside(J, pc, L, parent, exitno);
      }
    }
  }
  /* Return MULTRES or 0 or -17. */
  ERRNO_RESTORE
  {
    BCIns exitins = (BCIns)la_load32_acq((const uint32_t *)pc);
    switch (bc_op(exitins)) {
    case BC_CALLM: case BC_CALLMT:
      return (int)((BCReg)(L->top - L->base) -
		   bc_a(exitins) - bc_c(exitins) - LJ_FR2);
    case BC_RETM:
      return (int)((BCReg)(L->top - L->base) + 1 -
		   bc_a(exitins) - bc_d(exitins));
    case BC_TSETM:
      return (int)((BCReg)(L->top - L->base) + 1 - bc_a(exitins));
    case BC_JLOOP: {
      TraceNo targetno = bc_d(exitins);
      GCtrace *target;
      BCIns startins;
      /* This is only a stale-patch optimization after snapshot restoration.
      ** A closed trace-body gate means redispatch, not a peer-dependent wait. */
      if (LJ_UNLIKELY(!lj_gc2_smr_read_try(g)))
	return 0;
      target = traceref_safe(J, targetno);
      if (!trace_runnable_acq(target, targetno) ||
	  trace_startpc_acq(target) != pc) {
	lj_gc2_smr_read_leave(g);
	return 0;  /* Stale JLOOP after a concurrent flush: redispatch it. */
      }
      startins = trace_startins_acq(target);
      lj_gc2_smr_read_leave(g);
      if (bc_isret(bc_op(startins)) || bc_op(startins) == BC_ITERN) {
	/* Dispatch to original ins to ensure forward progress. */
	/* Only the exact recorder owner may use token-private temporary patch
	** state. A peer TG, another coroutine on the owner's TG, or nested GC/VM
	** event execution redispatches the immutable original statically instead;
	** none may overwrite the active recorder's patchpc/patchins/bcskip. */
	if (lj_trace_state_load(J) != LJ_TRACE_RECORD ||
	    !lj_jit_token_held_l(L, J) || jit_owner_l_acq(J) != L ||
	    (lj_tg_hookmask_combined_load(g, L2TG(L)) &
	     (HOOK_GC|HOOK_VMEVENT)) != 0)
	  return -17;
	/* Unpatch only the trace generation validated above. ISNEXT may have
	** terminally installed ITERC while this exit recovered metadata. */
	{
	  BCIns expected = exitins;
	  if (bc_publish_cas(pc, (uint32_t *)&expected, startins)) {
	    J->patchins = exitins;
	    J->patchpc = (BCIns *)pc;
	    J->bcskip = 1;
	  }
	}
      }
      return 0;
    }
    default:
      if (bc_isfunc_or_ff(bc_op(exitins)))
	return (int)((BCReg)(L->top - L->base) + 1);
      return 0;
    }
  }
}

#if LJ_UNWIND_JIT
#ifdef exitstub_trace_addr
static LJ_AINLINE uintptr_t trace_unwind_exitstub_addr_acq(GCtrace *T,
							   ExitNo exitno)
{
  TraceMCodeView tv;
  tv.mcode = trace_mcode_acq(T);
  tv.szmcode = trace_szmcode_acq(T);
  tv.exitstub = trace_exitstub_acq(T);
  if (tv.mcode == NULL)
    return 0;
#if (LJ_TARGET_X86ORX64 && LJ_64) || \
    (LJ_TARGET_ARM64 && LJ_ARM64_JIT_EXIT_TARGET_SLOTS)
  if (tv.exitstub == NULL)
    return 0;
#endif
  return (uintptr_t)exitstub_trace_addr(&tv, exitno);
}
#endif

/* Given an mcode address determine trace exit address for unwinding. */
uintptr_t LJ_FASTCALL lj_trace_unwind(jit_State *J, uintptr_t addr, ExitNo *ep)
{
  global_State *g = J2G(J);
  GCtrace *T = NULL;
  uintptr_t target = 0;
#if EXITTRACE_VMSTATE
  TGState *tg = J2TG(J);
  TraceNo traceno = tg ?
    (TraceNo)lj_tg_vmstate_load_acq(tg) :
    (TraceNo)vmstate_load_acq(J2G(J));
#else
  TraceNo traceno;
#endif
  MCode *mcode;
#if EXITTRACE_VMSTATE
  MSize szmcode;
#endif
  lj_gc2_smr_read_enter(g);
#if EXITTRACE_VMSTATE
  T = traceref_safe(J, traceno);
#else
  traceno = trace_exit_find(J, (MCode *)addr, &T);
#endif
  if (!T)
    T = traceref_safe(J, traceno);
  mcode = T ? trace_mcode_acq(T) : NULL;
#if EXITTRACE_VMSTATE
  szmcode = T ? trace_szmcode_acq(T) : 0;
#endif
  if (T && mcode
#if EXITTRACE_VMSTATE
      && addr >= (uintptr_t)mcode &&
      addr < (uintptr_t)mcode + szmcode
#endif
     ) {
    SnapShot *snap = trace_snap_acq(T);
    SnapNo lo = 0, exitno = trace_nsnap_acq(T);
    uintptr_t ofs = (uintptr_t)((MCode *)addr - mcode);  /* MCode units! */
    /* Rightmost binary search for mcode offset to determine exit number. */
    do {
      SnapNo mid = (lo+exitno) >> 1;
      if (ofs < snap_mcofs_acq(&snap[mid])) exitno = mid; else lo = mid + 1;
    } while (lo < exitno);
    exitno--;
    *ep = exitno;
#ifdef exitstub_trace_addr
    target = trace_unwind_exitstub_addr_acq(T, exitno);
#elif defined(EXITSTUBS_PER_GROUP)
    target = (uintptr_t)exitstub_addr(J, exitno);
#endif
  }
  lj_gc2_smr_read_leave(g);
  if (target)
    return target;
  /* Cannot correlate addr with trace/exit. This will be fatal. */
  lj_assertJ(0, "bad exit pc");
  return 0;
}
#endif

#endif
