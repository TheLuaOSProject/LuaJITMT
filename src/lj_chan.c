/*
** Lockless channel substrate for LuaJIT-MT.
** Copyright (C) 2005-2026 Mike Pall. See Copyright Notice in luajit.h
*/

#define lj_chan_c
#define LUA_CORE

#include "lj_obj.h"
#include "lj_atomic.h"
#include "lj_chan.h"
#include "lj_gc.h"
#include "lj_gc2.h"
#include "lj_state.h"
#include "lj_safepoint.h"
#include "lj_thr.h"
#include "lj_tg.h"
#include "lj_trace.h"

#include <errno.h>
#include <limits.h>

enum {
  LJ_CHAN_SPINS = 64  /* 09 section 9.5: short handoff spin before park. */
};

/* A ticket has exactly two states. Each transition atomically replaces both
** words, so no stopped sender can leave a gap at the head and no stopped
** receiver owns storage needed by the next producer. The two cursors are
** hints. A peer seeing a later sequence can advance a lagging cursor. */
static LJ_AINLINE uint64_t chan_free_seq(uint64_t ticket)
{
  return ticket * 2u;
}

static LJ_AINLINE uint64_t chan_ready_seq(uint64_t ticket)
{
  return chan_free_seq(ticket) + 1u;
}

static LJ_AINLINE uint64_t chan_advance(uint64_t *cursor, uint64_t pos)
{
  uint64_t next = pos + 1u;
  return la_cas64(cursor, &pos, next, LA_ACQ_REL, LA_ACQ) ? next : pos;
}

uint32_t lj_chan_round_capacity(uint32_t capacity)
{
  uint32_t cap = capacity ? capacity : 1u;
  cap--;
  cap |= cap >> 1;
  cap |= cap >> 2;
  cap |= cap >> 4;
  cap |= cap >> 8;
  cap |= cap >> 16;
  cap++;
  return cap ? cap : 1u;
}

MSize lj_chan_memsize(uint32_t capacity)
{
  uint32_t cap = lj_chan_round_capacity(capacity);
  return (MSize)(sizeof(LJChan) + (cap - 1u) * sizeof(LJChanSlot));
}

void lj_chan_init(LJChan *ch, uint32_t capacity)
{
  uint32_t cap = lj_chan_round_capacity(capacity);
  uint32_t i;
  ch->cap = cap;
  ch->mask = cap - 1u;
  ch->rendezvous = capacity == 0;
  ch->closed = 0;
  ch->enq = 0;
  ch->deq = 0;
  ch->futex = 0;
  ch->pad = 0;
  for (i = 0; i < cap; i++) {
    ch->slot[i].seq = chan_free_seq(i);
    setnilV(&ch->slot[i].tv);
  }
}

static void chan_wake_n(LJChan *ch, int n)
{
  la_add32_rlx(&ch->futex, 1);
  la_futex_wake(&ch->futex, n);
}

static void chan_wake_one(LJChan *ch)
{
  chan_wake_n(ch, 1);
}

static void chan_wake_all(LJChan *ch)
{
  chan_wake_n(ch, INT_MAX);
}

static int chan_spin_changed(LJChan *ch, uint32_t f)
{
  uint32_t i;
  for (i = 0; i < LJ_CHAN_SPINS; i++) {
    if (la_load32_acq(&ch->futex) != f)
      return 1;
    la_cpu_pause();
  }
  return 0;
}

static int64_t chan_now_ns(void)
{
  return (int64_t)lj_thr_now_ns();
}

static int64_t chan_deadline_ns(int64_t ns)
{
  int64_t now = chan_now_ns();
  if (ns > INT64_MAX - now)
    return INT64_MAX;
  return now + ns;
}

static int64_t chan_remaining_ns(int64_t deadline)
{
  int64_t now = chan_now_ns();
  return deadline > now ? deadline - now : 0;
}

