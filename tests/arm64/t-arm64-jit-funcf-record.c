/*
** macOS ARM64 native-entry contract for fixed FUNCF scalar roots.
** Several primitive-return and arithmetic bodies are recorded, published as
** JFUNCF and entered through the certified fixed-function header path.
*/

#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"

#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__)) && \
    defined(LUAJIT_MT_ARM64_BOOTSTRAP) && \
    defined(LUAJIT_MT_ARM64_JIT_EXPERIMENTAL) && \
    defined(LJ_TRACE_TEST_HELPERS)

#include "lj_obj.h"
#include "lj_atomic.h"
#include "lj_asm.h"
#include "lj_bc.h"
#include "lj_buf.h"
#include "lj_dispatch.h"
#include "lj_func.h"
#include "lj_gc2.h"
#include "lj_ir.h"
#include "lj_jit.h"
#include "lj_snap.h"
#include "lj_target.h"
#include "lj_tg.h"
#include "lj_thr.h"
#include "lj_trace.h"
#include "lj_vm.h"

#if !LJ_HASJIT || LJ_ARM64_JIT_ROOT_RECORDER_FAIL_CLOSED || \
    LJ_ARM64_JIT_FUNCF_RECORDER_FAIL_CLOSED || \
    !LJ_ARM64_JIT_SIDE_RECORDER_FAIL_CLOSED || \
    !LJ_ARM64_JIT_STITCH_RECORDER_FAIL_CLOSED || \
    LJ_ARM64_JIT_LOOP_NATIVE_ENTRY_FAIL_CLOSED || \
    LJ_ARM64_JIT_FORL_NATIVE_ENTRY_FAIL_CLOSED || \
    LJ_ARM64_JIT_JFUNCF_NATIVE_ENTRY_FAIL_CLOSED || \
    !LJ_ARM64_JIT_STITCH_NATIVE_ENTRY_FAIL_CLOSED
#error "t-arm64-jit-funcf-record requires native ARM64 JFUNCF entry"
#endif

enum {
  FUNCF_R_SEPARATOR = REF_BASE+1,
  FUNCF_R_XPOLL,
  FUNCF_R_SUFFIX,
  FUNCF_R_END
};

typedef struct FuncfWordRace {
  BCIns *word;
  BCIns replacement;
  uint32_t saw_pause;
  uint32_t worker_done;
} FuncfWordRace;

typedef struct FuncfProfileRace {
  TGState *tg;
  uint32_t saw_pause;
  uint32_t saw_jit_base;
  uint32_t worker_done;
} FuncfProfileRace;

typedef struct FuncfStopRace {
  global_State *g;
  TGState *tg;
  uint64_t epoch;
  uint32_t saw_pause;
  uint32_t saw_jit_base;
  uint32_t worker_done;
} FuncfStopRace;

static void run_lua(lua_State *L, const char *chunk)
{
  int status = luaL_dostring(L, chunk);
  if (status != LUA_OK) {
    fprintf(stderr, "ARM64 FUNCF record chunk failed: %s\n",
	    lua_tostring(L, -1));
    assert(status == LUA_OK);
  }
}

static GCproto *global_proto(lua_State *L, const char *name)
{
  GCfunc *fn;
  GCproto *pt;
  lua_getglobal(L, name);
  assert(lua_isfunction(L, -1));
  fn = funcV(L->top-1);
  assert(isluafunc(fn));
  pt = funcproto(fn);
  lua_pop(L, 1);
  return pt;
}

static GCfunc *global_lfunc(lua_State *L, const char *name)
{
  GCfunc *fn;
  lua_getglobal(L, name);
  assert(lua_isfunction(L, -1));
  fn = funcV(L->top-1);
  assert(isluafunc(fn));
  lua_pop(L, 1);
  return fn;
}

static void push_integer_args(lua_State *L, int nargs, lua_Integer value)
{
  int i;
  for (i = 0; i < nargs; i++)
    lua_pushinteger(L, value+i);
}

static void call_expect_true(lua_State *L, const char *name, int nargs)
{
  int status;
  int top = lua_gettop(L);
  void *cframe = L->cframe;
  lua_getglobal(L, name);
  push_integer_args(L, nargs, 40);
  status = lua_pcall(L, nargs, 1, 0);
  if (status != LUA_OK) {
    fprintf(stderr, "ARM64 FUNCF true call failed: %s\n",
	    lua_tostring(L, -1));
    assert(status == LUA_OK);
  }
  assert(lua_isboolean(L, -1));
  assert(lua_toboolean(L, -1) != 0);
  lua_pop(L, 1);
  assert(lua_gettop(L) == top);
  assert(L->cframe == cframe);
}

static void expect_exact_true_bytecode(const GCproto *pt, BCIns *startp)
{
  const BCIns *bc = proto_bc(pt);
  BCIns start = (BCIns)la_load32_acq((const uint32_t *)&bc[0]);
  BCIns kpri = (BCIns)la_load32_acq((const uint32_t *)&bc[1]);
  BCIns ret = (BCIns)la_load32_acq((const uint32_t *)&bc[2]);
  BCReg result;

  assert(pt->sizebc == 3);
  assert(pt->numparams == 2);
  assert(pt->framesize == 3);
  assert((pt->flags & PROTO_VARARG) == 0);
  result = (BCReg)(pt->framesize-1u);
  assert(bc_op(start) == BC_FUNCF);
  assert(bc_a(start) == pt->framesize && bc_d(start) == 0);
  assert(bc_op(kpri) == BC_KPRI);
  assert(bc_a(kpri) == result && bc_d(kpri) == 2u);
  assert(bc_op(ret) == BC_RET1);
  assert(bc_a(ret) == result && bc_d(ret) == 2u);
  *startp = start;
}

static int is_exact_true_bytecode(const GCproto *pt)
{
  const BCIns *bc = proto_bc(pt);
  BCIns start, kpri, ret;
  BCReg result;
  if (pt->sizebc != 3 || pt->numparams != 2 || pt->framesize == 0 ||
      (pt->flags & PROTO_VARARG) != 0)
    return 0;
  start = (BCIns)la_load32_acq((const uint32_t *)&bc[0]);
  kpri = (BCIns)la_load32_acq((const uint32_t *)&bc[1]);
  ret = (BCIns)la_load32_acq((const uint32_t *)&bc[2]);
  result = (BCReg)(pt->framesize-1u);
  return bc_op(start) == BC_FUNCF && bc_a(start) == pt->framesize &&
	 bc_d(start) == 0 && bc_op(kpri) == BC_KPRI &&
	 bc_a(kpri) == result && bc_d(kpri) == 2u &&
	 bc_op(ret) == BC_RET1 && bc_a(ret) == result && bc_d(ret) == 2u;
}

static void expect_ir(const IRIns *ir, IRRef ref, IROp op, uint8_t type,
	IRRef op1, IRRef op2)
{
  IRIns ins = ir_load_acq(&ir[ref]);
  assert(ins.o == op);
  assert(ins.t.irt == type);
  assert(ins.op1 == op1);
  assert(ins.op2 == op2);
  assert(ins.s == SPS_NONE);
}

static void expect_exact_snapshots(const GCtrace *T, const GCproto *pt)
{
  const BCIns *bc = proto_bc(pt);
  SnapShot *snap = trace_snap_acq(T);
  SnapEntry *map = trace_snapmap_acq(T);
  uint64_t pcbase;
  MSize result_slot = (MSize)pt->framesize+LJ_FR2;

  assert(trace_nsnap_acq(T) == 2);
  assert(trace_nsnapmap_acq(T) == 5);
  assert(snap_ref_acq(&snap[0]) == FUNCF_R_SEPARATOR);
  assert(snap_mapofs_acq(&snap[0]) == 0);
  assert(snap_nent_acq(&snap[0]) == 0);
  assert(snap_nslots_acq(&snap[0]) == result_slot);
  assert(snap_topslot_acq(&snap[0]) == (MSize)pt->framesize);
  memcpy(&pcbase, &map[0], sizeof(pcbase));
  assert((uint8_t)pcbase == 0);
  assert((const BCIns *)(uintptr_t)(pcbase >> 8) == &bc[1]);

  assert(snap_ref_acq(&snap[1]) == FUNCF_R_XPOLL);
  assert(snap_mapofs_acq(&snap[1]) == 2);
  assert(snap_nent_acq(&snap[1]) == 1);
  assert(snap_nslots_acq(&snap[1]) == result_slot+1u);
  assert(snap_topslot_acq(&snap[1]) == (MSize)pt->framesize);
  assert(snapentry_acq(&map[2]) == SNAP(result_slot, 0, REF_TRUE));
  memcpy(&pcbase, &map[3], sizeof(pcbase));
  assert((uint8_t)pcbase == 0);
  assert((const BCIns *)(uintptr_t)(pcbase >> 8) == &bc[2]);
}

