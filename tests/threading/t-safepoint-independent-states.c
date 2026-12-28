/* A public JIT mode change competes with a handshake in the same heap. */
#include <assert.h>
#include <pthread.h>
#include <stdio.h>

#include "lj_dispatch.h"
#include "lj_gc2.h"
#include "lj_safepoint.h"
#include "lj_tg.h"
#include "lj_thr.h"
#include "luajit.h"
#include "../lib/lua_fixture_helpers.h"

enum Binding { EXACT, OUTER, CLEARED };
typedef struct Peer {
  lua_State *L;
  uint32_t action, ready, start, leave;
} Peer;

static void wait_word(uint32_t *word)
{
  while (!la_load32_acq(word)) la_cpu_pause();
}

static void *peer_main(void *arg)
{
  Peer *p = (Peer *)arg;
  global_State *g = G(p->L);
  TGState *tg;
  assert(lj_threading_attach(p->L));
  tg = G2TG(g);
  lj_native_enter(tg);
  la_store32_rel(&p->ready, 1);
  wait_word(&p->start);
  (void)lj_native_leave(p->L);
  /* Request the counted boundary explicitly. An x64 jit.opt.start reset
  ** alone deliberately leaves other owners' private buckets untouched. */
  if (p->action == LJ_GC2_HS_RESET_HOTCOUNT)
    assert(lj_dispatch_hotcount_publish(g) != 0);
  assert(lj_safepoint_handshake(g, p->action) >= 2);
  /* The contender can now request its own redispatch epoch. */
  lj_native_enter(tg);
  wait_word(&p->leave);
  (void)lj_native_leave(p->L);
  lj_threading_detach(p->L, 1);
  return NULL;
}

static void check(enum Binding binding, uint32_t action)
{
  lua_State *outer = binding == EXACT ? NULL : ljt_lua_newstate_openlibs();
  lua_State *L = ljt_lua_newstate_openlibs();
  global_State *g = G(L);
  TGState *self = g->main_tg;
  TGState *raw;
  Peer peer = {0};
  pthread_t thread;
  uint64_t epoch, generation, outer_epoch = 0;
  if (binding == CLEARED) {
    lua_close(outer);
    outer = NULL;
  }
  raw = binding == EXACT ? self : (outer ? G(outer)->main_tg : NULL);
  assert(lj_thr_get_tg() == raw && G2TG(g) == self);
  if (outer) outer_epoch = gc2_hs_epoch_acq(G(outer));
#if LJ_TARGET_X64
  generation = lj_tg_hotcount_applied_generation_acq(self);
  epoch = gc2_hs_epoch_acq(g);
  ljt_lua_dostring(L, "jit.opt.start('hotloop=19')");
  assert(lj_tg_hotcount_applied_generation_acq(self) == generation + 1);
  assert(gc2_hs_epoch_acq(g) == epoch && lj_thr_get_tg() == raw);
#endif
  assert(luaJIT_setmode(L, 0, LUAJIT_MODE_ENGINE | LUAJIT_MODE_ON));
  lua_gc(L, LUA_GCCOLLECT, 0);
  lua_gc(L, LUA_GCSTOP, 0);
  peer.action = action;
  peer.L = lua_newthread(L);
  assert(pthread_create(&thread, NULL, peer_main, &peer) == 0);
  while (!la_load32_acq(&peer.ready)) (void)lj_safepoint_ack(L);
  epoch = gc2_hs_epoch_acq(g);
  generation = lj_tg_hotcount_applied_generation_acq(self);
  la_store32_rel(&peer.start, 1);
  /* Only the owner can acknowledge this running TG. Enter the public API
  ** after the peer has counted and published our exact request. */
  while (!(lj_tg_reqmask_acq(self) & action)) la_cpu_pause();
  assert(lj_tg_in_native_acq(self) == 0);
  assert(luaJIT_setmode(L, 0, LUAJIT_MODE_ENGINE | LUAJIT_MODE_OFF));
#if LJ_DISPATCH_TG_ONLY
  /* A mode setter repairs only its own image. Request the competing
  ** counted update explicitly to exercise the owner lookup across heaps. */
  assert(lj_thr_get_tg() == raw);
  assert(lj_safepoint_handshake(g, LJ_GC2_HS_REDISPATCH) >= 2);
#endif
  assert(gc2_hs_pending_acq(g) == 0 && gc2_hs_leader_acq(g) == 0);
  assert(gc2_hs_epoch_acq(g) >= epoch + 2);
  assert(lj_tg_hs_epoch_ack_acq(self) == gc2_hs_epoch_acq(g));
  if (action == LJ_GC2_HS_RESET_HOTCOUNT)
    assert(lj_tg_hotcount_applied_generation_acq(self) > generation);
  assert(lj_thr_get_tg() == raw);
  la_store32_rel(&peer.leave, 1);
  assert(pthread_join(thread, NULL) == 0);
  lua_pop(L, 1);
  ljt_lua_dostring(L, "assert(not jit.status())");
  if (outer) {
    assert(gc2_hs_epoch_acq(G(outer)) == outer_epoch);
    ljt_lua_dostring(outer, "assert(jit.status())");
  }
  lua_close(L);
  if (outer) lua_close(outer);
}

int main(void)
{
  int binding;
  for (binding = EXACT; binding <= CLEARED; binding++) {
    check((enum Binding)binding, LJ_GC2_HS_FLUSH_SSB);
    check((enum Binding)binding, LJ_GC2_HS_RESET_HOTCOUNT);
  }
  puts("t-safepoint-independent-states OK");
  return 0;
}