static int chan_wait_timeout(lua_State *L, LJChan *ch, int64_t ns)
{
  uint32_t f;
  TGState *tg;
  LJNativeFrame frame;
  uint32_t actions = 0;
  int had_stopreq = lj_safepoint_had_stopreq(L);
  int rc;
  if (ns <= 0)
    return 1;
  if (ns > 1000000)
    ns = 1000000;
  f = la_load32_acq(&ch->futex);
  tg = L ? L2TG(L) : NULL;
  if (chan_spin_changed(ch, f)) {
    lj_safepoint_checkstop_fresh(L, 0, had_stopreq);
    return 0;
  }
  if (L) {
    lj_trace_abort_owner_before_park(L);
    lj_safepoint_channel_park_checkpoint(L, tg);
    lj_native_enter_l(L, &frame);
  }
  rc = la_futex_wait(&ch->futex, f, ns);
  if (L) {
    /* Revoke the grant before closing native state or servicing an interrupt. */
    if (tg) la_store32_rel(&tg->str_vm_channel_park, 0);
    actions = lj_native_leave_l(L, &frame);
  }
  lj_safepoint_checkstop_fresh(L, actions, had_stopreq);
  return rc != 0 && errno == ETIMEDOUT;
}

static void chan_wait(lua_State *L, LJChan *ch)
{
  (void)chan_wait_timeout(L, ch, INT64_MAX);
}

enum { CHAN_OPEN, CHAN_CLOSING, CHAN_SEALED };

/* A sender can stop after reading OPEN. Seal the first free tail slot by
** replacing its nil payload with a non-GC word, without changing its free
** sequence. This competes with the sender on exactly the same pair. A full
** tail needs no seal: a sender must observe FREE before checking OPEN. Any
** observer can finish a close, even if the initiating thread never resumes. */
static void chan_finish_close(LJChan *ch)
{
  uint64_t pos = la_load64_acq(&ch->enq);
  uint32_t closing = CHAN_CLOSING;
  for (;;) {
    LJChanSlot *slot = &ch->slot[(MSize)(pos & ch->mask)];
    la_u128 expect = { chan_free_seq(pos), ~(uint64_t)0 };
    la_u128 seal = { expect.lo, 0 };
    if (la_cas128(&slot->pair, &expect, seal) ||
	(int64_t)(expect.lo - seal.lo) <= 0)
      break;  /* Sealed by us, already sealed, or full. */
    pos = chan_advance(&ch->enq, pos);
  }
  if (la_cas32(&ch->closed, &closing, CHAN_SEALED, LA_ACQ_REL, LA_ACQ))
    chan_wake_all(ch);
}

static LJ_AINLINE int chan_is_closed(LJChan *ch)
{
  uint32_t state = la_load32_acq(&ch->closed);
  if (LJ_UNLIKELY(state == CHAN_CLOSING))
    chan_finish_close(ch);
  return state != CHAN_OPEN;
}

static int chan_try_send_pos(lua_State *L, LJChan *ch, cTValue *tv,
			     uint64_t *ppos)
{
  uint64_t pos;
  if (!ch || !tv)
    return LJ_CHAN_CLOSED;
  pos = la_load64_acq(&ch->enq);
  for (;;) {
    LJChanSlot *slot = &ch->slot[(MSize)(pos & ch->mask)];
    uint64_t seq = la_load64_acq(&slot->seq);
    int64_t dif = (int64_t)(seq - chan_free_seq(pos));
    if (chan_is_closed(ch))
      return LJ_CHAN_CLOSED;
    if (dif < 0)
      return LJ_CHAN_FULL;
    if (dif > 0) {
      pos = chan_advance(&ch->enq, pos);
    } else {
      la_u128 expect = { seq, ~(uint64_t)0 };
      la_u128 ready = { chan_ready_seq(pos), tv_rawload(tv) };
      /* Keep the sender's source live across the barrier. Neither the ticket
      ** nor a partially initialized value is visible during publication. */
      if (L && tvisgcv(tv))
	lj_gc_pubroot(L, tv);
      if (la_cas128(&slot->pair, &expect, ready)) {
	(void)chan_advance(&ch->enq, pos);
	if (ppos)
	  *ppos = pos;
	if (ch->rendezvous)
	  chan_wake_all(ch);
	else
	  chan_wake_one(ch);
	return LJ_CHAN_OK;
      }
      pos = la_load64_acq(&ch->enq);
    }
  }
}