static void expect_exact_ir(const GCtrace *T)
{
  IRIns *ir = trace_ir_acq(T);
  IRRef ref;
  assert(trace_nk_acq(T) == REF_TRUE);
  assert(trace_nins_acq(T) == FUNCF_R_END);
  for (ref = REF_TRUE; ref <= REF_NIL; ref++) {
    IRIns k = ir_load_acq(&ir[ref]);
    assert(k.o == IR_KPRI);
    assert(k.t.irt == (uint8_t)(REF_NIL-ref));
    assert(k.op12 == 0);
  }
  expect_ir(ir, REF_BASE, IR_BASE, IRT_PGC, 0, 0);
  expect_ir(ir, FUNCF_R_SEPARATOR, IR_NOP, IRT_NIL, 0, 0);
  expect_ir(ir, FUNCF_R_XPOLL, IR_XPOLL, IRT_NIL|IRT_GUARD, 1, 0);
  expect_ir(ir, FUNCF_R_SUFFIX, IR_NOP, IRT_NIL, 0, 0);
  assert(ir_load_acq(&ir[FUNCF_R_SUFFIX]).prev == 0);
}

static void expect_funcf_mcode_tail(jit_State *J, const GCtrace *T)
{
  MCode *mcode = trace_mcode_acq(T);
  MSize szmcode = trace_szmcode_acq(T);
  MCode **exittab = trace_exittab_acq(T);
  MCode *gates = trace_exitstub_acq(T);
  MCode *fallback;
  MSize nins, i, nadd = 0, nsub = 0;
  MCode *tail;
  MCode add_fixed = (A64I_ADDx^A64I_K12) | A64F_U12(16) |
		    A64F_D(RID_SP) | A64F_N(RID_SP);
  MCode sub_fixed = 0xd10043ffu;
  MCode indirect = A64I_BR_AUTH | A64F_N(RID_LR);

  assert(mcode != NULL && szmcode > 2u*sizeof(MCode));
  assert((szmcode & (sizeof(MCode)-1u)) == 0);
  nins = szmcode / sizeof(MCode);
  tail = &mcode[nins];
  for (i = 0; i < nins; i++) {
    nadd += mcode[i] == add_fixed;
    nsub += mcode[i] == sub_fixed;
  }
  assert(nadd == 1 && nsub == 0);
#if LJ_ABI_BRANCH_TRACK
  assert(mcode[0] == A64I_BTI_J);
#endif
  if (tail[-1] == indirect) {
    intptr_t k64ofs =
      (intptr_t)((char *)&J->k64[LJ_K64_VM_EXIT_INTERP] -
		 (char *)&J2GG(J)->g);
    MCode ldr_interp;
    assert(tail[-1] == indirect);
    assert(k64ofs >= 0 && (k64ofs & 7) == 0 &&
	   (k64ofs >> 3) < 4096);
    ldr_interp = A64I_LDRx | A64F_D(RID_LR) | A64F_N(RID_GL) |
		 A64F_U12((uint32_t)(k64ofs >> 3));
    assert(tail[-3] == add_fixed);
    assert(tail[-2] == ldr_interp);
  } else {
    intptr_t bytes = (intptr_t)(uintptr_t)(void *)lj_vm_exit_interp -
		     (intptr_t)(uintptr_t)(void *)&tail[-1];
    assert(tail[-1] != indirect);
    assert((bytes & (intptr_t)(sizeof(MCode)-1u)) == 0);
    assert(tail[-2] == add_fixed);
    assert(tail[-1] == (A64I_B |
	   A64F_S26(bytes/(intptr_t)sizeof(MCode))));
  }

  assert(exittab != NULL && gates != NULL);
  assert(!trace_exittab_ismcode(T));
  assert(trace_exittab_nslots_acq(T) == 2);
  fallback = exitstub_trace_fallback_addr_(gates);
  {
    intptr_t k64ofs =
      (intptr_t)((char *)&J->k64[LJ_K64_VM_EXIT_HANDLER] -
		 (char *)&J2GG(J)->g);
    assert(fallback[0] == A64I_BTI_J);
    assert(k64ofs >= 0 && (k64ofs & 7) == 0 &&
	   (k64ofs >> 3) < 4096);
    assert(fallback[1] ==
	   (A64I_LDRx | A64F_D(RID_LR) | A64F_N(RID_GL) |
	    A64F_U12((uint32_t)(k64ofs >> 3))));
    assert(fallback[2] == (A64I_BLR_AUTH | A64F_N(RID_LR)));
    assert(fallback[3] ==
	   (A64I_MOVZw | A64F_D(RID_X0) | A64F_U16(1)));
  }
  for (i = 0; i < trace_exittab_nslots_acq(T); i++) {
    MCode *gate = exitstub_trace_addr_(gates, (ExitNo)i);
    uint64_t literal = 0;
    memcpy(&literal, &gate[6], sizeof(literal));
    assert(gate[0] ==
	   (A64I_MOVZw | A64F_D(RID_LR) | A64F_U16((uint32_t)i)));
    assert(gate[1] ==
	   (A64I_STRx | A64F_D(RID_LR) | A64F_N(RID_SP)));
    assert(gate[2] ==
	   (A64I_LDRLx | A64F_D(RID_LR) | A64F_S19(4)));
    assert(gate[3] ==
	   (A64I_LDARx | A64F_D(RID_LR) | A64F_N(RID_LR)));
    assert(gate[4] == (A64I_BR_G_AUTH | A64F_N(RID_LR)));
    assert(gate[5] == A64I_NOP);
    assert(literal == (uint64_t)(uintptr_t)(void *)&exittab[i]);
    assert(trace_exittarget_arm64_acq(T, (ExitNo)i) == fallback);
  }
}

static GCtrace *expect_published_true(lua_State *L, GCproto *pt,
	BCIns startins)
{
  jit_State *J = L2J(L);
  GCtrace *T = traceref_safe(J, 1);
  const BCIns *bc = proto_bc(pt);
  BCIns live;
  TraceNo traceno;
  uint32_t flags;

  assert(trace_runnable_acq(T, 1));
  assert(trace_traceno_acq(T) == 1);
  assert(trace_root_acq(T) == 0);
  assert(trace_link_acq(T) == 0);
  assert(trace_linktype_acq(T) == LJ_TRLINK_RETURN);
  assert(trace_nchild_acq(T) == 0);
  assert(trace_nextside_acq(T) == 0);
  assert(trace_startpt_acq(T) == pt);
  assert(trace_startpc_acq(T) == &bc[0]);
  assert(trace_startins_acq(T) == startins);
  live = (BCIns)la_load32_acq((const uint32_t *)&bc[0]);
  assert(live == BCINS_AD(BC_JFUNCF, bc_a(startins), 1));
  assert(proto_jit_startins_acq(pt, &bc[0]) == startins);

  flags = trace_arm64_admission_acq(T);
  assert(flags == TRACE_ARM64_TRUE_FUNCF_ADMITTED);
  assert((flags & (TRACE_ARM64_INT_LOOP_ADMITTED |
	 TRACE_ARM64_INT_FORL_ADMITTED)) == 0);
  assert(trace_mcode_acq(T) != NULL);
  assert(trace_szmcode_acq(T) > 0);
  assert(trace_mcloop_acq(T) == 0);
  assert(trace_spadjust_acq(T) == 0);
  assert(trace_topslot_acq(T) == (MSize)pt->framesize);
  expect_exact_ir(T);
  expect_exact_snapshots(T, pt);
  expect_funcf_mcode_tail(J, T);

  for (traceno = 2; (MSize)traceno < trace_sizetrace_acq(J); traceno++)
    assert(!trace_runnable_acq(traceref_safe(J, traceno), traceno));
  return T;
}

static GCtrace *hotcall_until_published(lua_State *L, const char *name)
{
  jit_State *J = L2J(L);
  unsigned i;
  for (i = 0; i < 256; i++) {
    /* Zero supplied arguments makes both fixed parameters genuinely missing
    ** on the C-driven hotcall which eventually starts the recorder. */
    call_expect_true(L, name, 0);
    if (trace_runnable_acq(traceref_safe(J, 1), 1))
      return traceref_safe(J, 1);
  }
  assert(!"fixed true FUNCF root did not publish");
  return NULL;
}

static void expect_native_jfuncf_boundary(lua_State *L,
	uint32_t publishes)
{
  TGState *tg = L->tg_hint;
  assert(tg != NULL);
  assert(lj_trace_test_root_entry_startins_calls() == 0);
  assert(lj_trace_test_root_entry_publishes() == publishes);
  assert(lj_trace_test_root_entry_cleanups() == 0);
  assert(lj_trace_test_exit_calls() == 0);
  assert(lj_tg_load_jit_base(tg) == NULL);
}

static void expect_native_jfuncf_calls(lua_State *L, const char *name)
{
  lj_trace_test_root_entry_reset();
  lj_trace_test_reset_exit_stats();
  call_expect_true(L, name, 0);  /* Both fixed parameters missing. */
  expect_native_jfuncf_boundary(L, 1);
  call_expect_true(L, name, 1);  /* One fixed parameter missing. */
  expect_native_jfuncf_boundary(L, 2);
  call_expect_true(L, name, 2);  /* No fixed parameter missing. */
  expect_native_jfuncf_boundary(L, 3);
  call_expect_true(L, name, 3);  /* One extra argument is ignored. */
  expect_native_jfuncf_boundary(L, 4);
}

