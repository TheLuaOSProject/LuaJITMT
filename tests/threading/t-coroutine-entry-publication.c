/* A collector claims the child the instant its initialized header is visible. */
#include <assert.h>
#include <pthread.h>
#include <stdio.h>

#include "lj_gc.h"
#include "lj_safepoint.h"
#include "lj_thr.h"
#include "lj_tg.h"
#include "../lib/lua_fixture_helpers.h"

typedef struct Probe {
  lua_State *peer, *child;
  GCfunc *entry;
  uint32_t ready, published, claimed, release;
} Probe;

static LJ_TLS Probe *watch;

static void wait_word(uint32_t *p)
{
  while (!la_load32_acq(p)) la_cpu_pause();
}

void __real_lj_gc_publishobj_header(global_State *g, GCobj *o);
void __wrap_lj_gc_publishobj_header(global_State *g, GCobj *o)
{
  __real_lj_gc_publishobj_header(g, o);
  if (watch && o->gch.gct == (uint8_t)~LJ_TTHREAD) {
    assert(watch->child == NULL);
    watch->child = gco2th(o);
    la_store32_rel(&watch->published, 1);
    wait_word(&watch->claimed);
  }
}

static void *scan(void *arg)
{
  Probe *p = (Probe *)arg;
  LJStateClaim claim;
  TGState *tg;
  lua_State *co;
  assert(lj_threading_attach(p->peer));
  tg = G2TG(G(p->peer));
  lj_native_enter(tg);
  la_store32_rel(&p->ready, 1);
  wait_word(&p->published);
  co = p->child;
  assert(lj_state_gcscan_claim(co, &claim));
  assert(co->cframe == NULL && co->status == LUA_OK);
  assert(co->top == co->base + (p->entry != NULL));
  if (p->entry)
    assert(tvisfunc(co->base) && funcV(co->base) == p->entry);
  la_store32_rel(&p->claimed, 1);
  /* An ordinary create or wrap can return while the scanner holds the child. */
  wait_word(&p->release);
  lj_state_dropclaim(&claim);
  (void)lj_native_leave(p->peer);
  lj_threading_detach(p->peer, 1);
  return NULL;
}

static int plus_three(lua_State *L)
{
  lua_pushinteger(L, luaL_checkinteger(L, 1) + 3);
  return 1;
}

static void check(const char *operation, int cfunc)
{
  lua_State *L = ljt_lua_newstate_openlibs();
  lua_State *co = NULL;
  Probe p = {0};
  pthread_t peer;
  int wrapped = operation && operation[0] == 'w';
  lua_gc(L, LUA_GCCOLLECT, 0);
  lua_gc(L, LUA_GCSTOP, 0);
  p.peer = lua_newthread(L);
  if (operation) {
    lua_getglobal(L, "coroutine");
    lua_getfield(L, -1, operation);
    lua_remove(L, -2);
    if (cfunc)
      lua_pushcfunction(L, plus_three);
    else
      ljt_lua_dostring(L, "return function(x) return x+3 end");
    p.entry = funcV(L->top-1);
  }
  assert(pthread_create(&peer, NULL, scan, &p) == 0);
  while (!la_load32_acq(&p.ready)) (void)lj_safepoint_ack(L);
  watch = &p;
  if (operation)
    assert(lua_pcall(L, 1, 1, 0) == LUA_OK);
  else
    co = lua_newthread(L);
  watch = NULL;
  assert(la_load32_acq(&p.claimed));
  la_store32_rel(&p.release, 1);
  assert(pthread_join(peer, NULL) == 0);
  if (wrapped) {
    lua_pushinteger(L, 39);
    assert(lua_pcall(L, 1, 1, 0) == LUA_OK && lua_tointeger(L, -1) == 42);
  } else if (operation) {
    co = lua_tothread(L, -1);
    assert(co == p.child);
    lua_pushinteger(co, 39);
    assert(lua_resume(co, 1) == LUA_OK && lua_tointeger(co, -1) == 42);
  } else {
    assert(co == p.child && lua_gettop(co) == 0);
  }
  lua_close(L);
}

int main(void)
{
  check(NULL, 0);
  check("create", 0);
  check("create", 1);
  check("wrap", 0);
  check("wrap", 1);
  puts("t-coroutine-entry-publication OK");
  return 0;
}
