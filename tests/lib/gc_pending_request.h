#ifndef TEST_GC_PENDING_REQUEST_H
#define TEST_GC_PENDING_REQUEST_H

#include <assert.h>
#include "lj_gc2.h"

/* An accounting flush after a completed IDLE epoch may defer its trigger
** check once. Spend that flush below the hard limit, then cross the request
** threshold in one allocation without driving the pending cycle in a later
** C API checkpoint. */
static int request_gc_through_allocation(lua_State *L)
{
  global_State *g = G(L);
  uint64_t since, trigger = lj_gc2_trigger_load(g);
  size_t bytes = LJ_GC2_ACCT_FLUSH;
  (void)lua_newuserdata(L, LJ_GC2_ACCT_FLUSH);
  lua_pop(L, 1);
  if (!gc2_cycle_leader_acq(g)) {
    since = lj_gc2_alloc_since_load(g);
    if (since < trigger) bytes += (size_t)(trigger - since);
    assert(since + bytes < lj_gc2_hard_load(g));
    (void)lua_newuserdata(L, bytes);
    lua_pop(L, 1);
  }
  return 0;
}

#endif