static void test_funcf_entry_view_preflight(GCtrace *T, GCproto *pt)
{
  LJArm64PostRAView view;
  BCIns live = (BCIns)la_load32_acq(
	(const uint32_t *)&proto_bc(pt)[0]);

  assert(!lj_asm_arm64_postra_funcf_entry_admit(NULL, live, NULL));
  memset(&view, 0, sizeof(view));
  view.snap = trace_snap_acq(T);
  view.snapmap = trace_snapmap_acq(T);
  view.proto_bc = proto_bc(pt);
  view.proto = pt;
  view.nins = trace_nins_acq(T);
  view.nk = trace_nk_acq(T);
  view.nsnap = trace_nsnap_acq(T);
  view.nsnapmap = trace_nsnapmap_acq(T);
  view.spadjust = trace_spadjust_acq(T);
  view.proto_sizebc = pt->sizebc;
  view.root_topslot = trace_topslot_acq(T);
  view.startins = trace_startins_acq(T);
  view.base_delta = 0;
  assert(view.ir == NULL);
  assert(!lj_asm_arm64_postra_funcf_entry_admit(&view, live, NULL));
}

static LJTraceRootEntry invoke_funcf_entry_helper_top(lua_State *L,
	GCfunc *fn, GCtrace *T, int stale_top, int bad_frame_top)
{
  TGState *tg = L2TG(L);
  TValue saved_func;
  TValue *saved_top = L->top;
  TValue *frame_top = L->base + funcproto(fn)->framesize;
  int32_t saved_vmstate = lj_tg_vmstate_load_acq(tg);
  lua_State *saved_tmpbuf_L = sbufL(&tg->tmpbuf);
  const BCIns *pc = trace_startpc_acq(T);
  BCIns live = (BCIns)la_load32_acq((const uint32_t *)pc);
  LJTraceRootEntry entry;

  copyTV(L, &saved_func, L->base-2);
  setfuncV(L, L->base-2, fn);
  assert(curr_func(L) == fn);
  if (stale_top)
    L->top = L->base - 1;
  if (bad_frame_top)
    frame_top--;
  lj_tg_vmstate_store_rel(tg, (int32_t)~LJ_VMST_INTERP);
  entry = lj_trace_enter_root(L2J(L), pc, trace_traceno_acq(T),
	L, L->base, live, frame_top, 0);
  if (entry.trace != NULL) {
    assert(entry.trace == T && entry.target != NULL);
    assert((uintptr_t)lj_ptr_strip(entry.target) ==
	   (uintptr_t)(void *)trace_mcode_acq(T));
    assert(lj_tg_load_jit_base(tg) == L->base);
    lj_tg_store_jit_base(tg, NULL);
  }
  assert(lj_tg_load_jit_base(tg) == NULL);
  setsbufL(&tg->tmpbuf, saved_tmpbuf_L);
  lj_tg_vmstate_store_rel(tg, saved_vmstate);
  L->top = saved_top;
  copyTV(L, L->base-2, &saved_func);
  return entry;
}

static LJTraceRootEntry invoke_funcf_entry_helper(lua_State *L, GCfunc *fn,
	GCtrace *T)
{
  return invoke_funcf_entry_helper_top(L, fn, T, 0, 0);
}

static void test_funcf_stale_top_geometry(lua_State *L, GCfunc *fn,
	GCtrace *T)
{
  LJTraceRootEntry entry;
  lj_trace_test_root_entry_reset();
  entry = invoke_funcf_entry_helper_top(L, fn, T, 1, 0);
  assert(entry.trace == T && entry.target != NULL);
  assert(lj_trace_test_root_entry_publishes() == 1);
  assert(lj_trace_test_root_entry_cleanups() == 0);

  lj_trace_test_root_entry_reset();
  entry = invoke_funcf_entry_helper_top(L, fn, T, 1, 1);
  assert(entry.trace == NULL && entry.target == NULL);
  assert(lj_trace_test_root_entry_publishes() == 0);
  assert(lj_trace_test_root_entry_cleanups() == 0);
}

static void expect_funcf_entry_reject(lua_State *L, GCfunc *fn, GCtrace *T)
{
  LJTraceRootEntry entry;
  lj_trace_test_root_entry_reset();
  entry = invoke_funcf_entry_helper(L, fn, T);
  assert(entry.trace == NULL && entry.target == NULL);
  assert(lj_trace_test_root_entry_publishes() == 1);
  assert(lj_trace_test_root_entry_cleanups() == 1);
  assert(lj_trace_test_root_entry_startins_calls() == 0);
}

static void test_funcf_body_certificate(lua_State *L, GCfunc *fn, GCtrace *T)
{
  LJArm64RootCertificate saved = T->arm64_root_cert;
  MSize nentrybc = T->arm64_nentrybc;
  BCIns *copy = (BCIns *)saved.entrybc;
  BCIns word;
  assert(nentrybc == funcproto(fn)->sizebc-1u && nentrybc != 0);
  assert(saved.nentrybc == nentrybc && copy != NULL);
  T->arm64_nentrybc = UINT32_MAX;
  expect_funcf_entry_reject(L, fn, T);
  T->arm64_nentrybc = nentrybc;
  T->arm64_root_cert.nentrybc = nentrybc-1u;
  expect_funcf_entry_reject(L, fn, T);
  T->arm64_root_cert = saved;
  T->arm64_root_cert.entrybc = copy+1;
  expect_funcf_entry_reject(L, fn, T);
  T->arm64_root_cert = saved;
  word = copy[0];
  copy[0] ^= (BCIns)1u << 16;
  expect_funcf_entry_reject(L, fn, T);
  copy[0] = word;
  assert(invoke_funcf_entry_helper(L, fn, T).trace == T);
}

static void test_funcf_metadata_certificate(lua_State *L, GCfunc *fn,
	GCtrace *T)
{
#ifdef LUA_USE_ASSERT
  IRIns *ir = trace_ir_acq(T);
#endif
  uint32_t admission = trace_arm64_admission_acq(T);
  LJTraceRootEntry entry;

  lj_trace_test_root_entry_reset();
  entry = invoke_funcf_entry_helper(L, fn, T);
  assert(entry.trace == T && entry.target != NULL);
  assert(lj_trace_test_root_entry_publishes() == 1);
  assert(lj_trace_test_root_entry_cleanups() == 0);

  trace_link_rel(T, 1);
  expect_funcf_entry_reject(L, fn, T);
  trace_link_rel(T, 0);

  T->linktype = LJ_TRLINK_LOOP;
  expect_funcf_entry_reject(L, fn, T);
  T->linktype = LJ_TRLINK_RETURN;

  T->mcloop = sizeof(MCode);
  expect_funcf_entry_reject(L, fn, T);
  T->mcloop = 0;

  T->spadjust = 16;
  expect_funcf_entry_reject(L, fn, T);
  T->spadjust = 0;

  T->nchild = 1;
  expect_funcf_entry_reject(L, fn, T);
  T->nchild = 0;

  trace_nextside_rel(T, 1);
  expect_funcf_entry_reject(L, fn, T);
  trace_nextside_rel(T, 0);

  trace_arm64_admission_rel(T, TRACE_ARM64_TRUE_FUNCF_ADMITTED |
		TRACE_ARM64_INT_LOOP_ADMITTED);
  expect_funcf_entry_reject(L, fn, T);
  trace_arm64_admission_rel(T, 0);
  expect_funcf_entry_reject(L, fn, T);
  trace_arm64_admission_rel(T, admission);

#ifdef LUA_USE_ASSERT
  /* Illegal IR writes are audited only in the assertion profile. The release
  ** contract checks the immutable publication tuple and mutable bytecode. */
  ir[FUNCF_R_SUFFIX].s = SPS_FIRST;
  expect_funcf_entry_reject(L, fn, T);
  ir[FUNCF_R_SUFFIX].s = SPS_NONE;
#endif

  lj_trace_test_root_entry_reset();
  entry = invoke_funcf_entry_helper(L, fn, T);
  assert(entry.trace == T && entry.target != NULL);
  assert(lj_trace_test_root_entry_publishes() == 1);
  assert(lj_trace_test_root_entry_cleanups() == 0);
}

static void wait_for_entry_pause(uint32_t stage, uint32_t *saw_pause)
{
  uint32_t i;
  for (i = 0; i < 10000000u; i++) {
    if (lj_trace_test_root_entry_paused() == stage) {
      la_store32_rel(saw_pause, 1);
      return;
    }
    (void)lj_thr_retry_yield(NULL);
  }
  assert(!"ARM64 JFUNCF helper did not reach requested pause");
}

