/* Full GC can return to a counted reader at each physical sweep boundary. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lj_gc2.h"
#include "lj_str.h"
#include "lj_tg.h"
#include "lib/lua_fixture_helpers.h"

enum { NKEYS = 2 * LJ_STR_RETIRE_BATCH_CAP + 17, KEYLEN = 96 };
enum Timing { BEFORE, AFTER_UNLINK, AT_CLOSE };
enum Reader { ARENA, DIRECTORY, MAPPING };
typedef struct Probe {
  global_State *g;
  GCobj *obj;
  LJGC2Lease lease;
  LJHugeReader mapping;
  enum Reader reader;
  enum Timing timing;
  int held;
} Probe;

static LJ_TLS Probe *watch;

static void take(Probe *p)
{
  assert(!p->held);
  if (p->reader == DIRECTORY) {
    assert(lj_gc2_smr_read_try(p->g));
  } else if (p->reader == MAPPING) {
    assert(lj_arena_hugetab_reader_acquire(&p->g->main_tg->huge, p->obj,
             &p->mapping, NULL) == LJ_ARENA_HUGE_READER_ACQUIRED);
  } else {
    assert(lj_gc2_obj_lease_acquire(p->g, p->obj, (uint32_t)~LJ_TUDATA,
                                    NULL, &p->lease) >= 0);
    assert(p->lease.arena && p->lease.admission > 0);
  }
  p->held = 1;
}

uint32_t __real_lj_str_gc2_sweep_step(global_State *g, uint32_t limit);
uint32_t __wrap_lj_str_gc2_sweep_step(global_State *g, uint32_t limit)
{
  uint32_t n = __real_lj_str_gc2_sweep_step(g, limit);
  if (watch && !watch->held && watch->timing == AFTER_UNLINK &&
      lj_str_sweep_phase_acq(g) == LJ_STR_SWEEP_DONE &&
      lj_str_retired_batch_head_acq(g)) {
    assert(watch->g == g && lj_str_reclaim_exclusive_acq(g));
    take(watch);
  }
  return n;
}

void __real_lj_str_gc2_sweep_finish(global_State *g);
void __wrap_lj_str_gc2_sweep_finish(global_State *g)
{
  __real_lj_str_gc2_sweep_finish(g);
  if (watch && !watch->held && watch->timing == AT_CLOSE) {
    assert(watch->g == g && lj_str_reclaim_exclusive_acq(g));
    assert(lj_str_retired_batch_head_acq(g));
    take(watch);
  }
}

static GCstr *key(lua_State *L, unsigned i)
{
  char buf[KEYLEN];
  GCstr *s;
  memset(buf, 'k', sizeof(buf));
  assert(snprintf(buf, sizeof(buf), "reader-key-%u", i) > 0);
  lua_pushlstring(L, buf, sizeof(buf));
  s = strV(L->top-1);
  /* Leave no copy in a stale native stack slot. */
  lua_pushnil(L);
  lua_replace(L, -2);
  lua_pop(L, 1);
  return s;
}

