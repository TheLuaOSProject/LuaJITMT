/* A nested dispatch can consume the wake for a detached, empty worker TG. */
#include <assert.h>

#include "lj_obj.h"
#include "lj_gc.h"
#include "lj_gc2.h"
#include "lj_safepoint.h"
#include "lj_tg.h"
#include "lj_thr.h"
#include "../lib/lua_fixture_helpers.h"

static enum { INACTIVE, NESTED, RESTORED } stage;
static uint32_t cycle, nested_wakes, nested_allocs, restored_allocs;
static uint64_t completed, unlink_epoch;

static void check_idle(global_State *g)
{
  assert(lj_gc_auto_running(g));
  assert(gc2_phase_acq(g) == LJ_GC2_IDLE);
  assert(gc2_cycle_acq(g) == cycle);
  assert(gc2_sweep_to_idle_acq(g) == completed);
}

void __real_lj_safepoint_vm_checkpoint(lua_State *L, int trace_exit);

void __wrap_lj_safepoint_vm_checkpoint(lua_State *L, int trace_exit)
{
  global_State *g = G(L);
  TGState *tg = g->main_tg;
  uint32_t pending;
  int outer, ordinary_alloc;
  if (stage == INACTIVE) {
    __real_lj_safepoint_vm_checkpoint(L, trace_exit);
    return;
  }
  check_idle(g);
  pending = la_load32_acq(&tg->vm_checkpoint_pending);
  outer = curr_funcisL(L) && lj_safepoint_outer_lua_frame(L, tg);
  ordinary_alloc = (pending & LJ_STR_AUTO_ALLOC) && !(pending & LJ_VM_TG_REAP);
  if (stage == NESTED && !outer) {
    if (pending & LJ_VM_TG_REAP)
      nested_wakes++;
    if (pending & LJ_STR_AUTO_ALLOC)
      nested_allocs++;
  }
  if (stage == RESTORED && !restored_allocs)
    assert(la_load64_acq(&tg->dead_tg_epoch) == unlink_epoch);
  if (stage == RESTORED && outer && ordinary_alloc)
    restored_allocs++;

  __real_lj_safepoint_vm_checkpoint(L, trace_exit);
  check_idle(g);
  if (stage == NESTED)
    assert(la_load64_acq(&tg->dead_tg_epoch) == unlink_epoch);
  if (stage == RESTORED && outer && ordinary_alloc && restored_allocs == 1)
    assert(la_load64_acq(&tg->dead_tg_epoch) == unlink_epoch + 1);
}

static int defer_and_call(lua_State *L)
{
  global_State *g = G(L);
  TGState *main_tg = g->main_tg, *cursor;
  TGState *worker = lj_mem_newt(L, sizeof(TGState), TGState);
  assert(lj_tg_init_thread(g, worker, NULL, 1));
  lj_tg_tid_rel(worker, lj_thr_newid());
  lj_arena_alloc_owner_rel(&worker->alloc, lj_tg_tid_acq(worker));
  lj_tg_flags_or_rlx(worker, TGF_LUA_ALLOC);
  lj_tg_attach(g, worker);
  lj_tg_detach(g, worker);

  assert(!main_tg->dead_tg_head);
  unlink_epoch = la_load64_acq(&main_tg->dead_tg_epoch);
  lj_tg_reclaim_empty_defer(g, worker);
  assert(la_load32_acq(&main_tg->vm_checkpoint_pending) & LJ_VM_TG_REAP);
  stage = NESTED;
  lua_pushvalue(L, 1);
  lua_call(L, 0, 0);

  /* The callback consumed the wake, but its C caller can still hold a raw
  ** registry cursor. Only the durable debt remains for the outer dispatch. */
  assert(nested_wakes && nested_allocs);
  assert(!(la_load32_acq(&main_tg->vm_checkpoint_pending) & LJ_VM_TG_REAP));
  assert(la_load32_acq(&main_tg->dead_tg_debt) && !main_tg->dead_tg_head);
  assert(la_load64_acq(&main_tg->dead_tg_epoch) == unlink_epoch);
  for (cursor = gc2_tg_list_acq(g); cursor && cursor != worker;
       cursor = lj_tg_next_acq(cursor)) {}
  assert(cursor == worker);
  stage = RESTORED;
  return 0;
}

int main(void)
{
  lua_State *L = ljt_lua_newstate_openlibs();
  global_State *g = G(L);
  assert(lj_gc2_worker_stop(g));
  ljt_lua_dostring(L, "jit.off()");
  lua_register(L, "defer_and_call", defer_and_call);
  ljt_lua_loadstring(L,
    "local function allocate()\n"
    "  local row\n"
    "  for i = 1, 4096 do row = {i, i + 1} end\n"
    "  return row[1]\n"
    "end\n"
    "defer_and_call(allocate)\n"
    "assert(allocate() == 4096)\n");
  lua_gc(L, LUA_GCCOLLECT, 0);
  /* Keep allocation checkpoints enabled. No collection may supply another
  ** IDLE transition and wake that would mask the lost first request. */
  lj_gc_threshold_store(g, LJ_MAX_MEM);
  lj_gc2_trigger_store(g, UINT64_MAX);
  lj_gc2_hard_store(g, UINT64_MAX);
  cycle = gc2_cycle_acq(g);
  completed = gc2_sweep_to_idle_acq(g);
  check_idle(g);
  ljt_lua_pcall(L, 0, 0, "empty worker allocation retry");
  check_idle(g);
  assert(restored_allocs);
  assert(la_load64_acq(&g->main_tg->dead_tg_epoch) == unlink_epoch + 1);
  stage = INACTIVE;
  lua_close(L);
  return 0;
}