static void *mutate_funcf_word(void *arg)
{
  FuncfWordRace *race = (FuncfWordRace *)arg;
  wait_for_entry_pause(LJ_TRACE_ROOT_ENTRY_PAUSE_POSTMETADATA,
	&race->saw_pause);
  bc_publish(race->word, race->replacement);
  lj_trace_test_root_entry_release();
  la_store32_rel(&race->worker_done, 1);
  return NULL;
}

static void test_funcf_generation_race(lua_State *L, GCfunc *fn, GCtrace *T,
	BCIns *word, BCIns replacement)
{
  FuncfWordRace race;
  BCIns original = (BCIns)la_load32_acq((const uint32_t *)word);
  LJTraceRootEntry entry;
  pthread_t worker;

  memset(&race, 0, sizeof(race));
  race.word = word;
  race.replacement = replacement;
  lj_trace_test_root_entry_reset();
  lj_trace_test_root_entry_pause(LJ_TRACE_ROOT_ENTRY_PAUSE_POSTMETADATA);
  assert(pthread_create(&worker, NULL, mutate_funcf_word, &race) == 0);
  entry = invoke_funcf_entry_helper(L, fn, T);
  assert(entry.trace == NULL && entry.target == NULL);
  assert(pthread_join(worker, NULL) == 0);
  assert(la_load32_acq(&race.saw_pause) == 1);
  assert(la_load32_acq(&race.worker_done) == 1);
  assert((BCIns)la_load32_acq((const uint32_t *)word) == replacement);
  assert(lj_trace_test_root_entry_publishes() == 1);
  assert(lj_trace_test_root_entry_cleanups() == 1);
  assert(lj_trace_test_root_entry_startins_calls() == 0);
  assert(lj_tg_load_jit_base(L2TG(L)) == NULL);
  bc_publish(word, original);
}

static void *publish_funcf_profile(void *arg)
{
  FuncfProfileRace *race = (FuncfProfileRace *)arg;
  wait_for_entry_pause(LJ_TRACE_ROOT_ENTRY_PAUSE_POSTADMISSION,
	&race->saw_pause);
  la_store32_rel(&race->saw_jit_base,
	lj_tg_load_jit_base(race->tg) != NULL);
  lj_tg_profile_request_rel(race->tg, 1);
  lj_trace_test_root_entry_release();
  la_store32_rel(&race->worker_done, 1);
  return NULL;
}

static void clear_funcf_stopreq(TGState *tg)
{
  (void)lj_tg_flags_and_rlx(tg,
	(uint8_t)~(TGF_STOPREQ|TGF_STOPREQ_FRESH));
}

static void *publish_funcf_stopreq(void *arg)
{
  FuncfStopRace *race = (FuncfStopRace *)arg;
  wait_for_entry_pause(LJ_TRACE_ROOT_ENTRY_PAUSE_POSTADMISSION,
	&race->saw_pause);
  assert(gc2_hs_epoch_acq(race->g) == race->epoch);
  assert(lj_tg_hs_epoch_ack_acq(race->tg) == race->epoch);
  assert(gc2_hs_pending_acq(race->g) == 0);
  assert(lj_tg_reqmask_acq(race->tg) == 0);
  assert(lj_tg_poll_acq(race->tg) == 0);
  assert(lj_tg_profile_request_acq(race->tg) == 0);
  la_store32_rel(&race->saw_jit_base,
	lj_tg_load_jit_base(race->tg) != NULL);
  assert(la_load32_acq(&race->saw_jit_base) == 1);
  gc2_hs_actions_rel(race->g, LJ_GC2_HS_STOPREQ);
  gc2_hs_pending_rel(race->g, 1);
  gc2_hs_epoch_rel(race->g, race->epoch+1u);
  lj_tg_reqmask_rel(race->tg, LJ_GC2_HS_STOPREQ);
  lj_tg_poll_rel(race->tg, 1);
  lj_trace_test_root_entry_release();
  la_store32_rel(&race->worker_done, 1);
  return NULL;
}

static void test_funcf_native_xpoll(lua_State *L, const char *name,
	GCtrace *T)
{
  TGState *tg = L2TG(L);
  global_State *g = G(L);
  FuncfProfileRace race;
  pthread_t worker;
  TValue *saved_base = L->base;
  void *saved_cframe = L->cframe;
  int saved_top = lua_gettop(L);
  int32_t saved_vmstate = lj_tg_vmstate_load_acq(tg);
  uint64_t saved_epoch = gc2_hs_epoch_acq(g);

  memset(&race, 0, sizeof(race));
  race.tg = tg;
  assert(lj_tg_profile_request_acq(tg) == 0);
  assert(lj_tg_poll_acq(tg) == 0);
  assert(lj_tg_reqmask_acq(tg) == 0);
  assert(lj_tg_in_native_acq(tg) == 0);
  lj_trace_test_root_entry_reset();
  lj_trace_test_reset_exit_stats();
  lj_trace_test_root_entry_pause(LJ_TRACE_ROOT_ENTRY_PAUSE_POSTADMISSION);
  assert(pthread_create(&worker, NULL, publish_funcf_profile, &race) == 0);
  call_expect_true(L, name, 0);
  assert(pthread_join(worker, NULL) == 0);
  assert(la_load32_acq(&race.saw_pause) == 1);
  assert(la_load32_acq(&race.saw_jit_base) == 1);
  assert(la_load32_acq(&race.worker_done) == 1);
  assert(lj_trace_test_root_entry_publishes() == 1);
  assert(lj_trace_test_root_entry_cleanups() == 0);
  assert(lj_trace_test_root_entry_startins_calls() == 0);
  assert(lj_trace_test_exit_calls() == 1);
  assert(lj_trace_test_first_exit_parent() == 1);
  assert(lj_trace_test_first_exitno() == 1);
  assert(lj_trace_test_last_exit_parent() == 1);
  assert(lj_trace_test_last_exitno() == 1);
  assert(lj_tg_profile_request_acq(tg) == 0);
  assert(lj_tg_poll_acq(tg) == 0);
  assert(lj_tg_reqmask_acq(tg) == 0);
  assert(lj_tg_in_native_acq(tg) == 0);
  assert(lj_tg_load_jit_base(tg) == NULL);
  assert(gc2_hs_epoch_acq(g) == saved_epoch);
  assert(lj_tg_vmstate_load_acq(tg) == saved_vmstate);
  assert(L->base == saved_base);
  assert(L->cframe == saved_cframe);
  assert(lua_gettop(L) == saved_top);
  assert(trace_runnable_acq(T, 1));
}

static void test_funcf_native_stopreq(lua_State *L, const char *name,
	GCtrace *T)
{
  TGState *tg = L2TG(L);
  global_State *g = G(L);
  FuncfStopRace race;
  pthread_t worker;
  TValue *saved_base = L->base;
  void *saved_cframe = L->cframe;
  int saved_top = lua_gettop(L);
  int32_t saved_vmstate = lj_tg_vmstate_load_acq(tg);
  uint64_t saved_epoch = gc2_hs_epoch_acq(g);
  int status;

  memset(&race, 0, sizeof(race));
  race.g = g;
  race.tg = tg;
  race.epoch = saved_epoch;
  clear_funcf_stopreq(tg);
  assert(lj_tg_hs_epoch_ack_acq(tg) == saved_epoch);
  assert(gc2_hs_leader_acq(g) == 0);
  assert(gc2_hs_pending_acq(g) == 0);
  assert(lj_tg_reqmask_acq(tg) == 0);
  assert(lj_tg_poll_acq(tg) == 0);
  assert(lj_tg_profile_request_acq(tg) == 0);
  lj_trace_test_root_entry_reset();
  lj_trace_test_reset_exit_stats();
  lj_trace_test_root_entry_pause(LJ_TRACE_ROOT_ENTRY_PAUSE_POSTADMISSION);
  assert(pthread_create(&worker, NULL, publish_funcf_stopreq, &race) == 0);
  lua_getglobal(L, name);
  assert(lua_isfunction(L, -1));
  status = lua_pcall(L, 0, 1, 0);
  assert(pthread_join(worker, NULL) == 0);
  assert(status == LUA_ERRRUN);
  assert(lua_isstring(L, -1));
  assert(strstr(lua_tostring(L, -1),
	"thread interrupted: VM shutdown") != NULL);
  lua_pop(L, 1);

  assert(la_load32_acq(&race.saw_pause) == 1);
  assert(la_load32_acq(&race.saw_jit_base) == 1);
  assert(la_load32_acq(&race.worker_done) == 1);
  assert(lj_trace_test_root_entry_publishes() == 1);
  assert(lj_trace_test_root_entry_cleanups() == 0);
  assert(lj_trace_test_root_entry_startins_calls() == 0);
  assert(lj_trace_test_exit_calls() == 1);
  assert(lj_trace_test_first_exit_parent() == 1);
  assert(lj_trace_test_first_exitno() == 1);
  assert(lj_trace_test_last_exit_parent() == 1);
  assert(lj_trace_test_last_exitno() == 1);
  assert(gc2_hs_actions_acq(g) == LJ_GC2_HS_STOPREQ);
  assert(gc2_hs_epoch_acq(g) == saved_epoch+1u);
  assert(lj_tg_hs_epoch_ack_acq(tg) == saved_epoch+1u);
  assert(gc2_hs_leader_acq(g) == 0);
  assert(gc2_hs_pending_acq(g) == 0);
  assert(lj_tg_reqmask_acq(tg) == 0);
  assert(lj_tg_poll_acq(tg) == 0);
  assert(lj_tg_profile_request_acq(tg) == 0);
  assert((lj_tg_flags_acq(tg) & TGF_STOPREQ) != 0);
  assert((lj_tg_flags_acq(tg) & TGF_STOPREQ_FRESH) == 0);
  assert(lj_tg_in_native_acq(tg) == 0);
  assert(lj_tg_load_jit_base(tg) == NULL);
  assert(lj_tg_vmstate_load_acq(tg) == saved_vmstate);
  assert(L->base == saved_base);
  assert(L->cframe == saved_cframe);
  assert(lua_gettop(L) == saved_top);
  assert(trace_runnable_acq(T, 1));
  clear_funcf_stopreq(tg);
  assert((lj_tg_flags_acq(tg) &
	(TGF_STOPREQ|TGF_STOPREQ_FRESH)) == 0);
}

