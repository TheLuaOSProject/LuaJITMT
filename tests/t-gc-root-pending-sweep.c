/*
** Late ownership publications at the final GC2 sweep cursor.
*/

#include <assert.h>

#include "lua.h"
#include "lauxlib.h"
#include "lj_obj.h"
#include "lj_arena.h"
#include "lj_gc.h"
#include "lj_gc2.h"
#include "lj_str.h"
#include "lj_tab.h"
#include "lj_tg.h"
#include "lj_udata.h"

typedef enum {
  ALL_NEW, OLD_TAIL, HUGE_AFTER_MAIN, UNPREPARED_OWNER, LINKING_HEAD,
  REPAIR_SPINE, REPAIR_PENDING
} SweepCase;

/* Set up the same sweep boundary as t-arena-gcsweep.c. No mark or weak
** work is outstanding in this single-threaded fixture. */
static void begin_sweep(global_State *g, TGState *tg)
{
  LJGC2ActivationSnap idle, mark, weak, sweep;
  uint64_t epoch;
  assert(gc2_phase_acq(g) == LJ_GC2_IDLE);
  idle = lj_gc2_activation_snapshot(&g->gc2.activation);
  epoch = idle.mark_epoch + 1;
  assert(lj_gc2_activation_try_transition(&g->gc2.activation, &idle, epoch,
           LJ_GC2_ACT_MARK, &mark) == LJ_GC2_TRANSITION_OK);
  assert(lj_gc2_activation_try_transition(&g->gc2.activation, &mark, epoch,
           LJ_GC2_ACT_WEAK, &weak) == LJ_GC2_TRANSITION_OK);
  assert(lj_gc2_activation_try_transition(&g->gc2.activation, &weak, epoch,
           LJ_GC2_ACT_SWEEP_OPEN, &sweep) == LJ_GC2_TRANSITION_OK);
  gc2_cycle_inc_acqrel(g);
  gc2_phase_rel(g, LJ_GC2_SWEEP);
  gc2_sweep_root_scanned_rel(g, 1);
  lj_str_gc2_sweep_begin(g, 0);
  assert(lj_gc2_handshake(g, LJ_GC2_HS_RESET_ALLOC) == 1);
  assert(la_load32_acq(&tg->alloc.prepare_epoch) == gc2_cycle_acq(g));
}

static void clear_mark(void *base)
{
  GCArena *a = lj_arena_of(base);
  uint32_t cell = lj_arena_cellof(base);
  assert(!lj_arena_ishuge(a) && lj_arena_bm_get(a->block, cell));
  lj_arena_bm_clear(a->mark, cell);
}

static int marked(void *base)
{
  return lj_arena_bm_get(lj_arena_of(base)->mark, lj_arena_cellof(base));
}

