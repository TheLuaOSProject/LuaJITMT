/*
** Trace exit scheduling can make a decision without a TG registry census.
*/

#include <assert.h>
#include <stdio.h>

#include "lauxlib.h"
#include "lj_gc.h"
#include "lj_gc2.h"
#include "lj_tg.h"

static unsigned census_calls;

int __real_lj_tg_any_jit_active(global_State *g);

int __wrap_lj_tg_any_jit_active(global_State *g)
{
  census_calls++;
  return __real_lj_tg_any_jit_active(g);
}

int main(void)
{
  lua_State *L = luaL_newstate();
  global_State *g;
  TGState *tg;
  uint64_t since, hard, hard_check;

  assert(L != NULL);
  g = G(L);
  tg = L2TG(L);
  assert(tg != NULL && lj_gc2_jit_entry_open(g));
  lua_gc(L, LUA_GCSTOP, 0);
  since = lj_gc2_alloc_since_load(g);
  hard = lj_gc2_hard_load(g);
  hard_check = lj_gc2_hard_check_load(g);
  assert(hard < UINT64_MAX);
  lj_gc2_alloc_since_store(g, 0);

  lj_tg_store_jit_base(tg, L->base);
  census_calls = 0;
  assert(!lj_gc2_jit_needs_exit(g));
  assert(census_calls == 0);

  /* A local active trace is enough to honor hard debt or a closed gate. */
  lj_gc2_hard_check_store(g, hard + 1);
  lj_gc2_alloc_since_store(g, hard + 1);
  assert(lj_gc2_jit_needs_exit(g));
  assert(census_calls == 0);
  lj_gc2_alloc_since_store(g, 0);
  gc2_jit_phase_gate_rel(g, 0);
  assert(lj_gc2_jit_needs_exit(g));
  assert(census_calls == 0);

  /* Pending work and an inactive current carrier still need the census. */
  lj_tg_store_jit_base(tg, NULL);
  assert(!lj_gc2_jit_needs_exit(g));
  assert(census_calls == 1);
  gc2_jit_phase_gate_rel(g, 1);

  lj_gc2_alloc_since_store(g, since);
  lj_gc2_hard_check_store(g, hard_check);
  lua_close(L);
  puts("t-jit-exit-pacing OK");
  return 0;
}