static void run_positive(void)
{
  lua_State *L = luaL_newstate();
  jit_State *J;
  GCfunc *fn;
  GCproto *pt;
  GCtrace *T;
  const BCIns *startpc;
  BCIns startins;
  assert(L != NULL);
  luaL_openlibs(L);
  run_lua(L,
    "jit.flush(); jit.on()\n"
    "jit.opt.start('hotloop=1','hotexit=1','maxtrace=4')\n"
    "function __arm64_funcf_true(a, b) return true end\n");
  J = L2J(L);
  fn = global_lfunc(L, "__arm64_funcf_true");
  pt = global_proto(L, "__arm64_funcf_true");
  expect_exact_true_bytecode(pt, &startins);
  startpc = proto_bc(pt);
  assert(!trace_runnable_acq(traceref_safe(J, 1), 1));

  T = hotcall_until_published(L, "__arm64_funcf_true");
  assert(T == expect_published_true(L, pt, startins));
  test_funcf_entry_view_preflight(T, pt);
  expect_native_jfuncf_calls(L, "__arm64_funcf_true");
  test_funcf_stale_top_geometry(L, fn, T);
  test_funcf_metadata_certificate(L, fn, T);
  test_funcf_body_certificate(L, fn, T);
  test_funcf_generation_race(L, fn, T, (BCIns *)&proto_bc(pt)[0],
	BCINS_AD(BC_JFUNCF, (BCReg)(bc_a(startins)+1u), 1));
  test_funcf_generation_race(L, fn, T, (BCIns *)&proto_bc(pt)[1],
	BCINS_AD(BC_KPRI, (BCReg)(pt->framesize-1u), 1));
  test_funcf_generation_race(L, fn, T, (BCIns *)&proto_bc(pt)[2],
	BCINS_AD(BC_RET0, (BCReg)(pt->framesize-1u), 1));
  test_funcf_native_xpoll(L, "__arm64_funcf_true", T);
  assert(T == expect_published_true(L, pt, startins));
  test_funcf_native_stopreq(L, "__arm64_funcf_true", T);
  assert(T == expect_published_true(L, pt, startins));
  expect_native_jfuncf_calls(L, "__arm64_funcf_true");

  /* jit.flush restores bytecode/slots; resetting the public hotloop parameter
  ** publishes a fresh owner-TG hotcount generation for deterministic reuse. */
  run_lua(L, "jit.flush(); jit.opt.start('hotloop=1')\n");
  assert((BCIns)la_load32_acq((const uint32_t *)startpc) == startins);
  assert(proto_jit_startins_acq(pt, startpc) == startins);
  assert(!trace_runnable_acq(traceref_safe(J, 1), 1));
  assert(lj_tg_load_jit_base(L->tg_hint) == NULL);

  /* Full flush returns trace number one to the allocator. Republish the same
  ** immutable generation and re-prove native JFUNCF entry. */
  T = hotcall_until_published(L, "__arm64_funcf_true");
  assert(trace_traceno_acq(T) == 1);
  assert(trace_startpc_acq(T) == startpc);
  assert(T == expect_published_true(L, pt, startins));
  expect_native_jfuncf_calls(L, "__arm64_funcf_true");
  lua_close(L);
}

/* A disabled unsupported FUNCF still enters through its hot opcode once.
** Force that exact hashed bucket to underflow, then verify the lazy NOJIT
** patch prevents every later call from generating another hot event. */
static void test_disabled_unsupported_funcf_hotpatch(void)
{
  const char *name = "__arm64_disabled_unsupported";
  lua_State *L = luaL_newstate();
  jit_State *J;
  GCproto *pt;
  const BCIns *bc;
  uint32_t bucket;
  HotCount after_patch;
  unsigned i;
  assert(L != NULL);
  luaL_openlibs(L);
  run_lua(L,
    "collectgarbage('collect'); collectgarbage('stop'); "
    "jit.flush(); jit.on(); jit.opt.start('hotloop=1')\n"
    "function __arm64_disabled_unsupported(a,b) return a==b end\n"
    "jit.off(__arm64_disabled_unsupported,true)\n");
  J = L2J(L);
  pt = global_proto(L, name);
  bc = proto_bc(pt);
  assert(bc_op((BCIns)la_load32_acq((const uint32_t *)&bc[0])) == BC_FUNCF);
  assert(proto_jit_disabled_acq(pt));
  bucket = (u32ptr(bc+1) >> 2) & (HOTCOUNT_SIZE-1u);
  assert(hotcount_setl(G(L), L, bc+1, 1));

  lua_getglobal(L, name);
  lua_pushinteger(L, 7);
  lua_pushinteger(L, 7);
  assert(lua_pcall(L, 2, 1, 0) == LUA_OK);
  assert(lua_toboolean(L, -1));
  lua_pop(L, 1);
  assert(bc_op((BCIns)la_load32_acq((const uint32_t *)&bc[0])) == BC_FUNCF);
  assert(L2TG(L)->hotcount[bucket] == 0);
  lua_getglobal(L, name);
  lua_pushinteger(L, 7);
  lua_pushinteger(L, 7);
  assert(lua_pcall(L, 2, 1, 0) == LUA_OK);
  assert(lua_toboolean(L, -1));
  lua_pop(L, 1);
  if (bc_op((BCIns)la_load32_acq((const uint32_t *)&bc[0])) != BC_IFUNCF)
    fprintf(stderr, "NOJIT TEST op=%u flags=%x slot=%u counter=%u phase=%u state=%u token=%u\n",
            (unsigned)bc_op((BCIns)la_load32_acq((const uint32_t *)&bc[0])),
            (unsigned)pt->flags, bucket, (unsigned)L2TG(L)->hotcount[bucket],
            (unsigned)gc2_phase_acq(G(L)),
            (unsigned)lj_trace_state_load(J), (unsigned)jit_token_acq(G(L)));
  assert(bc_op((BCIns)la_load32_acq((const uint32_t *)&bc[0])) == BC_IFUNCF);
  assert((proto_jit_control_acq(pt) & PROTO_ILOOP) != 0);
  after_patch = L2TG(L)->hotcount[bucket];
  for (i = 0; i < 8; i++) {
    lua_getglobal(L, name);
    lua_pushinteger(L, (lua_Integer)i);
    lua_pushinteger(L, (lua_Integer)i);
    assert(lua_pcall(L, 2, 1, 0) == LUA_OK);
    assert(lua_toboolean(L, -1));
    lua_pop(L, 1);
  }
  assert(L2TG(L)->hotcount[bucket] == after_patch);
  assert(!trace_runnable_acq(traceref_safe(J, 1), 1));
  lua_close(L);
}

typedef enum NegativeKind {
  NEG_FALSE,
  NEG_NIL,
  NEG_NUMBER,
  NEG_NONTRIVIAL
} NegativeKind;

static void call_negative(lua_State *L, const char *name, NegativeKind kind)
{
  int status;
  int nargs = kind == NEG_NONTRIVIAL ? 2 : 0;
  int top = lua_gettop(L);
  void *cframe = L->cframe;
  lua_getglobal(L, name);
  if (kind == NEG_NONTRIVIAL) {
    lua_pushinteger(L, 17);
    lua_pushinteger(L, 17);
  }
  status = lua_pcall(L, nargs, 1, 0);
  if (status != LUA_OK) {
    fprintf(stderr, "ARM64 FUNCF negative call failed: %s\n",
	    lua_tostring(L, -1));
    assert(status == LUA_OK);
  }
  switch (kind) {
  case NEG_FALSE:
    assert(lua_isboolean(L, -1) && lua_toboolean(L, -1) == 0);
    break;
  case NEG_NIL:
    assert(lua_isnil(L, -1));
    break;
  case NEG_NUMBER:
    assert(lua_isnumber(L, -1) && lua_tointeger(L, -1) == 42);
    break;
  case NEG_NONTRIVIAL:
    assert(lua_isboolean(L, -1) && lua_toboolean(L, -1) != 0);
    break;
  }
  lua_pop(L, 1);
  assert(lua_gettop(L) == top);
  assert(L->cframe == cframe);
}