static int chan_tv_on_stack(lua_State *L, cTValue *tv)
{
  return L && (uintptr_t)tv >= (uintptr_t)tvref(L->stack) &&
         (uintptr_t)tv < (uintptr_t)tvref(L->maxstack);
}

/* A receiver and a timed-out rendezvous sender race on the exact same
** ready incarnation. Only the successful CAS can retire this ticket. */
static LJ_AINLINE int chan_take(LJChan *ch, LJChanSlot *slot,
				 uint64_t pos, uint64_t bits)
{
  la_u128 expect = { chan_ready_seq(pos), bits };
  la_u128 empty = { chan_free_seq(pos + ch->cap), ~(uint64_t)0 };
  if (!la_cas128(&slot->pair, &expect, empty))
    return 0;
  (void)chan_advance(&ch->deq, pos);
  if (ch->rendezvous)
    chan_wake_all(ch);
  else
    chan_wake_one(ch);
  return 1;
}

static int chan_cancel_rendezvous_send(LJChan *ch, uint64_t pos)
{
  LJChanSlot *slot = &ch->slot[0];
  return chan_take(ch, slot, pos, tv_rawload_acq(&slot->tv));
}

static int chan_rendezvous_send_status(LJChan *ch, uint64_t pos)
{
  if (la_load64_acq(&ch->slot[0].seq) != chan_ready_seq(pos))
    return LJ_CHAN_OK;
  if (chan_is_closed(ch))
    return chan_cancel_rendezvous_send(ch, pos) ? LJ_CHAN_CLOSED :
						  LJ_CHAN_OK;
  return LJ_CHAN_FULL;
}

static int chan_wait_rendezvous_send(lua_State *L, LJChan *ch, uint64_t pos,
				     int64_t deadline)
{
  int stack_published = 0;
  for (;;) {
    int rc = chan_rendezvous_send_status(ch, pos);
    int64_t waitns;
    if (rc != LJ_CHAN_FULL)
      return rc;
    waitns = chan_remaining_ns(deadline);
    if (waitns == 0)
      return chan_cancel_rendezvous_send(ch, pos) ? LJ_CHAN_TIMEOUT :
								    LJ_CHAN_OK;
    if (L && !stack_published) {
      /* This native wait does not mutate the Lua stack. Publish its semantic
      ** roots once; later GC epochs scan the parked TG at their handshake. */
      lj_state_stack_pubrange(L, L);
      stack_published = 1;
    }
    (void)chan_wait_timeout(L, ch, waitns);
  }
}

int lj_chan_try_send(LJChan *ch, cTValue *tv)
{
  return chan_try_send_pos(NULL, ch, tv, NULL);
}

