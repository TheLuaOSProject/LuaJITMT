/* Protected calls may collect a different heap under an outer directory read. */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "lj_gc2.h"
#include "lj_str.h"
#include "../lib/lua_fixture_helpers.h"

enum { NKEYS = 2 * LJ_STR_RETIRE_BATCH_CAP + 17 };

static void collect_independent(int outer_read, int target_read)
{
  lua_State *outer = ljt_lua_newstate_openlibs();
  lua_State *L = ljt_lua_newstate_openlibs();
  global_State *g = G(L);
  char key[96];
  unsigned i;
  uint64_t reclaimed;
  lua_gc(L, LUA_GCCOLLECT, 0);
  lua_gc(L, LUA_GCSTOP, 0);
  memset(key, 'r', sizeof(key));
  for (i = 0; i < NKEYS; i++) {
    assert(snprintf(key, sizeof(key), "domain-%u", i) > 0);
    lua_pushlstring(L, key, sizeof(key));
    lua_pushnil(L);
    lua_replace(L, -2);
    lua_pop(L, 1);
  }
  if (outer_read) assert(lj_gc2_smr_read_tracked_try(G(outer)));
  if (target_read) assert(lj_gc2_smr_read_try(g));
  reclaimed = la_load64_acq(&g->str.sweep_reclaimed);
  lua_gc(L, LUA_GCCOLLECT, 0);
  if (target_read) {
    assert(gc2_phase_acq(g) == LJ_GC2_SWEEP);
    assert(gc2_smr_readers_acq(g) == 1);
    assert(la_load64_acq(&g->str.sweep_reclaimed) == reclaimed);
    lj_gc2_smr_read_leave(g);
  }
  for (i = 0; i < 4 && la_load64_acq(&g->str.sweep_reclaimed) < reclaimed + NKEYS; i++)
    lua_gc(L, LUA_GCCOLLECT, 0);
  assert(gc2_phase_acq(g) == LJ_GC2_IDLE);
  assert(la_load64_acq(&g->str.sweep_reclaimed) >= reclaimed + NKEYS);
  for (i = 0; i < 4096 && !lua_gc(L, LUA_GCSTEP, 64); i++) {}
  assert(i < 4096 && gc2_smr_readers_acq(g) == 0);
  if (outer_read) {
    assert(gc2_smr_readers_acq(G(outer)) == 1);
    lj_gc2_smr_read_leave(G(outer));
  }
  lua_close(L);
  lua_close(outer);
}

typedef struct Calls {
  lua_State *outer, *middle, *inner;
  int mode, depth, escape;
} Calls;

static void check_read(global_State *g)
{
  assert(lj_gc2_smr_read_tracked_try(g));
  assert(gc2_smr_readers_acq(g) == 1);
  lj_gc2_smr_read_leave(g);
}

static int innermost(lua_State *L)
{
  Calls *c = (Calls *)lua_touserdata(L, 1);
  assert(G(L) == G(c->inner) && c->depth == 1);
  c->depth++;
  assert(gc2_smr_readers_acq(G(L)) == 0);
  check_read(G(c->outer));
  check_read(G(c->middle));
  assert(lj_gc2_smr_read_tracked_try(G(L)));
  check_read(G(L));
  lj_gc2_smr_read_leave(G(L));
  assert(gc2_smr_readers_acq(G(L)) == 0);
  return luaL_error(L, "independent callback error");
}

static int middle(lua_State *L)
{
  Calls *c = (Calls *)lua_touserdata(L, 1);
  lua_State *inner = c->inner;
  int status;
  assert(L == c->middle && c->depth == 0);
  c->depth++;
  assert(lj_gc2_smr_read_tracked_try(G(L)));
  assert(lj_gc2_smr_read_try(G(L)));
  assert(gc2_smr_readers_acq(G(L)) == 1);
  if (c->mode == 0) {
    status = lua_cpcall(inner, innermost, c);
  } else {
    if (c->mode == 2) inner = lua_newthread(inner);
    lua_pushcfunction(inner, innermost);
    lua_pushlightuserdata(inner, c);
    status = c->mode == 1 ? lua_pcall(inner, 1, 0, 0) : lua_resume(inner, 1);
  }
  assert(status == LUA_ERRRUN && c->depth == 2);
  assert(strstr(lua_tostring(inner, -1), "independent callback error"));
  assert(gc2_smr_readers_acq(G(inner)) == 0);
  check_read(G(c->outer));
  check_read(G(L));
  if (!c->escape) {
    lj_gc2_smr_read_leave(G(L));
    lj_gc2_smr_read_leave(G(L));
  }
  return 0;
}

static void nested_calls(int mode, int escape)
{
  Calls c = {0};
  c.outer = ljt_lua_newstate_openlibs();
  c.middle = ljt_lua_newstate_openlibs();
  c.inner = ljt_lua_newstate_openlibs();
  c.mode = mode;
  c.escape = escape;
  assert(lj_gc2_smr_read_tracked_try(G(c.outer)));
  assert(!lj_gc2_smr_read_tracked_try(G(c.middle)));
  ljt_lua_assert_ok(c.middle, lua_cpcall(c.middle, middle, &c),
                    "independent protected call");
  assert(c.depth == 2 && !lj_gc2_smr_read_tracked_try(G(c.middle)));
  if (escape) {
    assert(gc2_smr_readers_acq(G(c.middle)) == 2);
    lj_gc2_smr_read_leave(G(c.middle));
    assert(gc2_smr_readers_acq(G(c.middle)) == 1);
    lj_gc2_smr_read_leave(G(c.middle));
  }
  assert(gc2_smr_readers_acq(G(c.middle)) == 0);
  check_read(G(c.outer));
  lj_gc2_smr_read_leave(G(c.outer));
  assert(gc2_smr_readers_acq(G(c.outer)) == 0);
  lua_close(c.inner);
  lua_close(c.middle);
  lua_close(c.outer);
}

int main(void)
{
  int i;
  collect_independent(0, 0);
  collect_independent(1, 0);
  collect_independent(1, 1);
  for (i = 0; i < 3; i++) {
    nested_calls(i, 0);
    nested_calls(i, 1);
  }
  puts("t-gc2-independent-readers OK");
  return 0;
}