static void run_rejection(const char *name, const char *definition,
	NegativeKind kind)
{
  lua_State *L = luaL_newstate();
  jit_State *J;
  GCproto *pt;
  unsigned i;
  assert(L != NULL);
  luaL_openlibs(L);
  run_lua(L,
    "jit.flush(); jit.on()\n"
    "jit.opt.start('hotloop=1','hotexit=1','maxtrace=4')\n");
  run_lua(L, definition);
  J = L2J(L);
  pt = global_proto(L, name);
  assert(!is_exact_true_bytecode(pt));
  lj_trace_test_root_entry_reset();
  lj_trace_test_reset_exit_stats();
  for (i = 0; i < 256; i++)
    call_negative(L, name, kind);
  assert(!trace_runnable_acq(traceref_safe(J, 1), 1));
  assert(bc_op((BCIns)la_load32_acq(
	(const uint32_t *)proto_bc(pt))) != BC_JFUNCF);
  assert(lj_trace_test_root_entry_publishes() == 0);
  assert(lj_trace_test_root_entry_cleanups() == 0);
  assert(lj_trace_test_exit_calls() == 0);
  assert(lj_tg_load_jit_base(L->tg_hint) == NULL);
  lua_close(L);
}

static void run_rejections(void)
{
  run_rejection("__arm64_funcf_nontrivial",
    "function __arm64_funcf_nontrivial(a, b) return a == b end\n",
    NEG_NONTRIVIAL);
}

static void call_scalar_value(lua_State *L, const char *name,
	 lua_Number a, lua_Number b, int nargs, int expected_type,
	 lua_Number expected_number, int expected_boolean)
{
  int status;
  lua_getglobal(L, name);
  if (nargs > 0) lua_pushnumber(L, a);
  if (nargs > 1) lua_pushnumber(L, b);
  status = lua_pcall(L, nargs, 1, 0);
  if (status != LUA_OK) {
    fprintf(stderr, "ARM64 FUNCF value call failed: %s\n",
	    lua_tostring(L, -1));
    assert(status == LUA_OK);
  }
  assert(lua_type(L, -1) == expected_type);
  if (expected_type == LUA_TNUMBER)
    assert(lua_tonumber(L, -1) == expected_number);
  else if (expected_type == LUA_TBOOLEAN)
    assert(lua_toboolean(L, -1) == expected_boolean);
  lua_pop(L, 1);
}

static void run_value_native(const char *name, const char *definition,
	 lua_Number a, lua_Number b, int nargs, int expected_type,
	 lua_Number expected_number, int expected_boolean)
{
  lua_State *L = luaL_newstate();
  jit_State *J;
  GCproto *pt;
  GCtrace *T = NULL;
  unsigned i;
  assert(L != NULL);
  luaL_openlibs(L);
  run_lua(L,
    "collectgarbage('stop'); jit.flush(); jit.on()\n"
    "jit.opt.start('hotloop=1','hotexit=1','maxtrace=4')\n");
  run_lua(L, definition);
  J = L2J(L);
  pt = global_proto(L, name);
  for (i = 0; i < 256; i++) {
    lua_Number av = expected_number == -1 ? a+i : a;
    lua_Number bv = expected_number == -1 ? b+i : b;
    lua_Number want = expected_number == -1 ? bv : expected_number;
    call_scalar_value(L, name, av, bv, nargs, expected_type,
	      want, expected_boolean);
    if (trace_runnable_acq(traceref_safe(J, 1), 1)) {
      T = traceref_safe(J, 1);
      break;
    }
  }
  if (T == NULL || trace_startins_acq(T) == 0)
    fprintf(stderr, "FUNCF value did not publish: %s\n", name);
  assert(T != NULL && trace_startins_acq(T) != 0);
  assert(bc_op(trace_startins_acq(T)) == BC_FUNCF);
  assert(bc_op((BCIns)la_load32_acq(
	(const uint32_t *)proto_bc(pt))) == BC_JFUNCF);
  assert(trace_arm64_admission_acq(T) == TRACE_ARM64_TRUE_FUNCF_ADMITTED);
  lj_trace_test_root_entry_reset();
  if (expected_number == -1)
    call_scalar_value(L, name, a+256, b+256, nargs, expected_type,
	      b+256, expected_boolean);
  else
    call_scalar_value(L, name, a, b, nargs, expected_type,
	      expected_number, expected_boolean);
  assert(lj_trace_test_root_entry_publishes() == 1);
  assert(lj_trace_test_root_entry_cleanups() == 0);
  assert(lj_trace_test_exit_calls() == 0);
  lua_close(L);
}

static void call_scalar_number(lua_State *L, const char *name,
	 lua_Number a, lua_Number b, int nargs, lua_Number want)
{
  int status;
  lua_getglobal(L, name);
  lua_pushnumber(L, a);
  if (nargs == 2) lua_pushnumber(L, b);
  status = lua_pcall(L, nargs, 1, 0);
  if (status != LUA_OK) {
    fprintf(stderr, "ARM64 FUNCF scalar call failed: %s\n",
	    lua_tostring(L, -1));
    assert(status == LUA_OK);
  }
  assert(lua_isnumber(L, -1));
  assert(lua_tonumber(L, -1) == want);
  lua_pop(L, 1);
}

static void call_scalar_type_exit(lua_State *L, const char *name)
{
  int status;
  lua_getglobal(L, name);
  lua_pushstring(L, "not-a-number");
  status = lua_pcall(L, 1, 1, 0);
  assert(status != LUA_OK);
  lua_pop(L, 1);
}

