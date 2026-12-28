/* Exercise fresh hash-key publication in one MARK epoch. The keyed value CAS
** has its own GC handoff, so measure the missing-key path before that CAS. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "lua.h"
#include "lauxlib.h"
#include "lj_gc.h"
#include "lj_gc2.h"
#include "lj_str.h"
#include "lj_tab.h"
#include "lj_tg.h"
#include "../lib/tab_forward_helpers.h"

typedef struct MarkWork {
  uint64_t grey, ssb;
  uint32_t pending, cycle;
} MarkWork;

static MarkWork mark_work(global_State *g)
{
  MarkWork work;
  work.grey = gc2_worker_grey_drained_acq(g);
  work.ssb = gc2_worker_ssb_converted_acq(g);
  work.pending = gc2_table_rescan_pending_acq(g);
  work.cycle = gc2_cycle_acq(g);
  return work;
}

static uint32_t drain_mark(lua_State *L)
{
  global_State *g = G(L);
  uint32_t progress, total = 0;
  unsigned turns = 0;
  do {
    assert(gc2_phase_acq(g) == LJ_GC2_MARK);
    assert(turns++ < 256);
    lj_gc2_jit_mark_request_exit(g);
    (void)lj_gc2_flush_ssb(g, L2TG(L));
    progress = lj_gc2_worker_drain(g, LJ_GC2_WORKER_DRAIN_BATCH);
    total += progress;
  } while (progress != 0);
  return total;
}

static void assert_no_rescan(global_State *g, GCtab *t, MarkWork before)
{
  MarkWork after = mark_work(g);
  assert(gc2_phase_acq(g) == LJ_GC2_MARK && after.cycle == before.cycle);
  assert(lj_tab_gc2_rescan_state_acq(t) == LJ_TAB_RESCAN_NONE);
  assert(after.pending == before.pending);
  assert(after.ssb == before.ssb);
  assert(after.grey == before.grey);
}

static void insert_newkey(lua_State *L, GCtab *t, GCstr *s, int collision)
{
  global_State *g = G(L);
  MarkWork before = mark_work(g);
  TValue key, *slot;
  Node *anchor = hashstr(t, s);

  assert(lj_gc2_test_table_scan_current(g, t));
  assert(lj_tab_gc2_rescan_state_acq(t) == LJ_TAB_RESCAN_NONE);
  assert(!lj_tab_getstr(t, s));
  assert(lj_gc2_ismarked(g, obj2gco(s)) == 1);

  setstrV(L, &key, s);
  slot = lj_tab_newkey(L, t, &key);
  assert(collision ? slot != &anchor->val : slot == &anchor->val);
  assert(lj_tab_getstr(t, s) == slot);
  assert(tvisnil(slot));
  assert(!lj_gc2_test_table_scan_current(g, t));
  assert_no_rescan(g, t, before);
  assert(drain_mark(L) == 0);
  assert_no_rescan(g, t, before);

  lj_tab_storeint(L, slot, collision + 1);
}

int main(void)
{
  lua_State *L = luaL_newstate();
  global_State *g;
  GCtab *empty, *chain;
  GCstr *seed, *key, *white;
  char lookup[128];
  TValue keytv;
  MarkWork before;
  uint32_t seq = 0;
  assert(L != NULL);
  g = G(L);
  assert(gc2_n_workers_acq(g) == 0);
  lua_gc(L, LUA_GCSTOP, 0);
  lua_createtable(L, 0, 16);
  empty = tabV(L->top - 1);
  lua_createtable(L, 0, 16);
  chain = tabV(L->top - 1);
  assert(lj_tab_hmask_acq(empty) == lj_tab_hmask_acq(chain));
  seed = tabfwd_find_sid_bucket(L, "barrier-scope", lj_tab_hmask_acq(chain),
                                0, &seq);
  lua_pushlstring(L, strdata(seed), seed->len);
  key = tabfwd_find_sid_bucket(L, "barrier-scope", lj_tab_hmask_acq(chain),
                               0, &seq);
  lua_pushlstring(L, strdata(key), key->len);
  assert(key->len < sizeof(lookup));
  memcpy(lookup, strdata(key), key->len + 1u);
  tabfwd_set_str_i32(L, chain, seed, 3);
  white = lj_str_newlit(L, "unrooted newkey barrier leaf");

  lj_gc2_mark_begin(g);
  assert(gc2_phase_acq(g) == LJ_GC2_MARK);
  assert(lj_tg_mark_active_acq(L2TG(L)));
  (void)lj_gc2_markobj(g, obj2gco(empty));
  (void)lj_gc2_markobj(g, obj2gco(chain));
  (void)lj_gc2_markobj(g, obj2gco(key));
  (void)drain_mark(L);
  insert_newkey(L, empty, key, 0);
  insert_newkey(L, chain, key, 1);

  /* The same observer must see work from a real whole-table barrier. */
  before = mark_work(g);
  lj_gc2_barrier_tab_g(g, chain);
  assert(lj_tab_gc2_rescan_state_acq(chain) == LJ_TAB_RESCAN_COUNTED);
  assert(gc2_table_rescan_pending_acq(g) == before.pending + 1u);
  assert(drain_mark(L) >= 1u);
  assert(gc2_worker_grey_drained_acq(g) == before.grey + 1u);
  assert(gc2_table_rescan_pending_acq(g) == before.pending);

  /* Exercise the publication barrier with a white leaf, without the temporary key
  ** anchor used by the new-key call to protect its input before publication. */
  assert(lj_gc2_ismarked(g, obj2gco(white)) == 0);
  assert(lj_gc2_test_table_scan_current(g, chain));
  before = mark_work(g);
  setstrV(L, &keytv, white);
  lj_gc_pubtabkey(L, chain, &keytv);
  assert(lj_gc2_ismarked(g, obj2gco(white)) == 1);
  assert(!lj_gc2_test_table_scan_current(g, chain));
  assert(drain_mark(L) == 0);
  assert_no_rescan(g, chain, before);

  /* Remove the temporary string roots. Both table edges must survive GC. */
  lua_settop(L, 2);
  lua_gc(L, LUA_GCCOLLECT, 0);
  lua_getfield(L, 1, lookup);
  assert(lua_tointeger(L, -1) == 1);
  lua_getfield(L, 2, lookup);
  assert(lua_tointeger(L, -1) == 2);
  lua_close(L);
  puts("new hash keys preserve the leaf without requeuing the table");
  return 0;
}