static void check(enum Reader reader, enum Timing timing)
{
  lua_State *L = ljt_lua_newstate_openlibs();
  global_State *g = G(L);
  GCstr *identity[NKEYS];
  Probe p = {0};
  unsigned char *body;
  uint64_t unlinked, reclaimed;
  unsigned i;
  lua_gc(L, LUA_GCCOLLECT, 0);
  lua_gc(L, LUA_GCSTOP, 0);
  body = (unsigned char *)lua_newuserdata(L, 96);
  body[0] = 37;
  body[95] = 203;
  p.g = g;
  p.obj = gcV(L->top-1);
  p.reader = reader;
  p.timing = timing;
  for (i = 0; i < NKEYS; i++)
    identity[i] = key(L, i);
  unlinked = la_load64_acq(&g->str.sweep_unlinked);
  reclaimed = la_load64_acq(&g->str.sweep_reclaimed);
  if (timing == BEFORE) take(&p);
  watch = &p;
  lua_gc(L, LUA_GCCOLLECT, 0);
  watch = NULL;
  assert(p.held && body[0] == 37 && body[95] == 203);
  assert(gc2_phase_acq(g) == (timing == AT_CLOSE ? LJ_GC2_IDLE : LJ_GC2_SWEEP));
  assert(!lj_str_reclaim_exclusive_acq(g) && !lj_str_reclaim_scope_acq(g));
  assert(!lj_str_sweep_batch_acq(g) && !lj_str_retired_batch_head_acq(g));
  assert(la_load64_acq(&g->str.sweep_unlinked) >= unlinked + NKEYS);
  assert(la_load64_acq(&g->str.sweep_reclaimed) == reclaimed);
  lua_gc(L, LUA_GCSTOP, 0);
  for (i = 0; i < NKEYS; i++)
    assert(key(L, i) == identity[i]);
  lua_gc(L, LUA_GCCOLLECT, 0);
  assert(!lj_str_reclaim_exclusive_acq(g));
  if (reader == DIRECTORY)
    lj_gc2_smr_read_leave(g);
  else
    lj_gc2_lease_release(&p.lease);
  for (i = 0; i < 4 &&
       la_load64_acq(&g->str.sweep_reclaimed) < reclaimed + NKEYS; i++)
    lua_gc(L, LUA_GCCOLLECT, 0);
  assert(gc2_phase_acq(g) == LJ_GC2_IDLE);
  assert(la_load64_acq(&g->str.sweep_reclaimed) >= reclaimed + NKEYS);
  assert(lua_touserdata(L, 1) == body && body[0] == 37 && body[95] == 203);
  lua_close(L);
}

static void check_mapping(enum Timing timing)
{
  size_t size = 1024 * 1024;
  char *bytes = (char *)malloc(size);
  lua_State *L = ljt_lua_newstate_openlibs();
  global_State *g = G(L);
  GCstr *s;
  Probe p = {0};
  unsigned i;
  assert(bytes);
  memset(bytes, 'q', size);
  lua_gc(L, LUA_GCCOLLECT, 0);
  lua_gc(L, LUA_GCSTOP, 0);
  lua_pushlstring(L, bytes, size);
  s = strV(L->top-1);
  p.g = g;
  p.obj = obj2gco(s);
  p.reader = MAPPING;
  p.timing = timing;
  lua_pushnil(L);
  lua_replace(L, -2);
  lua_pop(L, 1);
  if (timing == BEFORE) take(&p);
  watch = &p;
  lua_gc(L, LUA_GCCOLLECT, 0);
  watch = NULL;
  assert(p.held && !lj_str_reclaim_exclusive_acq(g));
  assert(gc2_phase_acq(g) == (timing == AT_CLOSE ? LJ_GC2_IDLE : LJ_GC2_SWEEP));
  assert(memcmp(strdata(s), bytes, size) == 0);
  lua_pushlstring(L, bytes, size);
  assert(strV(L->top-1) == s);
  assert(lj_arena_hugetab_reader_release(&p.mapping, NULL) ==
         LJ_ARENA_HUGE_READER_RELEASED);
  lua_pushnil(L);
  lua_replace(L, -2);
  lua_pop(L, 1);
  for (i = 0; i < 4 && lj_arena_hugetab_lookup(&g->main_tg->huge, s, NULL); i++)
    lua_gc(L, LUA_GCCOLLECT, 0);
  assert(!lj_arena_hugetab_lookup(&g->main_tg->huge, s, NULL));
  lua_close(L);
  free(bytes);
}

int main(void)
{
  check(ARENA, BEFORE);
  check(DIRECTORY, BEFORE);
  check(ARENA, AFTER_UNLINK);
  check(DIRECTORY, AFTER_UNLINK);
  check(DIRECTORY, AT_CLOSE);
  check_mapping(BEFORE);
  check_mapping(AFTER_UNLINK);
  check_mapping(AT_CLOSE);
  puts("t-gc2-retained-reader OK");
  return 0;
}