static void run_scalar_native(const char *name, const char *definition,
	 lua_Number a, lua_Number b, int nargs, lua_Number want)
{
  lua_State *L = luaL_newstate();
  jit_State *J;
  GCproto *pt;
  GCtrace *T = NULL;
  unsigned i;
  assert(L != NULL);
  luaL_openlibs(L);
  run_lua(L,
    "collectgarbage('stop'); jit.flush(); jit.on()\n"
    "jit.opt.start('hotloop=1','hotexit=1','maxtrace=4')\n");
  run_lua(L,
	"local threading=require('threading'); "
	"_G.__funcf_ready=threading.channel(1); "
	"_G.__funcf_stop=threading.channel(1); "
	"_G.__funcf_peer=assert(threading.spawn(function(ready,stop) "
	"assert(ready:send(true,5)); "
	"assert(select(2,stop:recv(60))); return true end,"
	"__funcf_ready,__funcf_stop)); "
	"assert(select(2,__funcf_ready:recv(5)))\n");
  run_lua(L, definition);
  J = L2J(L);
  pt = global_proto(L, name);
  for (i = 0; i < 256; i++) {
    call_scalar_number(L, name, a, b, nargs, want);
    if (trace_runnable_acq(traceref_safe(J, 1), 1)) {
      T = traceref_safe(J, 1);
      break;
    }
  }
  if (T == NULL || trace_startins_acq(T) == 0)
	fprintf(stderr, "FUNCF scalar did not publish: %s\n", name);
  assert(T != NULL && trace_startins_acq(T) != 0);
  assert(bc_op(trace_startins_acq(T)) == BC_FUNCF);
  assert(bc_op((BCIns)la_load32_acq(
	(const uint32_t *)proto_bc(pt))) == BC_JFUNCF);
  assert(trace_arm64_admission_acq(T) == TRACE_ARM64_TRUE_FUNCF_ADMITTED);
  {
    LJArm64PostRAView view;
    IRIns *ir = trace_ir_acq(T);
    IRRef ref, load = 0;
    BCIns live = (BCIns)la_load32_acq(
	(const uint32_t *)proto_bc(pt));
    memset(&view, 0, sizeof(view));
    view.ir = ir;
    view.owner = T;
    view.snap = trace_snap_acq(T);
    view.snapmap = trace_snapmap_acq(T);
    view.proto_bc = proto_bc(pt);
    view.proto = pt;
    view.nins = trace_nins_acq(T);
    view.nk = trace_nk_acq(T);
    view.nsnap = trace_nsnap_acq(T);
    view.nsnapmap = trace_nsnapmap_acq(T);
    view.spadjust = trace_spadjust_acq(T);
    view.proto_sizebc = pt->sizebc;
    view.proto_numparams = pt->numparams;
    view.root_topslot = trace_topslot_acq(T);
    view.startins = trace_startins_acq(T);
    view.base_delta = 0;
    assert(lj_asm_arm64_postra_funcf_entry_admit(&view, live, NULL));
    for (ref = REF_FIRST; ref < view.nins; ref++) {
      if (ir_load_acq(&ir[ref]).o == IR_SLOAD) {
	load = ref;
	break;
      }
    }
    assert(load != 0);
    ir[load].op1++;
    assert(!lj_asm_arm64_postra_funcf_entry_admit(&view, live, NULL));
    ir[load].op1--;
    assert(lj_asm_arm64_postra_funcf_entry_admit(&view, live, NULL));
    if (strcmp(name, "__arm64_funcf_add") == 0) {
      {
      SnapShot snapshots[8];
      SnapEntry entries[1024];
      LJArm64PostRAView forged = view;
      IRRef arg = 0, result = 0, binary = 0;
      RegSP saved;
      MSize i, last, ofs, nent, insert;
      assert(view.nsnap <= sizeof(snapshots)/sizeof(snapshots[0]));
      assert(view.nsnapmap < sizeof(entries)/sizeof(entries[0]));
      memcpy(snapshots, view.snap, view.nsnap*sizeof(SnapShot));
      memcpy(entries, view.snapmap, view.nsnapmap*sizeof(SnapEntry));
      last = view.nsnap-1u;
      ofs = snap_mapofs_acq(&snapshots[last]);
      nent = snap_nent_acq(&snapshots[last]);
      for (i = 0; i < nent; i++) {
	IRRef value = snap_ref(entries[ofs+i]);
	if (!irref_isk(value) && result == 0) result = value;
      }
      for (ref = REF_FIRST; ref < view.nins; ref++) {
	IRIns src = ir_load_acq(&ir[ref]);
	if (src.o == IR_SLOAD && irt_type(src.t) == IRT_NUM &&
	    src.prev != ir[result].prev && arg == 0)
	  arg = ref;
	if ((src.o == IR_ADD || src.o == IR_SUB || src.o == IR_MUL ||
	     src.o == IR_DIV) && src.op1 != src.op2)
	  binary = ref;
      }
      assert(result != 0 && arg != 0 && result != arg && binary != 0);
      insert = ofs;
      for (i = 0; i < nent; i++) {
	BCReg slot = snap_slot(entries[ofs+i]);
	assert(slot != (BCReg)ir[arg].op1);
	if (slot > (BCReg)ir[arg].op1) break;
	insert++;
      }
      memmove(&entries[insert+1u], &entries[insert],
	(view.nsnapmap-insert)*sizeof(SnapEntry));
      entries[insert] = SNAP((BCReg)ir[arg].op1, 0, arg);
      snapshots[last].nent++;
      forged.snap = snapshots;
      forged.snapmap = entries;
      forged.nsnapmap++;
      assert(lj_asm_arm64_postra_funcf_entry_admit(&forged, live, NULL));
      saved = ir[result].prev;
      ir[result].prev = ir[arg].prev;
      assert(!lj_asm_arm64_postra_funcf_entry_admit(&forged, live, NULL));
      ir[result].prev = saved;
      assert(lj_asm_arm64_postra_funcf_entry_admit(&forged, live, NULL));
	/* Inputs are simultaneously live at the instruction even if one is not
	** in a later snapshot. Distinct SSA operands cannot share one location. */
	{
	  IRRef left = ir[binary].op1, right = ir[binary].op2;
	  RegSP rightloc = ir[right].prev;
	  assert(left < view.nins && right < view.nins && left != right);
	  ir[right].prev = ir[left].prev;
	  assert(!lj_asm_arm64_postra_funcf_entry_admit(&view, live, NULL));
	  ir[right].prev = rightloc;
	  assert(lj_asm_arm64_postra_funcf_entry_admit(&view, live, NULL));
	}
      }
    }
    if (strcmp(name, "__arm64_funcf_live_interference") == 0) {
	IRRef mul = 0, live_ref = 0;
	Reg saved_reg;
	assert(lj_asm_arm64_postra_funcf_entry_admit(&view, live, NULL));
	for (ref = REF_FIRST; ref < view.nins && mul == 0; ref++) {
	  IRIns ins = ir_load_acq(&ir[ref]);
	  IRRef candidates[2], c;
	  if (ins.o != IR_MUL) continue;
	  candidates[0] = ins.op1;
	  candidates[1] = ins.op2;
	  for (c = 0; c < 2; c++) {
	    IRRef user;
	    if (candidates[c] < REF_FIRST || candidates[c] >= ref) continue;
	    for (user = ref+1u; user < view.nins; user++) {
	      IRIns next = ir_load_acq(&ir[user]);
	      if ((next.o == IR_ADDOV || next.o == IR_ADD || next.o == IR_SUB ||
		   next.o == IR_MUL || next.o == IR_DIV) &&
		  (next.op1 == candidates[c] || next.op2 == candidates[c])) {
		mul = ref;
		live_ref = candidates[c];
		break;
	      }
	    }
	    if (mul != 0) break;
	  }
	}
	assert(mul != 0 && live_ref != 0 && mul < view.nins && live_ref < mul);
	saved_reg = ir[mul].r;
	assert(saved_reg != ir[live_ref].r);
	/* The intermediate x remains live after y=x*a. An allocator mutation
	** that puts y over x would corrupt the later x+y, even if no snapshot
	** simultaneously names both values. */
	assert(lj_asm_arm64_postra_funcf_entry_admit(&view, live, NULL));
	ir[mul].r = ir[live_ref].r;
	assert(!lj_asm_arm64_postra_funcf_entry_admit(&view, live, NULL));
	ir[mul].r = saved_reg;
	assert(lj_asm_arm64_postra_funcf_entry_admit(&view, live, NULL));
    }
    if (strcmp(name, "__arm64_funcf_immediate") == 0) {
	LJArm64IRReject reject;
	GCtrace semantic = *T;
	jit_State proofJ = *J;
	IRRef semantic_nins, kref, literalop = 0, literalref = 0;
	IRRef operand, saved_operand;
	uint64_t saved_bits;
	BCIns liveins;
	assert(lj_asm_arm64_postra_funcf_entry_admit(
	  &view, live, &semantic_nins));
	assert(view.nk > 0);
	semantic.ir = ir;
	semantic.nins = semantic_nins;
	proofJ.parent = 0;
	proofJ.exitno = 0;
	proofJ.loopref = 0;
	proofJ.pt = pt;
	proofJ.startpc = trace_startpc_acq(T);
	proofJ.baseslot = 1u+LJ_FR2;
	proofJ.framedepth = 0;
	proofJ.retdepth = 0;
	liveins = (BCIns)la_load32_acq((const uint32_t *)proto_bc(pt));
	la_store32_rel((uint32_t *)(void *)proto_bc(pt), trace_startins_acq(T));
	assert(lj_asm_arm64_ir_admit(&proofJ, &semantic, &reject));
	for (kref = view.nk; kref < REF_TRUE; kref++)
	  if (ir_load_acq(&ir[kref]).o == IR_KNUM) break;
	assert(kref+1u < REF_TRUE);
	for (ref = REF_FIRST; ref < semantic_nins; ref++) {
	  IRIns ins = ir_load_acq(&ir[ref]);
	  if (ins.op1 == kref || ins.op2 == kref) {
	    literalop = ref;
	    literalref = ins.op1 == kref ? ins.op1 : ins.op2;
	    operand = ins.op1 == kref ? 1u : 2u;
	    break;
	  }
	}
	assert(literalop != 0 && literalref == kref);
	saved_bits = ir_knum(&ir[kref])->u64;
	ir_knum(&ir[kref])->u64 ^= 1u;
	assert(!lj_asm_arm64_ir_admit(&proofJ, &semantic, &reject));
	ir_knum(&ir[kref])->u64 = saved_bits;
	saved_operand = operand == 1u ? ir[ literalop ].op1 : ir[literalop].op2;
	if (operand == 1u) ir[literalop].op1 = (IRRef1)(kref+1u);
	else ir[literalop].op2 = (IRRef1)(kref+1u);
	assert(!lj_asm_arm64_ir_admit(&proofJ, &semantic, &reject));
	if (operand == 1u) ir[literalop].op1 = (IRRef1)REF_BASE;
	else ir[literalop].op2 = (IRRef1)REF_BASE;
	assert(!lj_asm_arm64_ir_admit(&proofJ, &semantic, &reject));
	if (operand == 1u) ir[literalop].op1 = (IRRef1)(view.nk-1u);
	else ir[literalop].op2 = (IRRef1)(view.nk-1u);
	assert(!lj_asm_arm64_ir_admit(&proofJ, &semantic, &reject));
	if (operand == 1u) ir[literalop].op1 = (IRRef1)REF_TRUE;
	else ir[literalop].op2 = (IRRef1)REF_TRUE;
	assert(!lj_asm_arm64_ir_admit(&proofJ, &semantic, &reject));
	if (operand == 1u) ir[literalop].op1 = (IRRef1)saved_operand;
	else ir[literalop].op2 = (IRRef1)saved_operand;
	la_store32_rel((uint32_t *)(void *)proto_bc(pt),
		trace_startins_acq(T));
	assert(lj_asm_arm64_ir_admit(&proofJ, &semantic, &reject));
	la_store32_rel((uint32_t *)(void *)proto_bc(pt), liveins);
	ir_knum(&ir[kref])->u64 ^= 1u;
	assert(!lj_asm_arm64_postra_funcf_entry_admit(&view, live, NULL));
	ir_knum(&ir[kref])->u64 = saved_bits;
	if (operand == 1u) ir[literalop].op1 = (IRRef1)(kref+1u);
	else ir[literalop].op2 = (IRRef1)(kref+1u);
	assert(!lj_asm_arm64_postra_funcf_entry_admit(&view, live, NULL));
	if (operand == 1u) ir[literalop].op1 = (IRRef1)REF_BASE;
	else ir[literalop].op2 = (IRRef1)REF_BASE;
	assert(!lj_asm_arm64_postra_funcf_entry_admit(&view, live, NULL));
	if (operand == 1u) ir[literalop].op1 = (IRRef1)(view.nk-1u);
	else ir[literalop].op2 = (IRRef1)(view.nk-1u);
	assert(!lj_asm_arm64_postra_funcf_entry_admit(&view, live, NULL));
	if (operand == 1u) ir[literalop].op1 = (IRRef1)REF_TRUE;
	else ir[literalop].op2 = (IRRef1)REF_TRUE;
	assert(!lj_asm_arm64_postra_funcf_entry_admit(&view, live, NULL));
	if (operand == 1u) ir[literalop].op1 = (IRRef1)saved_operand;
	else ir[literalop].op2 = (IRRef1)saved_operand;
	assert(lj_asm_arm64_postra_funcf_entry_admit(&view, live, NULL));
    }
  }
  lj_trace_test_reset_exit_stats();
  lj_trace_test_root_entry_reset();
  call_scalar_number(L, name, a, b, nargs, want);
  assert(lj_trace_test_root_entry_publishes() == 1);
  assert(lj_trace_test_root_entry_cleanups() == 0);
  assert(lj_trace_test_exit_calls() == 0);
  if (strcmp(name, "__arm64_funcf_immediate") == 0) {
	lua_gc(L, LUA_GCCOLLECT, 0);
	assert(trace_runnable_acq(traceref_safe(J, 1), 1));
	lj_trace_test_root_entry_reset();
	call_scalar_number(L, name, a, b, nargs, want);
	assert(lj_trace_test_root_entry_publishes() == 1);
	lj_trace_test_reset_exit_stats();
	call_scalar_type_exit(L, name);
	assert(lj_trace_test_exit_calls() >= 1);
  }

  run_lua(L,
	"assert(__funcf_stop:send(true,5)); "
	"local joined,result=__funcf_peer:join(5); "
	"assert(joined and result)\n");
  lua_close(L);
}