/* Peek and receive retain the same exact observation. GC can traverse a
** channel concurrently. Publish a deletion barrier before a receive removes
** the slot, then keep the lease until the destination is an enumerated root.
** The owner does not cross a safepoint between those two publications. */
static int chan_try_read(lua_State *L, LJChan *ch, TValue *out, int take)
{
  uint64_t pos;
  int stack = chan_tv_on_stack(L, out);
  ptrdiff_t ofs = stack ? savestack(L, out) : 0;
  if (!ch || !out)
    return LJ_CHAN_CLOSED;
  pos = la_load64_acq(&ch->deq);
  for (;;) {
    LJChanSlot *slot = &ch->slot[(MSize)(pos & ch->mask)];
    uint64_t seq = la_load64_acq(&slot->seq);
    int64_t dif = (int64_t)(seq - chan_ready_seq(pos));
    if (dif > 0) {
      pos = chan_advance(&ch->deq, pos);
    } else if (dif < 0) {
      if (!chan_is_closed(ch))
	return LJ_CHAN_EMPTY;
      /* Closing may have helped a sender after our first sequence load. */
      if (la_load64_acq(&slot->seq) == seq)
	return LJ_CHAN_CLOSED;
      pos = la_load64_acq(&ch->deq);
    } else {
      TValue snap;
      LJGC2Lease lease;
      int leased;
      lj_tv_load_acq(&snap, &slot->tv);
      leased = L && tvisgcv(&snap);
      if (leased && lj_gc2_tv_lease_acquire(G(L), &snap, &lease) !=
		    LJ_GC2_TV_EDGE_VALID) {
	/* No source or body authority survives an admission retry. */
	if (la_load64_acq(&slot->seq) == seq) {
	  int had_stopreq = lj_safepoint_had_stopreq(L);
	  uint32_t actions = lj_thr_retry_yield(L);
	  lj_safepoint_checkstop_fresh(L, actions, had_stopreq);
	}
	pos = la_load64_acq(&ch->deq);
	continue;
      }
      /* A successful pair CAS validates both reads for a scalar receive.
      ** Validate before the barrier for collectable values, and before
      ** exposing a snapshot for peek. Tickets cannot move backwards. */
      if ((leased || !take) && la_load64_acq(&slot->seq) != seq)
	goto retry;
      if (leased && take)
	lj_gc_pubroot(L, &snap);
      if (take && !chan_take(ch, slot, pos, tv_rawload(&snap)))
	goto retry;
      {
	TValue *dst = stack ? restorestack(L, ofs) : out;
	tv_rawstore_rel(dst, tv_rawload(&snap));
	if (leased) {
	  if (stack)
	    lj_gc2_publish_read_root(L, dst, 1);
	  else
	    lj_gc_pubroot(L, dst);
	  lj_gc2_lease_release(&lease);
	}
      }
      return LJ_CHAN_OK;
retry:
      if (leased) lj_gc2_lease_release(&lease);
      pos = la_load64_acq(&ch->deq);
    }
  }
}

static LJ_AINLINE int chan_try_recv_pub(lua_State *L, LJChan *ch, TValue *out)
{
  return chan_try_read(L, ch, out, 1);
}

int lj_chan_try_recv(LJChan *ch, TValue *out)
{
  return chan_try_recv_pub(NULL, ch, out);
}

int lj_chan_try_recv_gc(lua_State *L, LJChan *ch, TValue *out)
{
  return chan_try_recv_pub(L, ch, out);
}

int lj_chan_send(lua_State *L, LJChan *ch, cTValue *tv)
{
  int stack_tv = chan_tv_on_stack(L, tv);
  ptrdiff_t tvofs = stack_tv ? savestack(L, tv) : 0;
  for (;;) {
    uint64_t pos = 0;
    cTValue *curtv = stack_tv ? restorestack(L, tvofs) : tv;
    int rc = chan_try_send_pos(L, ch, curtv, &pos);
    if (rc == LJ_CHAN_OK) {
      if (ch->rendezvous) {
	while ((rc = chan_rendezvous_send_status(ch, pos)) == LJ_CHAN_FULL)
	  chan_wait(L, ch);
      }
      return rc;
    }
    if (rc == LJ_CHAN_CLOSED)
      return rc;
    chan_wait(L, ch);
  }
}

int lj_chan_recv(lua_State *L, LJChan *ch, TValue *out)
{
  for (;;) {
    int rc = chan_try_recv_pub(NULL, ch, out);
    if (rc != LJ_CHAN_EMPTY)
      return rc;
    chan_wait(L, ch);
  }
}

