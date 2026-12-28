/*
** A registry rescan between consumption and the ACK must not count the
** same owner again. Exercise both leader-held and locally cleared polls.
*/
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"

#include "lj_obj.h"
#include "lj_atomic.h"
#include "lj_gc2.h"
#include "lj_safepoint.h"
#include "lj_tg.h"
#include "lj_thr.h"

typedef struct ConsumedWakeProbe {
  global_State *g;
  lua_State *ownerL;
  TGState owner;
  pthread_t owner_thread;
  uint64_t epoch;
  uint32_t actions;
  uint32_t armed;
  uint32_t attached;
  uint32_t counted;
  uint32_t consumed;
  uint32_t signaled;
} ConsumedWakeProbe;

static ConsumedWakeProbe probe;

static uint64_t now_ns(void)
{
  struct timespec ts;
  assert(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
  return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

static void until_value(const uint32_t *value, uint32_t expected,
                        uint64_t timeout_ns)
{
  uint64_t deadline = now_ns() + timeout_ns;
  while (la_load32_acq(value) != expected) {
    assert(now_ns() < deadline);
    la_cpu_pause();
  }
}

static void completion_hook(global_State *g, TGState *tg, uint64_t epoch,
                            uint32_t point)
{
  ConsumedWakeProbe *p = &probe;
  if (g != p->g || tg != &p->owner || !la_load32_acq(&p->armed))
    return;
  assert(epoch == p->epoch);
  assert(gc2_hs_epoch_acq(g) == p->epoch);

  if (point == LJ_SAFEPOINT_COMPLETION_TEST_COUNTED) {
    assert(la_add32_acqrel(&p->counted, 1) == 0);
  } else if (point == LJ_SAFEPOINT_COMPLETION_TEST_SIGNALED) {
    assert(la_add32_acqrel(&p->signaled, 1) == 0);
    until_value(&p->consumed, 1, 5000000000ull);
  } else if (point == LJ_SAFEPOINT_COMPLETION_TEST_CONSUMED) {
    assert(lj_thr_get_tg() == tg);
    assert(lj_tg_in_native_acq(tg) == 0);
    assert(la_add32_acqrel(&p->consumed, 1) == 0);
    /* The leader must have scanned again and dropped its publication
    ** sentinel. Our consumed request is the only outstanding count. */
    while (gc2_hs_pending_acq(g) != 1) la_cpu_pause();
    assert(lj_tg_hs_epoch_ack_acq(tg) != epoch);
    assert(lj_tg_reqmask_acq(tg) == 0);
    assert(lj_tg_poll_acq(tg) == 1);
  }
}

static void *owner_main(void *arg)
{
  ConsumedWakeProbe *p = (ConsumedWakeProbe *)arg;
  TGState *tg = &p->owner;
  uint32_t tid;

  lj_tg_init_thread(p->g, tg, p->ownerL, 0);
  tid = lj_thr_newid();
  lj_tg_tid_rel(tg, tid);
  lj_arena_alloc_owner_rel(&tg->alloc, tid);
  lj_tg_derive_prng(p->g, tg, tid);
  lj_thr_set_tg(tg);
  lj_tg_attach(p->g, tg);
  assert(lj_state_claim(p->ownerL, tid));
  la_store32_rel(&p->attached, 1);

  until_value(&tg->reqmask, p->actions, 5000000000ull);
  until_value(&tg->poll, 1, 5000000000ull);
  assert(lj_safepoint_ack(p->ownerL) == p->actions);
  assert(gc2_hs_pending_acq(p->g) == 0);
  assert(lj_tg_reqmask_acq(tg) == 0 && lj_tg_poll_acq(tg) == 0);
  assert(lj_tg_hs_epoch_ack_acq(tg) == p->epoch);

  lj_state_release(p->ownerL, tid);
  lj_tg_detach(p->g, tg);
  lj_thr_set_tg(NULL);
  return NULL;
}

int main(int argc, char **argv)
{
  lua_State *L;
  lua_State *ownerL;
  uint32_t signaled;
  int clear = argc == 2 && strcmp(argv[1], "clear") == 0;

  assert(argc == 1 || clear);
  alarm(15);
  setvbuf(stdout, NULL, _IOLBF, 0);
  L = luaL_newstate();
  assert(L != NULL);
  luaL_openlibs(L);
  lua_gc(L, LUA_GCCOLLECT, 0);
  lua_gc(L, LUA_GCSTOP, 0);

  memset(&probe, 0, sizeof(probe));
  probe.actions = clear ? LJ_GC2_HS_DISABLE_BARRIER|LJ_GC2_HS_ALLOC_WHITE :
    LJ_GC2_HS_FLUSH_SSB;
  probe.g = G(L);
  ownerL = lua_newthread(L);  /* Keep the coroutine rooted on L's stack. */
  assert(ownerL != NULL);
  probe.ownerL = ownerL;

  assert(pthread_create(&probe.owner_thread, NULL, owner_main, &probe) == 0);
  until_value(&probe.attached, 1, 5000000000ull);
  probe.epoch = gc2_hs_epoch_acq(probe.g) + 1u;
  la_store32_rel(&probe.armed, 1);
  lj_safepoint_test_completion_hook(completion_hook);

  signaled = lj_safepoint_handshake(probe.g, probe.actions);
  assert(pthread_join(probe.owner_thread, NULL) == 0);
  la_store32_rel(&probe.armed, 0);
  lj_safepoint_test_completion_hook(NULL);

  assert(signaled == 2);
  assert(la_load32_acq(&probe.counted) == 1);
  assert(la_load32_acq(&probe.consumed) == 1);
  assert(la_load32_acq(&probe.signaled) == 1);
  assert(gc2_hs_pending_acq(probe.g) == 0);
  assert(gc2_hs_leader_acq(probe.g) == 0);
  assert(lj_tg_reqmask_acq(&probe.owner) == 0);
  assert(lj_tg_poll_acq(&probe.owner) == 0);
  assert(lj_tg_hs_epoch_ack_acq(&probe.owner) == probe.epoch);

  puts("consumed request counted exactly once");
  lua_pop(L, 1);
  lua_gc(L, LUA_GCCOLLECT, 0);
  lua_close(L);
  return 0;
}
