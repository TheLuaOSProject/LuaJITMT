/* GC publication and relocation at channel read handoffs. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "lauxlib.h"
#include "lualib.h"
#include "lj_chan.h"
#include "lj_gc2.h"
#include "lj_gc.h"
#include "lj_trace.h"

enum Phase { IDLE, REPLACE, ROOT, MOVE_PEEK, MOVE_RECV };
static enum Phase phase;
static LJChan *channel;
static lua_State *actor;
static TValue value;
static int transfers;
static int changed, stack_roots, rejected_barriers, moved, collected;

static int candidate(cTValue *tv)
{
  return tv_rawload(tv) == tv_rawload(&value);
}

static void replace(void)
{
  TValue old, next;
  assert(lj_chan_try_recv(channel, &old) == LJ_CHAN_OK && candidate(&old));
  setintV(&next, 73);
  assert(lj_chan_try_send(channel, &next) == LJ_CHAN_OK);
  changed++;
  lua_gc(actor, LUA_GCCOLLECT, 0);
  lua_gc(actor, LUA_GCCOLLECT, 0);
  lua_getglobal(actor, "watch");
  lua_rawgeti(actor, -1, 1);
  collected = lua_isnil(actor, -1);
  lua_pop(actor, 2);
}

static void move_stack(lua_State *L)
{
  uintptr_t old = (uintptr_t)tvref(L->stack);
  assert(lua_checkstack(L, 4096));
  assert((uintptr_t)tvref(L->stack) != old);
  moved++;
}

int __real_lj_gc2_tv_lease_acquire(global_State *g, cTValue *tv,
                                    LJGC2Lease *lease);
int __wrap_lj_gc2_tv_lease_acquire(global_State *g, cTValue *tv,
                                    LJGC2Lease *lease)
{
  if (phase == REPLACE && !changed && candidate(tv))
    replace();
  if (phase == MOVE_PEEK && !moved && candidate(tv)) {
    move_stack(actor);
    return LJ_GC2_TV_EDGE_RETRY;
  }
  return __real_lj_gc2_tv_lease_acquire(g, tv, lease);
}

void __real_lj_gc_pubroot(lua_State *L, cTValue *tv);
void __wrap_lj_gc_pubroot(lua_State *L, cTValue *tv)
{
  if (phase == REPLACE && !changed && candidate(tv)) {
    replace();
    rejected_barriers++;
    return;
  }
  if (phase != IDLE && candidate(tv) &&
      ((uintptr_t)tv < (uintptr_t)tvref(L->stack) ||
       (uintptr_t)tv >= (uintptr_t)tvref(L->maxstack))) {
    /* The collectable source is still present at the deletion barrier. */
    assert(tv_rawload_acq(&channel->slot[0].tv) == tv_rawload(tv));
    transfers++;
  }
  __real_lj_gc_pubroot(L, tv);
}

void __real_lj_gc2_publish_read_root(lua_State *L, cTValue *tv, int stack);
void __wrap_lj_gc2_publish_read_root(lua_State *L, cTValue *tv, int stack)
{
  if (phase != IDLE && candidate(tv)) {
    assert(phase != REPLACE);
    assert(stack && (uintptr_t)tv >= (uintptr_t)L->base &&
           (uintptr_t)tv < (uintptr_t)L->top);
    if (transfers)
      assert(lj_tv_isnil_acq(&channel->slot[0].tv));
    else
      assert(tv_rawload_acq(&channel->slot[0].tv) == tv_rawload(tv));
    stack_roots++;
  }
  __real_lj_gc2_publish_read_root(L, tv, stack);
}

void __real_lj_trace_abort_owner_before_park(lua_State *L);
void __wrap_lj_trace_abort_owner_before_park(lua_State *L)
{
  if (phase == MOVE_RECV && !moved && L == actor) {
    move_stack(L);
    assert(lj_chan_try_send(channel, &value) == LJ_CHAN_OK);
  }
  __real_lj_trace_abort_owner_before_park(L);
}

static void check(enum Phase test, const char *operation)
{
  lua_State *L = luaL_newstate();
  assert(L);
  luaL_openlibs(L);
  assert(luaL_dostring(L,
         "local c=require('threading').channel(1); local v={n=91}; "
         "watch=setmetatable({v}, {__mode='v'}); "
         "return c, v, function(method) "
         "if method=='blocking' then return c:recv() end "
         "return c[method](c, 4) end") == 0);
  actor = L;
  channel = (LJChan *)uddata(udataV(L->base));
  value = L->base[1];
  transfers = changed = stack_roots = rejected_barriers = moved = collected = 0;
  if (test != MOVE_RECV)
    assert(lj_chan_try_send(channel, &value) == LJ_CHAN_OK);
  if (test == REPLACE) {
    lua_pushnil(L);
    lua_replace(L, 2);  /* Leave the channel as the only strong source. */
  }
  lua_pushstring(L, operation);
  phase = test;
  assert(lua_pcall(L, 1, 2, 0) == LUA_OK);
  phase = IDLE;
  assert(lua_toboolean(L, -1));
  if (test == REPLACE) {
    assert(changed == 1 && collected && rejected_barriers == 0);
    assert(lua_tointeger(L, -2) == 73 && stack_roots == 0);
  } else {
    assert(lua_rawequal(L, 2, -2) && stack_roots == 1);
    assert(transfers == (strcmp(operation, "peek") != 0));
    if (test == MOVE_PEEK || test == MOVE_RECV) assert(moved == 1);
  }
  lua_close(L);
}

int main(void)
{
  check(REPLACE, "peek");
  check(REPLACE, "recv");
  check(ROOT, "recv");
  check(ROOT, "peek");
  check(MOVE_PEEK, "peek");
  check(MOVE_RECV, "recv");
  check(MOVE_RECV, "blocking");
  puts("t-channel-read-root OK");
  return 0;
}