static void test_final_flush(SweepCase scenario)
{
  const uint32_t old_flags = LJ_AF_PREPSWEEP|LJ_AF_NEEDSWEEP|LJ_AF_QUARANTINE;
  lua_State *L = luaL_newstate();
  global_State *g;
  TGState *tg;
  GCobj *anchor, *saved_next, *old = NULL, *head, *after_main;
  GCtab *tab;
  GCRef *end;
  void *array, *nodes;
  assert(L != NULL);
  g = G(L);
  tg = G2TG(g);
  assert(lj_gc2_worker_stop(g));

  /* Keep a real terminal edge as the sweep cursor. A separate ordinary
  ** anchor lets the repair case restore the original spine at teardown. */
  anchor = obj2gco(lj_tab_new(L, 0, 0));
  (void)lj_gc_flush_root_pending(g);
  assert(lj_gc_root_acq(g) == anchor);
  saved_next = lj_obj_gcw_acq(anchor);
  assert(saved_next != NULL);
  end = lj_gc_root_ref(g);
  while (gcref_acq(*end))
    end = lj_obj_gcwref(gcref_acq(*end));

  if (scenario == OLD_TAIL)
    old = obj2gco(lj_tab_new(L, 0, 0));
  begin_sweep(g, tg);
  if (old)
    assert(lj_arena_flags_acq(lj_arena_of(old)) & LJ_AF_NEEDSWEEP);
  tab = lj_tab_new(L, 128, 3);
  head = obj2gco(lj_tab_new(L, 0, 0));
  after_main = obj2gco(lj_udata_new(L, scenario == HUGE_AFTER_MAIN ?
                                    LJ_HUGE_THRESHOLD + 1 : 16, NULL));
  assert(!(lj_arena_flags_acq(lj_arena_of(tab)) & old_flags));
  assert(!(lj_arena_flags_acq(lj_arena_of(head)) & old_flags));
  assert(!!lj_arena_ishuge(lj_arena_of(after_main)) ==
         (scenario == HUGE_AFTER_MAIN));
  assert(lj_tg_gcroot_pending_after_main_acq(tg) == after_main);
  assert(lj_tg_gcroot_pending_acq(tg) == head);
  assert(lj_obj_gcw_acq(head) == obj2gco(tab));
  assert(lj_obj_gcw_acq(obj2gco(tab)) == old);

  assert(lj_tab_array_separated_acap_acq(tab) != 0);
  assert(lj_tab_node_acq(tab) != &g->nilnode);
  array = lj_tab_array_hdrw(lj_tab_array_acq(tab));
  nodes = lj_tab_node_hdrw(lj_tab_node_acq(tab));
  clear_mark(array);
  clear_mark(nodes);

  if (scenario == UNPREPARED_OWNER)
    la_store32_rel(&tg->alloc.prepare_epoch, gc2_cycle_acq(g) - 1);
  if (scenario == LINKING_HEAD)
    assert(lj_arena_root_state_cas(lj_arena_of(head), lj_arena_cellof(head),
                                   LJ_ARENA_ROOT_MEMBER, LJ_ARENA_ROOT_LINKING));
  if (scenario == REPAIR_SPINE) {
    lj_obj_setgcwrel(anchor, anchor);
    lj_gcroot_repair_epoch_add(g);
  }
  if (scenario == REPAIR_PENDING)
    lj_obj_setgcwrel(obj2gco(tab), head);

  assert(gcref_acq(*end) == NULL);
  gc2_worker_active_rel(g, 1);
  gc2_sweep_root_cursor_rel(g, end);
  gc2_sweep_root_done_rel(g, 0);
  assert(lj_gc_sweep_gc2_unmarked(g) == 0);
  assert(lj_tg_gcroot_pending_acq(tg) == NULL);
  assert(lj_tg_gcroot_pending_after_main_acq(tg) == NULL);
  assert(lj_gcroot_pending_hint_acq(g) == 0);
  assert(lj_gc_root_acq(g) == head);
  assert(lj_obj_gcw_acq(obj2gco(mainthread_acq(g))) == after_main);
  if (scenario == ALL_NEW) {
    assert(gc2_sweep_root_done_acq(g));
    assert(gc2_sweep_root_cursor_acq(g) == NULL);
    assert(marked(array) && marked(nodes));
  } else {
    assert(!gc2_sweep_root_done_acq(g));
    assert(gc2_sweep_root_cursor_acq(g) == lj_gc_root_ref(g));
  }

  if (scenario == UNPREPARED_OWNER)
    la_store32_rel(&tg->alloc.prepare_epoch, gc2_cycle_acq(g));
  if (scenario == LINKING_HEAD)
    assert(lj_arena_root_state_cas(lj_arena_of(head), lj_arena_cellof(head),
                                   LJ_ARENA_ROOT_LINKING, LJ_ARENA_ROOT_MEMBER));
  if (scenario == REPAIR_SPINE) {
    assert(lj_obj_gcw_acq(anchor) == NULL);
    lj_obj_setgcwrel(anchor, saved_next);
    lj_gcroot_repair_epoch_add(g);
  }
  if (scenario == REPAIR_PENDING)
    assert(lj_obj_gcw_acq(obj2gco(tab)) == anchor);
  /* Restore the pre-prune boundary so preserve-abort can thaw the arenas. */
  gc2_worker_active_rel(g, 0);
  gc2_sweep_root_done_rel(g, 0);
  gc2_sweep_root_cursor_rel(g, NULL);
  lj_gc2_preserve_abort_to_idle(g);
  assert(gc2_phase_acq(g) == LJ_GC2_IDLE);
  lua_close(L);
}

int main(void)
{
  test_final_flush(ALL_NEW);
  test_final_flush(OLD_TAIL);
  test_final_flush(HUGE_AFTER_MAIN);
  test_final_flush(UNPREPARED_OWNER);
  test_final_flush(LINKING_HEAD);
  test_final_flush(REPAIR_SPINE);
  test_final_flush(REPAIR_PENDING);
  return 0;
}
