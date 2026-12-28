/* Set an artificial allocation limit independently of the public pause.
** Keep this shortcut out of the runtime. Production limits depend on
** live bytes and the pending-root scan bound. */
#ifndef LJ_TEST_GC2_PACING_HELPERS_H
#define LJ_TEST_GC2_PACING_HELPERS_H

#include "lj_gc.h"

static inline void ljt_gc2_set_hard(global_State *g, uint32_t hard)
{
  uint64_t old = la_load64_acq(&g->gc2.pacing);
  uint64_t next;
  do {
    next = lj_gc2_pacing_pack((MSize)(old >> 32), hard);
  } while (!la_cas64(&g->gc2.pacing, &old, next, LA_ACQ_REL, LA_ACQ));
  lj_gc2_hard_check_store(g, hard);
}

#endif