static lua_Number call_integer_add(lua_State *L, const char *name,
	 lua_Integer a, lua_Integer b)
{
  int status;
  lua_getglobal(L, name);
  lua_pushinteger(L, a);
  lua_pushinteger(L, b);
  status = lua_pcall(L, 2, 1, 0);
  if (status != LUA_OK) {
    fprintf(stderr, "ARM64 FUNCF integer call failed: %s\n",
	    lua_tostring(L, -1));
    assert(status == LUA_OK);
  }
  assert(lua_isnumber(L, -1));
  {
    lua_Number result = lua_tonumber(L, -1);
    lua_pop(L, 1);
    return result;
  }
}

static void run_integer_addov_native(void)
{
  const char *name = "__arm64_funcf_addov";
  lua_State *L = luaL_newstate();
  jit_State *J;
  GCtrace *T = NULL;
  IRRef ref;
  unsigned i;
  int saw_addov = 0;
  assert(L != NULL);
  luaL_openlibs(L);
  run_lua(L,
    "collectgarbage('stop'); jit.flush(); jit.on()\n"
    "jit.opt.start('hotloop=1','hotexit=1','maxtrace=4')\n"
    "function __arm64_funcf_addov(a,b) return a+b end\n");
  J = L2J(L);
  for (i = 0; i < 256; i++) {
    assert(call_integer_add(L, name, 100+i, 200+i) == 300+2*i);
    if (trace_runnable_acq(traceref_safe(J, 1), 1)) {
      T = traceref_safe(J, 1);
      break;
    }
  }
  assert(T != NULL && bc_op(trace_startins_acq(T)) == BC_FUNCF);
  for (ref = REF_FIRST; ref < trace_nins_acq(T); ref++)
    if (ir_load_acq(&trace_ir_acq(T)[ref]).o == IR_ADDOV)
      saw_addov = 1;
  assert(saw_addov);
  lj_trace_test_root_entry_reset();
  lj_trace_test_reset_exit_stats();
  assert(call_integer_add(L, name, 2000, 3000) == 5000);
  assert(lj_trace_test_root_entry_publishes() == 1);
  assert(lj_trace_test_exit_calls() == 0);
  assert(call_integer_add(L, name, 2147483647, 1) == 2147483648.0);
  assert(lj_trace_test_root_entry_publishes() == 2);
  assert(lj_trace_test_exit_calls() >= 1);
  lua_close(L);
}

static void run_scalar_positives(void)
{
  run_value_native("__arm64_funcf_false",
	"function __arm64_funcf_false(a,b) return false end\n",
	0, 0, 0, LUA_TBOOLEAN, 0, 0);
  run_value_native("__arm64_funcf_nil",
	"function __arm64_funcf_nil(a,b) return nil end\n",
	0, 0, 0, LUA_TNIL, 0, 0);
  run_value_native("__arm64_funcf_number",
	"function __arm64_funcf_number(a,b) return 42 end\n",
	0, 0, 0, LUA_TNUMBER, 42, 0);
  run_value_native("__arm64_funcf_argument",
	"function __arm64_funcf_argument(a,b) return b end\n",
	0, 0, 2, LUA_TNUMBER, -1, 0);
  run_scalar_native("__arm64_funcf_add",
	"function __arm64_funcf_add(a, b) return a+b end\n",
	10.5, 2.25, 2, 12.75);
  run_scalar_native("__arm64_funcf_sub",
	"function __arm64_funcf_sub(a, b) return a-b end\n",
	10.5, 2.25, 2, 8.25);
  run_scalar_native("__arm64_funcf_mul",
	"function __arm64_funcf_mul(a, b) return a*b end\n",
	10.5, 2.25, 2, 23.625);
  run_scalar_native("__arm64_funcf_div",
	"function __arm64_funcf_div(a, b) return a/b end\n",
	10.5, 2.5, 2, 4.2);
  run_scalar_native("__arm64_funcf_multi",
	"function __arm64_funcf_multi(a,b) local x=a+b; local y=x*a; return y-b end\n",
	3, 2, 2, 13);
  run_scalar_native("__arm64_funcf_live_interference",
	"function __arm64_funcf_live_interference(a,b) local x=a+b; local y=x*a; return x+y end\n",
	3, 2, 2, 20);
  run_scalar_native("__arm64_funcf_immediate",
	"function __arm64_funcf_immediate(x) return x*.5+1.25 end\n",
	11.5, 0, 1, 7.0);
  run_scalar_native("__arm64_funcf_integer_knum",
	"function __arm64_funcf_integer_knum(x) return x*.5+1 end\n",
	11.5, 0, 1, 6.75);
  run_scalar_native("__arm64_funcf_addvn",
	"function __arm64_funcf_addvn(x) return x+1.25 end\n",
	11.5, 0, 1, 12.75);
  run_scalar_native("__arm64_funcf_subvn",
	"function __arm64_funcf_subvn(x) return x-1.25 end\n",
	11.5, 0, 1, 10.25);
  run_scalar_native("__arm64_funcf_subnv",
	"function __arm64_funcf_subnv(x) return 1.25-x end\n",
	11.5, 0, 1, -10.25);
  run_scalar_native("__arm64_funcf_divvn",
	"function __arm64_funcf_divvn(x) return x/1.25 end\n",
	11.5, 0, 1, 9.2);
  run_scalar_native("__arm64_funcf_divnv",
	"function __arm64_funcf_divnv(x) return 1.25/x end\n",
	11.5, 0, 1, 1.25/11.5);
  run_scalar_native("__arm64_funcf_addnv",
	"function __arm64_funcf_addnv(x) return 1.25+x end\n",
	11.5, 0, 1, 12.75);
  run_integer_addov_native();
}

int main(int argc, char **argv)
{
  assert(argc == 2);
  assert(strcmp(argv[1], "default") == 0 ||
	 strcmp(argv[1], "randomized") == 0);
  test_disabled_unsupported_funcf_hotpatch();
  run_positive();
  run_scalar_positives();
  run_rejections();
  puts("arm64_jit_funcf_record OK: scalar FUNCF values published and entered natively");
  return 0;
}

#else

int main(void)
{
  puts("arm64_jit_funcf_record SKIP: requires experimental macOS ARM64 JIT");
  return 0;
}

#endif