int lj_chan_recv_gc(lua_State *L, LJChan *ch, TValue *out)
{
  int stack = chan_tv_on_stack(L, out);
  ptrdiff_t ofs = stack ? savestack(L, out) : 0;
  for (;;) {
    int rc = chan_try_recv_pub(L, ch, stack ? restorestack(L, ofs) : out);
    if (rc != LJ_CHAN_EMPTY)
      return rc;
    chan_wait(L, ch);
  }
}

int lj_chan_send_timeout(lua_State *L, LJChan *ch, cTValue *tv, int64_t ns)
{
  int64_t deadline;
  int stack_tv = chan_tv_on_stack(L, tv);
  int stack_published = 0;
  ptrdiff_t tvofs = stack_tv ? savestack(L, tv) : 0;
  if (ns < 0)
    return lj_chan_send(L, ch, tv);
  deadline = chan_deadline_ns(ns);
  for (;;) {
    uint64_t pos = 0;
    int64_t waitns;
    int rc;
    cTValue *curtv = stack_tv ? restorestack(L, tvofs) : tv;
    rc = chan_try_send_pos(L, ch, curtv, &pos);
    if (rc == LJ_CHAN_OK) {
      if (ch->rendezvous)
	return chan_wait_rendezvous_send(L, ch, pos, deadline);
      return LJ_CHAN_OK;
    }
    if (rc == LJ_CHAN_CLOSED)
      return rc;
    waitns = chan_remaining_ns(deadline);
    if (waitns == 0)
      return LJ_CHAN_TIMEOUT;
    if (L && !stack_published) {
      lj_state_stack_pubrange(L, L);
      stack_published = 1;
    }
    (void)chan_wait_timeout(L, ch, waitns);
  }
}

int lj_chan_recv_timeout(lua_State *L, LJChan *ch, TValue *out, int64_t ns)
{
  int64_t deadline;
  int stack_published = 0;
  if (ns < 0)
    return lj_chan_recv(L, ch, out);
  deadline = chan_deadline_ns(ns);
  for (;;) {
    int64_t waitns;
    int rc = chan_try_recv_pub(NULL, ch, out);
    if (rc == LJ_CHAN_OK || rc == LJ_CHAN_CLOSED)
      return rc;
    waitns = chan_remaining_ns(deadline);
    if (waitns == 0)
      return LJ_CHAN_TIMEOUT;
    if (L && !stack_published) {
      lj_state_stack_pubrange(L, L);
      stack_published = 1;
    }
    (void)chan_wait_timeout(L, ch, waitns);
  }
}

int lj_chan_recv_timeout_gc(lua_State *L, LJChan *ch, TValue *out, int64_t ns)
{
  int64_t deadline;
  int stack_published = 0;
  int stack = chan_tv_on_stack(L, out);
  ptrdiff_t ofs = stack ? savestack(L, out) : 0;
  if (ns < 0)
    return lj_chan_recv_gc(L, ch, out);
  deadline = chan_deadline_ns(ns);
  for (;;) {
    int64_t waitns;
    int rc = chan_try_recv_pub(L, ch, stack ? restorestack(L, ofs) : out);
    if (rc == LJ_CHAN_OK || rc == LJ_CHAN_CLOSED)
      return rc;
    waitns = chan_remaining_ns(deadline);
    if (waitns == 0)
      return LJ_CHAN_TIMEOUT;
    if (L && !stack_published) {
      lj_state_stack_pubrange(L, L);
      stack_published = 1;
    }
    (void)chan_wait_timeout(L, ch, waitns);
  }
}

int lj_chan_peek_gc(lua_State *L, LJChan *ch, TValue *out)
{
  return chan_try_read(L, ch, out, 0);
}

void lj_chan_close(LJChan *ch)
{
  uint32_t state = CHAN_OPEN;
  if (ch && (la_cas32(&ch->closed, &state, CHAN_CLOSING, LA_ACQ_REL, LA_ACQ) ||
	     state == CHAN_CLOSING))
    chan_finish_close(ch);
}

int lj_chan_closed(LJChan *ch)
{
  return !ch || chan_is_closed(ch);
}
