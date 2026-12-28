/* Native terminal Lua return restoration and independent admission checks. */
#include <stdio.h>
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__)) && \
    defined(LUAJIT_MT_ARM64_BOOTSTRAP) && \
    defined(LUAJIT_MT_ARM64_JIT_EXPERIMENTAL) && defined(LJ_TRACE_TEST_HELPERS)
#include <assert.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#include "lj_asm.h"
#include "lj_bc.h"
#include "lj_ir.h"
#include "lj_jit.h"
#include "lj_obj.h"
#include "lj_snap.h"
#include "lj_target.h"
#include "lj_tg.h"
#include "lj_thr.h"
#include "lj_trace.h"
#include "../lib/lua_fixture_helpers.h"

typedef struct ReturnCase {
  const char *name, *params, *body, *args;
  unsigned captured;
} ReturnCase;

static const char *active_name;
static unsigned cases_run, native_runs, terminal_exits, same_trace_reuses;
static int return_is_sequential(const char *name);
static unsigned gc_reuses, primitive_mismatches;

static GCfunc *global_function(lua_State *L, const char *name)
{
  GCfunc *fn;
  lua_getglobal(L, name);
  assert(tvisfunc(L->top-1));
  fn = funcV(L->top-1);
  assert(isluafunc(fn));
  lua_pop(L, 1);
  return fn;
}

static const BCIns *only_call(GCproto *pt)
{
  const BCIns *call = NULL, *bc = proto_bc(pt);
  for (MSize p = 1; p < pt->sizebc; p++) {
    if (bc_op((BCIns)la_load32_acq((const uint32_t *)&bc[p])) == BC_CALL) {
      assert(call == NULL); call = &bc[p];
    }
  }
  assert(call); return call;
}

static uint64_t snapshot_footer(const GCtrace *T, SnapNo s)
{
  const SnapShot *snap = &T->snap[s];
  uint64_t footer;
  memcpy(&footer, &T->snapmap[snap->mapofs+snap->nent], sizeof(footer));
  return footer;
}

static GCtrace *root_trace(lua_State *L)
{
  GCproto *pt = funcproto(global_function(L, "leaf_run"));
  for (MSize p = 1; p < pt->sizebc; p++) {
    BCIns bc = (BCIns)la_load32_acq((const uint32_t *)&proto_bc(pt)[p]);
    if (bc_op(bc) == BC_JFORL) {
      TraceNo no = bc_d(bc);
      GCtrace *T = traceref_safe(L2J(L), no);
      if (T && trace_runnable_acq(T, no) && !T->root &&
          trace_startpt_acq(T) == pt && T->linktype == LJ_TRLINK_LOOP &&
          T->link == no) return T;
    }
  }
  return NULL;
}

/* Keep the oracle result on the Lua stack while the candidate runs, including
** GC objects. A C-local TValue would not itself be an enumerated root. */
static void invoke(lua_State *L, const char *run, const char *leaf,
                   lua_Integer first, lua_Integer last)
{
  void *cframe = L->cframe;
  ptrdiff_t base = L->base-tvref(L->stack), top = L->top-tvref(L->stack);
  lua_getglobal(L, run); lua_getglobal(L, leaf);
  lua_pushinteger(L, first); lua_pushinteger(L, last);
  lua_getglobal(L, "arg_payload");
  ljt_lua_pcall(L, 4, 1, active_name);
  assert(L->base-tvref(L->stack) == base && L->top-tvref(L->stack) == top+1 &&
         L->cframe == cframe && lj_tg_load_jit_base(L2TG(L)) == NULL &&
         !lj_tg_in_native_acq(L2TG(L)));
}

typedef struct OldTagChange {
  TGState *tg;
  GCfunc *leaf;
  BCReg local;
  IRType type;
  uint32_t changed;
} OldTagChange;

/* A controlled old-tag mismatch uses the existing one-shot entry pause.
** The owner is stopped after admission and before generated code runs.
** Publish only a primitive replacement, with no new GC pointer or code write. */
static void *change_old_tag(void *opaque)
{
  OldTagChange *change = (OldTagChange *)opaque;
  TValue *base, fn, old, replacement;
  unsigned attempt;
  for (attempt = 0; attempt < 10000000u; attempt++) {
    if (lj_trace_test_root_entry_paused() ==
        LJ_TRACE_ROOT_ENTRY_PAUSE_POSTADMISSION) break;
    (void)lj_thr_retry_yield(NULL);
  }
  assert(attempt < 10000000u);
  base = lj_tg_load_jit_base(change->tg);
  assert(base);
  fn.u64 = tv_rawload_acq(&base[0]);
  old.u64 = tv_rawload_acq(&base[change->local]);
  if (!tvisfunc(&fn) || funcV(&fn) != change->leaf) {
    TValue frame;
    frame.u64 = tv_rawload_acq(&base[-1-LJ_FR2]);
    fprintf(stderr, "old-tag pause case=%s base[0]=%016llx expected=%p "
            "frame=%016llx\n", active_name, (unsigned long long)fn.u64,
            (void *)change->leaf, (unsigned long long)frame.u64);
  }
  assert(tvisfunc(&fn) && funcV(&fn) == change->leaf);
  assert(itype2irt(&old) == change->type);
  if (tvisnil(&old)) setboolV(&replacement, 0);
  else setnilV(&replacement);
  assert(itype2irt(&replacement) != change->type);
  tv_rawstore_rel(&base[change->local], replacement.u64);
  la_store32_rel(&change->changed, 1);
  lj_trace_test_root_entry_release();
  return NULL;
}

static SnapNo terminal_snapshot(GCtrace *T, GCproto *leaf)
{
  for (SnapNo s = 0; s < T->nsnap; s++) {
    uint64_t footer = snapshot_footer(T, s);
    IRRef r = T->snap[s].ref;
    const BCIns *pc = (const BCIns *)(uintptr_t)(footer>>8);
    if ((uint8_t)footer && (uintptr_t)pc >= (uintptr_t)proto_bc(leaf) &&
        (uintptr_t)pc < (uintptr_t)(proto_bc(leaf)+leaf->sizebc) &&
        bc_op((BCIns)la_load32_acq((const uint32_t *)pc)) == BC_RET1 &&
        T->ir[r].o == IR_SLOAD && irt_isguard(T->ir[r].t)) return s;
  }
  abort();
}

static void assert_terminal(lua_State *L, GCtrace *T, SnapNo expected)
{
  GCfunc *fn = global_function(L, "leaf_candidate");
  GCproto *leaf = funcproto(fn), *root = trace_startpt_acq(T);
  const BCIns *call = only_call(root), *ret;
  ExitNo exit = lj_trace_test_first_exitno();
  const SnapShot *snap;
  uint64_t footer;
  MSize frame, base;
  unsigned found_fn = 0, found_link = 0, found_value = 0;
  assert(exit == expected && exit < T->nsnap);
  snap = &T->snap[exit]; footer = snapshot_footer(T, exit);
  ret = (const BCIns *)(uintptr_t)(footer>>8);
  base = (uint8_t)footer+2u; frame = base-1u;
  assert((uint8_t)footer && (uintptr_t)ret >= (uintptr_t)proto_bc(leaf) &&
         (uintptr_t)ret < (uintptr_t)(proto_bc(leaf)+leaf->sizebc) &&
         bc_op((BCIns)la_load32_acq((const uint32_t *)ret)) == BC_RET1 &&
         bc_d((BCIns)la_load32_acq((const uint32_t *)ret)) == 2 &&
         base == 2u+2u*LJ_FR2+bc_a(*call));
  for (MSize i = 0; i < snap->nent; i++) {
    SnapEntry entry = T->snapmap[snap->mapofs+i];
    IRRef r = snap_ref(entry);
    if (snap_slot(entry) == frame) {
      assert((entry & 0x00ff0000u) == SNAP_FRAME &&
             T->ir[r].o == IR_KNUM &&
             T->ir[r+1u].tv.u64 == (uint64_t)(uintptr_t)(call+1));
      found_link++;
    }
    if (snap_slot(entry) == base-2u) {
      assert(!(entry & 0x00ff0000u) && T->ir[r].o == IR_KGC &&
             ir_kgc_acq(&T->ir[r]) == obj2gco(fn));
      found_fn++;
    }
    if (snap_slot(entry) == base+bc_a((BCIns)la_load32_acq((const uint32_t *)ret))) {
      assert(!(entry & 0x00ff0000u) &&
             irt_type(T->ir[r].t) != IRT_P32 &&
             irt_type(T->ir[r].t) != IRT_PGC);
      found_value++;
    }
  }
  assert(found_fn == 1 && found_link == 1 && found_value == 1);
}

static void assert_branch_exit(lua_State *L, GCtrace *T)
{
  GCfunc *fn = global_function(L, "leaf_candidate");
  GCproto *leaf = funcproto(fn);
  const BCIns *bc = proto_bc(leaf), *branch = NULL;
  ExitNo exit = lj_trace_test_first_exitno();
  uint64_t footer;
  BCIns cmp, jump;
  MSize cold;
  assert(exit < T->nsnap);
  footer = snapshot_footer(T, exit);
  {
    const BCIns *coldpc = (const BCIns *)(uintptr_t)(footer>>8);
    IRIns guard = T->ir[T->snap[exit].ref];
    unsigned matches = 0;
    for (MSize p = 1; p+2u < leaf->sizebc; p++) {
      IROp op, candidate[2];
      unsigned i;
      int cond;
      cmp = (BCIns)la_load32_acq((const uint32_t *)&bc[p]);
      if (bc_op(cmp) < BC_ISLT || bc_op(cmp) > BC_ISGT) continue;
      jump = (BCIns)la_load32_acq((const uint32_t *)&bc[p+1u]);
      if (bc_op(jump) != BC_JMP) continue;
      op = (IROp)((int)bc_op(cmp)-(int)BC_ISLT+(int)IR_LT);
      if (irt_type(guard.t) == IRT_NUM && (op & 1)) op = (IROp)(op^4);
      candidate[0] = op;
      candidate[1] = (IROp)(op^(irt_type(guard.t) == IRT_NUM ? 5 : 1));
      for (i = 0; i < 2; i++)
        if (guard.o == candidate[i] || guard.o == (IROp)(candidate[i]^3)) {
          cond = ((int)bc_op(cmp) ^ (int)candidate[i]) & 1;
          cold = cond ? (MSize)((ptrdiff_t)(p+2u)+bc_j(jump)) : p+2u;
          if (coldpc == &bc[cold]) {
            branch = &bc[p]; matches++;
          }
        }
    }
    assert(matches == 1u && branch && (uint8_t)footer &&
           cold < leaf->sizebc-1u);
  }
  assert(T->ir[T->snap[exit].ref].o >= IR_LT &&
         T->ir[T->snap[exit].ref].o <= IR_UGT &&
         irt_isguard(T->ir[T->snap[exit].ref].t));
  assert(root_trace(L) == T && trace_runnable_acq(T, T->traceno) &&
         !trace_nchild_acq(T) && !trace_nextside_acq(T));
}

static void checked(lua_State *L, GCtrace *T, int force,
                    lua_Integer first, lua_Integer last)
{
  pthread_t worker;
  OldTagChange change = {0};
  SnapNo terminal = 0;
  int early_branch = strcmp(active_name, "comparison-early-return") == 0 ||
    return_is_sequential(active_name);
  invoke(L, "leaf_oracle_run", "leaf_oracle", first, last);
  if (T) {
    lj_trace_test_root_entry_reset(); lj_trace_test_reset_exit_stats();
    if (force && !early_branch) {
      GCfunc *fn = global_function(L, "leaf_candidate");
      const BCIns *call = only_call(trace_startpt_acq(T));
      terminal = terminal_snapshot(T, funcproto(fn));
      IRIns check = T->ir[T->snap[terminal].ref];
      assert(bc_op(call[1]) == BC_CSET && bc_d(call[1]) == bc_a(*call) &&
             bc_a(call[1]) < bc_a(*call) &&
             check.op1 == 1u+LJ_FR2+bc_a(call[1]) &&
             check.op2 == IRSLOAD_TYPECHECK);
      change.tg = L2TG(L); change.leaf = fn; change.local = bc_a(call[1]);
      change.type = irt_type(check.t);
      lj_trace_test_root_entry_pause_trace(
        LJ_TRACE_ROOT_ENTRY_PAUSE_POSTADMISSION, T->traceno);
      assert(pthread_create(&worker, NULL, change_old_tag, &change) == 0);
    }
  }
  invoke(L, "leaf_run", "leaf_candidate", first, last);
  assert(lua_rawequal(L, -1, -2)); lua_pop(L, 2);
  if (!T) return;
  if (force && !early_branch) {
    assert(pthread_join(worker, NULL) == 0 && la_load32_acq(&change.changed));
    assert(!lj_trace_test_root_entry_paused());
    assert_terminal(L, T, terminal);
    primitive_mismatches++; terminal_exits++;
  } else same_trace_reuses++;
  assert(root_trace(L) == T && trace_runnable_acq(T, T->traceno) &&
         lj_trace_test_root_entry_successes() > 0 &&
         lj_trace_test_exit_calls() > 0 &&
         lj_trace_test_first_exit_parent() == T->traceno &&
         !trace_nchild_acq(T) && !trace_nextside_acq(T));
  native_runs++;
}

static void install_case(lua_State *L, const ReturnCase *shape)
{
  char source[4096], runner[1024];
  active_name = shape->name;
  snprintf(runner, sizeof(runner),
    "return function(fn,first,last,payload) local value=%s; %s "
    "for i=first,last do value=fn(%s) end; return value end",
    !strcmp(shape->name, "comparison-early-return") ? "0" : "nil",
    shape->captured ? "local capture=function() return value end;" : "",
    shape->args);
  snprintf(source, sizeof(source),
    "leaf_candidate=assert(loadstring('return function(%s) %s end',"
      "'@return-candidate-%s'))(); "
    "leaf_oracle=assert(loadstring('return function(%s) %s end',"
      "'@return-oracle-%s'))(); "
    "leaf_run=assert(loadstring('%s','@return-run-%s'))(); "
    "leaf_oracle_run=assert(loadstring('%s','@return-oracle-run-%s'))(); "
    "jit.off(leaf_oracle,true); jit.off(leaf_oracle_run,true); "
    "jit.flush(); jit.on(); jit.opt.start('hotloop=1','hotexit=1000','maxtrace=64')",
    shape->params,shape->body,shape->name,shape->params,shape->body,shape->name,
    runner,shape->name,runner,shape->name);
  ljt_lua_dostring(L, source);
}

typedef struct ReturnFixture {
  GCtrace *live, copy;
  GCproto *root, *leafpt;
  GCfunc *leaf;
  IRIns *ir;
  SnapShot *snap;
  SnapEntry *map;
  jit_State *J;
  LJArm64PostRAView view;
  IRRef n, kfunc, loopref;
  SnapNo child;
  BCReg childbase, result_slot;
} ReturnFixture;

static unsigned ret_semantic_bad, ret_postra_bad, ret_alias_bad;
static unsigned ret_terminal_maps, ret_join_maps, ret_sequential_maps;
static unsigned ret_next_map_bad;
static unsigned ret_callmap_guards, ret_join_semantic_bad, ret_join_postra_bad;
/* Every semantic mutation must run in both passes; allocation conflicts
** and the guarded loop-increment mutation belong to the allocated pass. */
static unsigned ret_mutation_count[26][2];
static unsigned branch_mutation_count[20][2];
static unsigned join_mutation_count[13][2];
static int join_snapshot_test;

enum {
  RET_NEG_SWAP = 0,
  RET_NEG_OMIT,
  RET_NEG_NORESTORE,
  RET_NEG_A,
  RET_NEG_D,
  RET_NEG_PC,
  RET_NEG_CSET_SRC,
  RET_NEG_CSET_DST,
  RET_NEG_CALL_A,
  RET_NEG_SLOAD_SLOT,
  RET_NEG_SLOAD_MODE,
  RET_NEG_SLOAD_TYPE,
  RET_NEG_NSLOTS,
  RET_NEG_TOPSLOT,
  RET_NEG_NEXT_PC,
  RET_NEG_DEAD_NONNUM,
  RET_NEG_DCE_GUARD,
  RET_NEG_NEXT_OMIT,
  RET_NEG_UNKNOWN_RETURN,
  RET_NEG_KPRI_SWAP,
  RET_NEG_KPRI_RANGE,
  RET_NEG_KPRI_ARITH,
  RET_NEG_ALIAS,
  RET_NEG_CALLMAP_GUARD,
  RET_NEG_BRANCH_TARGET,
  RET_NEG_BRANCH_OPERAND,
  RET_NEG_BRANCH_POLARITY,
  RET_NEG_BRANCH_FUTURE_MAPOFS,
  RET_NEG_BRANCH_FUTURE_NENT,
  RET_NEG_BRANCH_OMIT_LIVE,
  RET_NEG_BRANCH_ARM_ARITH,
  RET_NEG_BRANCH_EXTRA_REF,
  RET_NEG_BRANCH_EXTRA_DUP,
  RET_NEG_BRANCH_EXTRA_FRAME,
  RET_NEG_BRANCH_WRONG_LOCAL,
  RET_NEG_BRANCH_WRONG_REF,
  RET_NEG_BRANCH_SOURCE_TYPE,
  RET_NEG_BRANCH_SECOND_OPERAND,
  RET_NEG_BRANCH_NSLOTS_LOW,
  RET_NEG_BRANCH_NSLOTS_HIGH,
  RET_NEG_BRANCH_FINAL_RET_A
};

static GCproto *return_copy_proto(const GCproto *pt)
{
  GCproto *copy = malloc(pt->sizept);
  assert(copy != NULL);
  memcpy(copy, pt, pt->sizept);
  return copy;
}

static MSize return_map_entry(const SnapEntry *map, MSize ofs, MSize nent,
                              BCReg slot)
{
  for (MSize i = 0; i < nent; i++)
    if (snap_slot(map[ofs+i]) == slot) return ofs+i;
  return UINT32_MAX;
}

static void return_remove_entry(ReturnFixture *f, SnapNo sn, MSize entry)
{
  SnapShot *s = &f->snap[sn];
  assert(entry >= s->mapofs && entry < s->mapofs+s->nent);
  memmove(&f->map[entry], &f->map[entry+1u],
          (f->copy.nsnapmap-entry-1u)*sizeof(SnapEntry));
  s->nent--;
  for (SnapNo i = sn+1u; i < f->copy.nsnap; i++) f->snap[i].mapofs--;
  f->copy.nsnapmap--;
  f->view.nsnapmap--;
}

static RegSP return_value_location(const ReturnFixture *f, IRRef ref,
                                   SnapNo snapno)
{
  RegSP rs = f->ir[ref].prev;
  for (IRRef r = f->live->nins; r-- > f->n;)
    if (f->ir[r].o == IR_RENAME && f->ir[r].op1 == ref &&
        f->ir[r].op2 <= snapno) rs = f->ir[r].prev;
  return rs;
}

static void return_reset_fixture(ReturnFixture *f)
{
  GCtrace *T = f->live;
  GCproto *root = trace_startpt_acq(T);
  GCfunc *leaf = ir_kfunc(&T->ir[f->kfunc]);
  GCproto *pt = funcproto(leaf);
  MSize start = proto_bcpos(root, trace_startpc_acq(T));

  memcpy(f->root, root, root->sizept);
  memcpy(f->leafpt, pt, pt->sizept);
  setmref(f->root->jit_startins, proto_bc(f->root)+f->root->sizebc);
  setmref(f->leafpt->jit_startins, proto_bc(f->leafpt)+f->leafpt->sizebc);
  memset(f->leaf, 0, sizeof(*f->leaf));
  memcpy(f->leaf, leaf, sizeLfunc(0));
  setmref(f->leaf->l.pc, proto_bc(f->leafpt));
  memcpy(f->ir+T->nk, T->ir+T->nk,
         (T->nins-T->nk)*sizeof(IRIns));
  ir_kgc_store_rel(&f->ir[f->kfunc], obj2gco(f->leaf));
  memcpy(f->snap, T->snap, T->nsnap*sizeof(SnapShot));
  memcpy(f->map, T->snapmap, T->nsnapmap*sizeof(SnapEntry));
  f->copy = *T;
  f->copy.ir = f->ir; f->copy.snap = f->snap; f->copy.snapmap = f->map;
  trace_startpt_rel(&f->copy, f->root);
  setmref(f->copy.startpc, proto_bc(f->root)+start);
  proto_bc(f->root)[start] = T->startins;
  for (SnapNo s = 0; s < T->nsnap; s++) {
    SnapShot *snap = &f->snap[s];
    uint64_t footer;
    MSize pos;
    memcpy(&footer, &T->snapmap[snap->mapofs+snap->nent], sizeof(footer));
    if ((uint8_t)footer) {
      pos = proto_bcpos(pt, (const BCIns *)(uintptr_t)(footer>>8));
      assert(pos < pt->sizebc);
      footer = (u64ptr(proto_bc(f->leafpt)+pos)<<8)|(uint8_t)footer;
      for (MSize i = 0; i < snap->nent; i++) {
        SnapEntry e = T->snapmap[snap->mapofs+i];
        if (e & SNAP_FRAME) {
          IRRef k = snap_ref(e);
          const BCIns *retpc = (const BCIns *)(uintptr_t)T->ir[k+1u].tv.u64;
          MSize retpos = proto_bcpos(root, retpc);
          assert(T->ir[k].o == IR_KNUM && retpos < root->sizebc);
          f->ir[k+1u].tv.u64 = u64ptr(proto_bc(f->root)+retpos);
        }
      }
    } else {
      pos = proto_bcpos(root, (const BCIns *)(uintptr_t)(footer>>8));
      assert(pos < root->sizebc);
      footer = u64ptr(proto_bc(f->root)+pos)<<8;
    }
    memcpy(&f->map[snap->mapofs+snap->nent], &footer, sizeof(footer));
  }
  memset(f->J, 0, sizeof(*f->J));
  f->J->pt = f->root;
  f->J->startpc = trace_startpc_acq(&f->copy);
  f->J->baseslot = 1u+LJ_FR2;
  for (IRRef r = REF_FIRST; r < f->n; r++)
    if (f->ir[r].o == IR_LOOP) f->loopref = f->J->loopref = r;
  f->view = (LJArm64PostRAView){0};
  f->view.ir = f->ir; f->view.owner = &f->copy;
  f->view.owner_private = 1;
  f->view.snap = f->snap; f->view.snapmap = f->map;
  f->view.proto = f->root; f->view.proto_bc = proto_bc(f->root);
  f->view.startpc = trace_startpc_acq(&f->copy);
  f->view.nins = T->nins; f->view.nk = T->nk;
  f->view.nsnap = T->nsnap; f->view.nsnapmap = T->nsnapmap;
  f->view.spadjust = T->spadjust; f->view.proto_sizebc = f->root->sizebc;
  f->view.proto_numparams = f->root->numparams;
  f->view.root_topslot = T->topslot; f->view.startins = T->startins;
}

static int return_admit(ReturnFixture *f, int postra)
{
  if (postra) return lj_asm_arm64_postra_admit(&f->view, NULL);
  f->copy.nins = f->n;
  return lj_asm_arm64_ir_admit(f->J, &f->copy, NULL);
}

static int return_is_sequential(const char *name)
{
  return strncmp(name, "comparison-sequential-", 22) == 0;
}

static void return_expect_reject(ReturnFixture *f, unsigned id, int postra)
{
  if (return_admit(f, postra)) {
    fprintf(stderr, "return %s mutation=%u snapshot=%u accepted %s\n",
            active_name, id, f->child, postra ? "postRA" : "semantic");
    abort();
  }
  if (id >= RET_NEG_BRANCH_TARGET)
    branch_mutation_count[id-RET_NEG_BRANCH_TARGET][postra]++;
  else
    ret_mutation_count[id][postra]++;
  if (join_snapshot_test && id >= RET_NEG_BRANCH_TARGET &&
      id-RET_NEG_BRANCH_TARGET < 13u) {
    join_mutation_count[id-RET_NEG_BRANCH_TARGET][postra]++;
    if (postra) ret_join_postra_bad++; else ret_join_semantic_bad++;
  }
  if (postra) ret_postra_bad++; else ret_semantic_bad++;
}

static void return_test_negative(ReturnFixture *f, SnapNo s, unsigned id,
                                int postra, unsigned which)
{
  SnapShot *snap;
  uint64_t footer;
  MSize entry, pos;
  BCIns ret;
  return_reset_fixture(f);
  f->child = s;
  assert(return_admit(f, 0) && return_admit(f, 1));
  if (which == RET_NEG_BRANCH_POLARITY) {
    if (postra) return;
    for (IRRef r = REF_FIRST; r < f->n; r++) {
      IRIns *guard = &f->ir[r];
      if (!(guard->t.irt & IRT_GUARD) ||
          (guard->o != IR_LT && guard->o != IR_GE &&
           guard->o != IR_LE && guard->o != IR_GT &&
           guard->o != IR_ULT && guard->o != IR_UGE &&
           guard->o != IR_ULE && guard->o != IR_UGT)) continue;
      guard->o ^= 1;
      if (!return_admit(f, 0) && !return_admit(f, 1)) {
        return_expect_reject(f, id, 0);
        return_expect_reject(f, id, 1);
        return;
      }
      return_reset_fixture(f); f->child = s;
    }
    return;
  }
  if (which == RET_NEG_BRANCH_SECOND_OPERAND) {
    uint64_t edge;
    const BCIns *pc;
    MSize resume, compare = UINT32_MAX;
    if (!return_is_sequential(active_name)) return;
    edge = snapshot_footer(&f->copy, s);
    if (!(uint8_t)edge) return;
    pc = (const BCIns *)(uintptr_t)(edge>>8);
    if ((uintptr_t)pc < (uintptr_t)proto_bc(f->leafpt) ||
        (uintptr_t)pc >= (uintptr_t)(proto_bc(f->leafpt)+f->leafpt->sizebc))
      return;
    resume = proto_bcpos(f->leafpt, pc);
    for (MSize p = 1; p+2u <= resume; p++) {
      BCIns ins = (BCIns)la_load32_acq(
        (const uint32_t *)&proto_bc(f->leafpt)[p]);
      if (bc_op(ins) >= BC_ISLT && bc_op(ins) <= BC_ISGT) compare = p;
    }
    if (compare == UINT32_MAX) return;
    setbc_d(&proto_bc(f->leafpt)[compare],
            bc_a(proto_bc(f->leafpt)[compare]));
    return_expect_reject(f, id, postra);
    return;
  }
  if (which == RET_NEG_BRANCH_FINAL_RET_A) {
    BCIns ret;
    if (!return_is_sequential(active_name)) return;
    ret = (BCIns)la_load32_acq(
      (const uint32_t *)&proto_bc(f->leafpt)[f->leafpt->sizebc-1u]);
    assert(bc_op(ret) == BC_RET1 && bc_a(ret) < f->leafpt->framesize);
    setbc_a(&proto_bc(f->leafpt)[f->leafpt->sizebc-1u],
            f->leafpt->framesize);
    return_expect_reject(f, id, postra);
    return;
  }
  if (which == RET_NEG_BRANCH_NSLOTS_LOW ||
      which == RET_NEG_BRANCH_NSLOTS_HIGH) {
    MSize base;
    if (!return_is_sequential(active_name) &&
        strncmp(active_name, "comparison-", 11) != 0) return;
    footer = snapshot_footer(&f->copy, s);
    snap = &f->snap[s];
    base = (uint8_t)footer+2u;
    if (!(uint8_t)footer || s == 4u || base >= snap->nslots) return;
    if (which == RET_NEG_BRANCH_NSLOTS_LOW) {
      snap->nslots = (uint8_t)base;
    } else {
      MSize malformed = snap->topslot+2u+LJ_FR2;
      if (malformed > UINT8_MAX) return;
      snap->nslots = (uint8_t)malformed;
    }
    return_expect_reject(f, id, postra);
    return;
  }
  if (which == RET_NEG_BRANCH_OMIT_LIVE) {
    MSize cmp = UINT32_MAX, target;
    BCIns jump;
    if (postra || strcmp(active_name, "comparison-arm-liveness")) return;
    for (MSize p = 1; p+2u < f->leafpt->sizebc; p++)
      if (bc_op(proto_bc(f->leafpt)[p]) >= BC_ISLT &&
          bc_op(proto_bc(f->leafpt)[p]) <= BC_ISGT) { cmp = p; break; }
    if (cmp == UINT32_MAX) return;
    jump = (BCIns)la_load32_acq((const uint32_t *)&proto_bc(f->leafpt)[cmp+1u]);
    if (bc_op(jump) != BC_JMP) return;
    target = (MSize)((ptrdiff_t)(cmp+2u)+bc_j(jump));
    for (SnapNo q = 0; q < f->view.nsnap; q++) {
      uint64_t edge;
      ptrdiff_t pos;
      MSize mapped;
      BCReg childbase, local = 0;
      return_reset_fixture(f); f->child = s;
      assert(return_admit(f, 0) && return_admit(f, 1));
      edge = snapshot_footer(&f->copy, q);
      if (!(uint8_t)edge) continue;
      pos = (ptrdiff_t)((const BCIns *)(uintptr_t)(edge>>8)-proto_bc(f->leafpt));
      if (pos != (ptrdiff_t)(cmp+2u) && pos != (ptrdiff_t)target) continue;
      childbase = (BCReg)((uint8_t)edge+2u);
      mapped = return_map_entry(f->map, f->snap[q].mapofs,
                                f->snap[q].nent,
                                (BCReg)(childbase+local));
      if (mapped == UINT32_MAX) continue;
      return_remove_entry(f, q, mapped);
      if (!return_admit(f, 0) && !return_admit(f, 1)) {
        return_expect_reject(f, id, 0);
        return_expect_reject(f, id, 1);
        return;
      }
    }
    return;
  }
  if (which == RET_NEG_BRANCH_ARM_ARITH) {
    IRRef arith = 0;
    MSize childbase, slot;
    BCIns ret;
    if (postra || strcmp(active_name, "comparison-arm-multiop")) return;
    /* Pin the mutation to the actual RET1 local, rather than to whichever
    ** arithmetic opcode happens to be unique in the whole trace. */
    ret = (BCIns)la_load32_acq((const uint32_t *)&proto_bc(f->leafpt)[
      f->leafpt->sizebc-1u]);
    if (bc_op(ret) != BC_RET1) return;
    childbase = (uint8_t)snapshot_footer(&f->copy, s)+2u;
    slot = childbase+bc_a(ret);
    for (MSize i = 0; i < f->snap[s].nent; i++) {
      SnapEntry entry = f->map[f->snap[s].mapofs+i];
      if (snap_slot(entry) == slot) {
        arith = snap_ref(entry);
        break;
      }
    }
    if (!arith || arith >= f->n || f->ir[arith].o != IR_SUBOV ||
        (f->ir[arith].t.irt & ~IRT_ISPHI) != (IRT_INT|IRT_GUARD)) return;
    f->ir[arith].o = IR_ADDOV;
    return_expect_reject(f, id, 0);
    return_expect_reject(f, id, 1);
    return_reset_fixture(f); f->child = s;
    return;
  }
  if (which >= RET_NEG_BRANCH_EXTRA_REF &&
      which <= RET_NEG_BRANCH_EXTRA_FRAME) {
    if (postra || strcmp(active_name, "comparison-arm-multiop")) return;
    /* Find the last retained frame value in a completed arm. Even this extra
    ** map must match the independently reconstructed source prefix. */
    for (SnapNo q = 0; q < f->copy.nsnap; q++) {
      uint64_t edge = snapshot_footer(&f->copy, q);
      const BCIns *pc = (const BCIns *)(uintptr_t)(edge>>8);
      MSize pos, childbase, chosen = UINT32_MAX, duplicate = UINT32_MAX;
      if (!(uint8_t)edge ||
          (uintptr_t)pc < (uintptr_t)proto_bc(f->leafpt) ||
          (uintptr_t)pc >= (uintptr_t)(proto_bc(f->leafpt)+f->leafpt->sizebc))
        continue;
      pos = proto_bcpos(f->leafpt, pc);
      if (pos <= 1u || pos+1u >= f->leafpt->sizebc) continue;
      childbase = (uint8_t)edge+2u;
      for (MSize i = 0; i < f->snap[q].nent; i++) {
        SnapEntry entry = f->map[f->snap[q].mapofs+i];
        MSize slot = snap_slot(entry);
        if (slot < childbase || slot-childbase >= f->leafpt->framesize)
          continue;
        if (chosen == UINT32_MAX ||
            snap_slot(f->map[f->snap[q].mapofs+chosen]) < slot) {
          duplicate = chosen;
          chosen = i;
        }
      }
      if (chosen == UINT32_MAX || duplicate == UINT32_MAX ||
          snap_slot(f->map[f->snap[q].mapofs+chosen])+1u !=
            f->snap[q].nslots) continue;
      return_reset_fixture(f); f->child = s;
      assert(return_admit(f, 0) && return_admit(f, 1));
      {
        SnapEntry *entry = &f->map[f->snap[q].mapofs+chosen];
        SnapEntry other = f->map[f->snap[q].mapofs+duplicate];
        if (which == RET_NEG_BRANCH_EXTRA_REF) {
          *entry = (*entry & 0xffff0000u) | REF_NIL;
        } else if (which == RET_NEG_BRANCH_EXTRA_DUP) {
          *entry = (*entry & 0x00ffffffu) |
                   ((SnapEntry)snap_slot(other) << 24);
        } else {
          *entry = (*entry & 0x00ffffffu) |
                   ((SnapEntry)(childbase+f->leafpt->framesize) << 24);
        }
      }
      return_expect_reject(f, id, 0);
      return_expect_reject(f, id, 1);
      return_reset_fixture(f); f->child = s;
      return;
    }
    return;
  }
  if (which >= RET_NEG_BRANCH_WRONG_LOCAL &&
      which <= RET_NEG_BRANCH_SOURCE_TYPE) {
    MSize cmp = UINT32_MAX;
    snap = &f->snap[s];
    memcpy(&footer, &f->map[snap->mapofs+snap->nent], sizeof(footer));
    pos = proto_bcpos(f->leafpt, (const BCIns *)(uintptr_t)(footer>>8));
    for (MSize p = 1; p+2u < pos; p++)
      if (bc_op(proto_bc(f->leafpt)[p]) >= BC_ISLT &&
          bc_op(proto_bc(f->leafpt)[p]) <= BC_ISGT) { cmp = p; break; }
    assert(cmp != UINT32_MAX && pos+1u < f->leafpt->sizebc);
    if (which == RET_NEG_BRANCH_SOURCE_TYPE) {
      /* Keep the compare slot fixed while changing its defining source from
      ** numeric to nil; the old allocated guard must not certify this copy. */
      BCIns ins = (BCIns)la_load32_acq(
        (const uint32_t *)&proto_bc(f->leafpt)[cmp]);
      BCReg constant = bc_d(ins);
      MSize p;
      for (p = 1; p < cmp; p++) {
        BCIns def = (BCIns)la_load32_acq(
          (const uint32_t *)&proto_bc(f->leafpt)[p]);
        if (bc_a(def) == constant && bc_op(def) == BC_KSHORT) break;
      }
      assert(p < cmp);
      setbc_op(&proto_bc(f->leafpt)[p], BC_KPRI);
      setbc_d(&proto_bc(f->leafpt)[p], 0);
    } else {
      BCReg base = (BCReg)((uint8_t)footer+2u);
      BCReg local = bc_a((BCIns)la_load32_acq(
        (const uint32_t *)&proto_bc(f->leafpt)[cmp]));
      MSize mapped = return_map_entry(f->map, snap->mapofs, snap->nent,
                                      (BCReg)(base+local));
      assert(mapped != UINT32_MAX);
      if (which == RET_NEG_BRANCH_WRONG_LOCAL) {
        BCReg other = (BCReg)(local == 0 ? 1 : 0);
        assert(other < f->leafpt->framesize && other != local);
        f->map[mapped] = SNAP((BCReg)(base+other),
          f->map[mapped]&0x00ff0000u, snap_ref(f->map[mapped]));
      } else {
        IRRef original = snap_ref(f->map[mapped]), replacement = 0;
        for (MSize i = 0; i < snap->nent; i++) {
          IRRef candidate = snap_ref(f->map[snap->mapofs+i]);
          if (candidate != original && candidate >= REF_FIRST &&
              candidate < f->n &&
              irt_type(f->ir[candidate].t) == irt_type(f->ir[original].t)) {
            replacement = candidate; break;
          }
        }
        if (!replacement)
          for (IRRef candidate = REF_FIRST; candidate < f->n; candidate++)
            if (candidate != original && f->ir[candidate].o != IR_NOP &&
                irt_type(f->ir[candidate].t) == irt_type(f->ir[original].t)) {
              replacement = candidate; break;
            }
        assert(replacement && replacement != original);
        f->map[mapped] = SNAP(snap_slot(f->map[mapped]),
          f->map[mapped]&0x00ff0000u, replacement);
      }
    }
    return_expect_reject(f, id, postra);
    return;
  }
  snap = &f->snap[s];
  memcpy(&footer, &f->map[snap->mapofs+snap->nent], sizeof(footer));
  f->childbase = (BCReg)((uint8_t)footer+2u);
  pos = proto_bcpos(f->leafpt, (const BCIns *)(uintptr_t)(footer>>8));
  assert(pos+1u == f->leafpt->sizebc);
  ret = (BCIns)la_load32_acq((const uint32_t *)&proto_bc(f->leafpt)[pos]);
  assert(bc_op(ret) == BC_RET1 && bc_d(ret) == 2u);
  f->result_slot = (BCReg)(f->childbase+bc_a(ret));
  entry = return_map_entry(f->map, snap->mapofs, snap->nent, f->result_slot);
  assert(entry != UINT32_MAX);

  switch (which) {
  case RET_NEG_SWAP: {
    IRRef value = snap_ref(f->map[entry]);
    MSize other = UINT32_MAX;
    if (value < REF_FIRST) return;
    for (MSize i = 0; i < snap->nent; i++) {
      IRRef r = snap_ref(f->map[snap->mapofs+i]);
      if (i != entry-snap->mapofs && r >= REF_FIRST &&
          r < snap_ref_acq(snap) &&
          irt_type(f->ir[r].t) == irt_type(f->ir[value].t) && r != value) {
        other = snap->mapofs+i; break;
      }
    }
    if (other == UINT32_MAX) return;
    f->map[entry] = SNAP(f->result_slot,
        f->map[entry]&0x00ff0000u, snap_ref(f->map[other]));
    break;
  }
  case RET_NEG_OMIT:
    return_remove_entry(f, s, entry);
    break;
  case RET_NEG_NORESTORE:
    f->map[entry] |= SNAP_NORESTORE;
    break;
  case RET_NEG_A: {
    BCReg wrong = f->leafpt->framesize;
    for (BCReg slot = 0; slot < f->leafpt->framesize; slot++) {
      MSize mapped = return_map_entry(f->map, snap->mapofs, snap->nent,
                                      (BCReg)(f->childbase+slot));
      if (slot != bc_a(ret) && mapped != UINT32_MAX &&
          snap_ref(f->map[mapped]) != snap_ref(f->map[entry])) {
        wrong = slot; break;
      }
    }
    /* Prefer another defined, distinct child local; otherwise test the bound. */
    setbc_a(&proto_bc(f->leafpt)[pos], wrong);
    break;
  }
  case RET_NEG_D:
    setbc_d(&proto_bc(f->leafpt)[pos], 1u);
    break;
  case RET_NEG_PC:
    footer = (u64ptr(proto_bc(f->leafpt)+pos-1u)<<8)|(uint8_t)footer;
    memcpy(&f->map[snap->mapofs+snap->nent], &footer, sizeof(footer));
    break;
  case RET_NEG_CSET_SRC:
  case RET_NEG_CSET_DST:
  case RET_NEG_CALL_A: {
    const BCIns *call = only_call(f->root);
    MSize callpos = proto_bcpos(f->root, call), csetpos = f->root->sizebc;
    BCReg call_a = bc_a(*call), dst = 0;
    for (MSize p = callpos+1u; p < f->root->sizebc; p++) {
      BCIns ins = (BCIns)la_load32_acq((const uint32_t *)&proto_bc(f->root)[p]);
      if (bc_op(ins) == BC_CSET && bc_d(ins) == call_a) {
        csetpos = p; dst = bc_a(ins); break;
      }
      if (bc_op(ins) == BC_FORL || bc_isret_or_tail(bc_op(ins))) break;
    }
    assert(csetpos < f->root->sizebc && dst+1u < f->root->framesize);
    if (which == RET_NEG_CSET_SRC)
      setbc_d(&proto_bc(f->root)[csetpos], call_a+1u);
    else if (which == RET_NEG_CSET_DST)
      setbc_a(&proto_bc(f->root)[csetpos], dst+1u);
    else
      setbc_a((BCIns *)(uintptr_t)call, call_a+1u);
    break;
  }
  case RET_NEG_SLOAD_SLOT:
  case RET_NEG_SLOAD_MODE:
  case RET_NEG_SLOAD_TYPE: {
    /* The terminal RET1 map's ref is the caller's old-destination guard, not
    ** the child's returned operand (which can be a constant or REF_NIL). */
    IRRef source = snap_ref_acq(snap);
    IRIns *load;
    assert(source >= REF_FIRST && source < f->n && f->ir[source].o == IR_SLOAD);
    load = &f->ir[source];
    if (which == RET_NEG_SLOAD_SLOT) {
      assert(load->op1+1u < f->root->framesize);
      load->op1 = 1u+LJ_FR2;
    } else if (which == RET_NEG_SLOAD_MODE) {
      load->op2 = IRSLOAD_READONLY;
    } else {
      load->t.irt = (IRType)((load->t.irt & ~IRT_TYPE) | IRT_PGC);
    }
    break;
  }
  case RET_NEG_NSLOTS:
    {
      MSize retpos = proto_bcpos(f->leafpt,
        (const BCIns *)(uintptr_t)(snapshot_footer(&f->copy, s)>>8));
      BCIns childret = (BCIns)la_load32_acq(
        (const uint32_t *)&proto_bc(f->leafpt)[retpos]);
      MSize childbase = (uint8_t)snapshot_footer(&f->copy, s)+2u;
      MSize live = f->leafpt->numparams;
      if (bc_a(childret)+1u > live) live = bc_a(childret)+1u;
      assert(snap->nslots >= childbase+live);
      snap->nslots = childbase+live-1u;
    }
    break;
  case RET_NEG_TOPSLOT:
    assert(snap->topslot > 0);
    snap->topslot--;
    break;
  case RET_NEG_NEXT_PC: {
    SnapNo next = s+1u;
    uint64_t next_footer;
    assert(next < f->copy.nsnap);
    memcpy(&next_footer, &f->map[f->snap[next].mapofs+f->snap[next].nent],
           sizeof(next_footer));
    next_footer = (u64ptr(proto_bc(f->root)+f->root->sizebc)<<8);
    memcpy(&f->map[f->snap[next].mapofs+f->snap[next].nent], &next_footer,
           sizeof(next_footer));
    break;
  }
  case RET_NEG_DEAD_NONNUM: {
    /* Change the caller's first actual to an existing table SLOAD. The leaf's
    ** first formal is dead at RET1 but is read by its earlier numeric op. */
    const BCIns *call = only_call(f->root);
    MSize caller = s, replacement = UINT32_MAX, callpos;
    int found_caller = 0;
    BCReg argslot;
    if (strncmp(active_name, "dead-prefix-", 12) != 0) return;
    callpos = proto_bcpos(f->root, call);
    while (caller) {
      uint64_t cf;
      --caller;
      memcpy(&cf, &f->map[f->snap[caller].mapofs+f->snap[caller].nent],
             sizeof(cf));
      if (!(uint8_t)cf &&
          (const BCIns *)(uintptr_t)(cf>>8) ==
             proto_bc(f->root)+callpos) {
        found_caller = 1;
        break;
      }
    }
    if (!found_caller) return;
    for (IRRef r = REF_FIRST; r < f->n; r++)
      if (f->ir[r].o == IR_SLOAD && irt_type(f->ir[r].t) == IRT_TAB) {
        replacement = r; break;
      }
    if (replacement == UINT32_MAX) return;
    argslot = (BCReg)(1u+LJ_FR2+bc_a(*call)+1u+LJ_FR2);
    entry = return_map_entry(f->map, f->snap[caller].mapofs,
                             f->snap[caller].nent, argslot);
    if (entry == UINT32_MAX) return;
    f->map[entry] = SNAP(argslot,
        f->map[entry]&0x00ff0000u, (IRRef)replacement);
    break;
  }
  case RET_NEG_NEXT_OMIT: {
    const BCIns *call = only_call(f->root);
    IRIns guard = f->ir[snap->ref];
    BCReg target = (BCReg)(1u+LJ_FR2+
      (irt_type(guard.t) == IRT_P32 ? bc_a(*call) : bc_a(call[1])));
    SnapShot *next = &f->snap[s+1u];
    entry = return_map_entry(f->map, next->mapofs, next->nent, target);
    assert(entry != UINT32_MAX);
    return_remove_entry(f, s+1u, entry);
    break;
  }
  case RET_NEG_UNKNOWN_RETURN: {
    /* A discarded arithmetic result has no SSA identity at RET1. Replacing
    ** the source with that local must not turn an unrelated map value into it. */
    BCReg dead = 0;
    int found = 0;
    if (strncmp(active_name, "comparison-", 11) == 0) {
      IRRef original = snap_ref(f->map[entry]);
      BCReg alternate = f->leafpt->framesize;
      for (BCReg slot = 0; slot < f->leafpt->framesize; slot++) {
        MSize mapped = return_map_entry(f->map, snap->mapofs, snap->nent,
                                        (BCReg)(f->childbase+slot));
        if (mapped != UINT32_MAX &&
            snap_ref(f->map[mapped]) != original) {
          alternate = slot; break;
        }
      }
      if (alternate >= f->leafpt->framesize) return;
      setbc_a(&proto_bc(f->leafpt)[pos], alternate);
      break;
    }
    if (strncmp(active_name, "dead-prefix-", 12) != 0) return;
    for (MSize p = 1; p < pos; p++) {
      BCIns ins = proto_bc(f->leafpt)[p];
      if (bc_op(ins) == BC_MULVN) { dead = bc_a(ins); found = 1; break; }
    }
    assert(found);
    setbc_a(&proto_bc(f->leafpt)[pos], dead);
    break;
  }
  case RET_NEG_BRANCH_TARGET:
  case RET_NEG_BRANCH_OPERAND: {
    MSize cmp = UINT32_MAX;
    if (strncmp(active_name, "comparison-", 11) != 0) return;
    for (MSize p = 1; p+2u < pos; p++)
      if (bc_op(proto_bc(f->leafpt)[p]) >= BC_ISLT &&
          bc_op(proto_bc(f->leafpt)[p]) <= BC_ISGT) { cmp = p; break; }
    if (cmp == UINT32_MAX) return;
    if (which == RET_NEG_BRANCH_OPERAND) {
      BCIns ins = (BCIns)la_load32_acq(
        (const uint32_t *)&proto_bc(f->leafpt)[cmp]);
      setbc_d(&proto_bc(f->leafpt)[cmp], bc_a(ins));
    } else {
      BCIns jump = (BCIns)la_load32_acq(
        (const uint32_t *)&proto_bc(f->leafpt)[cmp+1u]);
      assert(bc_op(jump) == BC_JMP &&
             (MSize)((ptrdiff_t)(cmp+2u)+bc_j(jump)+1) < pos);
      setbc_j(&proto_bc(f->leafpt)[cmp+1u], bc_j(jump)+1);
    }
    break;
  }
  case RET_NEG_BRANCH_POLARITY: return;
  case RET_NEG_BRANCH_FUTURE_MAPOFS:
  case RET_NEG_BRANCH_FUTURE_NENT: {
    SnapNo q = (SnapNo)(f->view.nsnap-1u);
    if (which == RET_NEG_BRANCH_FUTURE_MAPOFS)
      f->snap[q].mapofs = f->view.nsnapmap;
    else
      f->snap[q].nent = f->view.nsnapmap-f->snap[q].mapofs;
    break;
  }
  case RET_NEG_KPRI_RANGE: {
    MSize p;
    for (p = 1; p < pos; p++) {
      BCIns ins = (BCIns)la_load32_acq(
        (const uint32_t *)&proto_bc(f->leafpt)[p]);
      if (bc_op(ins) == BC_KPRI) break;
    }
    if (p == pos) return;
    setbc_d(&proto_bc(f->leafpt)[p], 3u);
    break;
  }
  case RET_NEG_KPRI_SWAP: {
    MSize p;
    for (p = 1; p < pos; p++)
      if (bc_op(proto_bc(f->leafpt)[p]) == BC_KPRI) break;
    if (p == pos) return;
    setbc_d(&proto_bc(f->leafpt)[p], (bc_d(proto_bc(f->leafpt)[p])+1u)%3u);
    break;
  }
  case RET_NEG_KPRI_ARITH: {
    MSize p, q;
    BCReg value;
    for (p = 1; p < pos; p++)
      if (bc_op(proto_bc(f->leafpt)[p]) == BC_KPRI) break;
    if (p == pos) return;
    value = bc_a(proto_bc(f->leafpt)[p]);
    for (q = p+1u; q < pos; q++)
      if (bc_op(proto_bc(f->leafpt)[q]) == BC_CSET) break;
    if (q == pos) return;
    setbc_op(&proto_bc(f->leafpt)[q], BC_ADDVV);
    setbc_a(&proto_bc(f->leafpt)[q], value);
    setbc_b(&proto_bc(f->leafpt)[q], value);
    setbc_c(&proto_bc(f->leafpt)[q], value);
    break;
  }
  case RET_NEG_DCE_GUARD: {
    IRRef nop = 0, lhs = 0, rhs = 0;
    for (IRRef r = REF_FIRST; r < f->n && !nop; r++) {
      if (f->ir[r].o != IR_NOP) continue;
      for (IRRef a = REF_FIRST; a < r && !lhs; a++) {
        if (f->ir[a].o != IR_SLOAD || irt_type(f->ir[a].t) != IRT_INT) continue;
        for (IRRef b = a+1u; b < r; b++)
          if (f->ir[b].o == IR_SLOAD && irt_type(f->ir[b].t) == IRT_INT) {
            lhs=a; rhs=b; break;
          }
      }
      if (lhs && rhs) nop = r;
    }
    if (!nop) return;
    f->ir[nop].o = IR_EQ;
    f->ir[nop].t.irt = IRT_INT|IRT_GUARD;
    f->ir[nop].op1 = lhs; f->ir[nop].op2 = rhs;
    break;
  }
  case RET_NEG_ALIAS: {
    IRRef value = snap_ref(f->map[entry]);
    RegSP from, to;
    MSize other = UINT32_MAX;
    if (!postra || value < REF_FIRST) return;
    from = return_value_location(f, value, s);
    if (!ra_hasreg(regsp_reg(from)) || ra_hasspill(regsp_spill(from))) return;
    for (MSize i = 0; i < snap->nent; i++) {
      IRRef r = snap_ref(f->map[snap->mapofs+i]);
      RegSP candidate;
      if (i == entry-snap->mapofs || r < REF_FIRST || r == value) continue;
      if (irt_type(f->ir[r].t) != irt_type(f->ir[value].t)) continue;
      candidate = return_value_location(f, r, s);
      if (!ra_hasreg(regsp_reg(candidate)) ||
          ra_hasspill(regsp_spill(candidate)) ||
          regsp_reg(candidate) == regsp_reg(from)) continue;
      other = i; to = candidate; break;
    }
    if (other == UINT32_MAX) return;
    f->ir[value].r = regsp_reg(to); f->ir[value].s = SPS_NONE;
    for (IRRef ren = f->n; ren < f->live->nins; ren++)
      if (f->ir[ren].o == IR_RENAME && f->ir[ren].op1 == value &&
          f->ir[ren].op2 <= s) {
        f->ir[ren].r = regsp_reg(to); f->ir[ren].s = SPS_NONE;
      }
    break;
  }
  default: assert(0);
  }
  return_expect_reject(f, id, postra);
  if (which == RET_NEG_ALIAS) ret_alias_bad++;
}

static void admission(GCtrace *T)
{
  ReturnFixture f = {0};
  GCfunc *leaf = NULL;
  GCproto *pt;
  int early_source_map = 0;
  int empty_join_map = 0;
  f.live = T; f.n = T->nins;
  if (T->ir[f.n-1u].o == IR_NOP) f.n--;
  else while (f.n > T->nk && T->ir[f.n-1u].o == IR_RENAME) f.n--;
  for (SnapNo s = 0; s < T->nsnap && !leaf; s++) {
    uint64_t footer = snapshot_footer(T, s);
    MSize low, base, pos;
    const BCIns *pc;
    if (!(uint8_t)footer) continue;
    pc = (const BCIns *)(uintptr_t)(footer>>8);
    /* A RET1 terminal child map identifies its exact callee in the frame. */
    low = (uint8_t)footer;
    base = low+2u;
    /* The leaf prototype is obtained from the frame's constant before cloning. */
    for (MSize i = 0; i < T->snap[s].nent; i++) {
      SnapEntry e = T->snapmap[T->snap[s].mapofs+i];
      IRRef r = snap_ref(e);
      if (snap_slot(e) == base-2u && r < T->nins && T->ir[r].o == IR_KGC) {
        GCfunc *candidate = gco2func(ir_kgc_acq(&T->ir[r]));
        if (isluafunc(candidate)) { f.kfunc = r; leaf = candidate; break; }
      }
    }
    if (leaf) {
      pt = funcproto(leaf);
      pos = proto_bcpos(pt, pc);
      if (pos >= pt->sizebc ||
          bc_op((BCIns)la_load32_acq((const uint32_t *)pc)) != BC_RET1) {
        if (!strcmp(active_name, "comparison-early-return") ||
            return_is_sequential(active_name))
          early_source_map = 1;
        else if (!strcmp(active_name, "comparison-empty-arm") &&
                 pos > 1u && pos+1u < pt->sizebc)
          empty_join_map = 1;
        else { leaf = NULL; f.kfunc = 0; }
      }
    }
  }
  assert(f.kfunc && leaf);
  pt = funcproto(leaf);
  f.root = return_copy_proto(trace_startpt_acq(T));
  f.leafpt = return_copy_proto(pt);
  f.leaf = calloc(1, sizeof(*f.leaf)); f.J = calloc(1, sizeof(*f.J));
  f.ir = calloc(T->nins+1u, sizeof(IRIns));
  f.snap = malloc(T->nsnap*sizeof(SnapShot));
  f.map = malloc(T->nsnapmap*sizeof(SnapEntry));
  assert(f.leaf && f.J && f.ir && f.snap && f.map);

  if (empty_join_map) {
    MSize compare = UINT32_MAX, jump_target, tested = 0;
    BCIns jump;
    for (MSize p = 1; p+2u < pt->sizebc; p++)
      if (bc_op(proto_bc(pt)[p]) >= BC_ISLT &&
          bc_op(proto_bc(pt)[p]) <= BC_ISGT) { compare = p; break; }
    assert(compare != UINT32_MAX && compare+1u < pt->sizebc);
    jump = (BCIns)la_load32_acq(
      (const uint32_t *)&proto_bc(pt)[compare+1u]);
    assert(bc_op(jump) == BC_JMP);
    jump_target = (MSize)((ptrdiff_t)(compare+2u)+bc_j(jump));

    for (SnapNo s = 0; s < T->nsnap && !tested; s++) {
      uint64_t footer = snapshot_footer(T, s);
      const BCIns *pc = (const BCIns *)(uintptr_t)(footer>>8);
      MSize pos, base, entry;
      BCReg local;
      int has_leaf = 0;
      if (!(uint8_t)footer || (uintptr_t)pc < (uintptr_t)proto_bc(pt) ||
          (uintptr_t)pc >= (uintptr_t)(proto_bc(pt)+pt->sizebc)) continue;
      pos = proto_bcpos(pt, pc);
      if (pos < jump_target || pos+1u >= pt->sizebc) continue;
      base = (uint8_t)footer+2u;
      for (MSize i = 0; i < T->snap[s].nent; i++) {
        SnapEntry e = T->snapmap[T->snap[s].mapofs+i];
        IRRef r = snap_ref(e);
        if (snap_slot(e) == base-2u && !(e & 0x00ff0000u) &&
            r < T->nins && T->ir[r].o == IR_KGC &&
            ir_kgc_acq(&T->ir[r]) == obj2gco(leaf)) has_leaf = 1;
      }
      if (!has_leaf) continue;

      f.child = s; return_reset_fixture(&f); f.child = s;
      assert(return_admit(&f, 0) && return_admit(&f, 1));
      ret_join_maps++;
      join_snapshot_test = 1;

      /* The copied source comparison must still bind the allocated guard. */
      return_reset_fixture(&f); f.child = s;
      setbc_d(&proto_bc(f.leafpt)[compare],
              bc_a(proto_bc(f.leafpt)[compare]));
      return_expect_reject(&f, RET_NEG_BRANCH_OPERAND, 0);
      return_expect_reject(&f, RET_NEG_BRANCH_OPERAND, 1);

      /* Moving the cold target must not borrow the old join certificate. */
      return_reset_fixture(&f); f.child = s;
      jump = (BCIns)la_load32_acq(
        (const uint32_t *)&proto_bc(f.leafpt)[compare+1u]);
      setbc_j(&proto_bc(f.leafpt)[compare+1u], bc_j(jump)+1);
      return_expect_reject(&f, RET_NEG_BRANCH_TARGET, 0);
      return_expect_reject(&f, RET_NEG_BRANCH_TARGET, 1);

      /* Flipping the recorder guard polarity cannot reuse a valid footer. */
      return_test_negative(&f, s, RET_NEG_BRANCH_POLARITY, 0,
                           RET_NEG_BRANCH_POLARITY);

      /* Both validators must require the exact live argument in the join map. */
      local = bc_a((BCIns)la_load32_acq(
        (const uint32_t *)&proto_bc(f.leafpt)[compare]));
      entry = return_map_entry(f.map, f.snap[s].mapofs, f.snap[s].nent,
                               (BCReg)(base+local));
      assert(entry != UINT32_MAX);
      return_reset_fixture(&f); f.child = s;
      entry = return_map_entry(f.map, f.snap[s].mapofs, f.snap[s].nent,
                               (BCReg)(base+local));
      assert(entry != UINT32_MAX);
      f.map[entry] = SNAP((BCReg)(base+local), 0, REF_NIL);
      return_expect_reject(&f, RET_NEG_BRANCH_OMIT_LIVE, 0);
      return_expect_reject(&f, RET_NEG_BRANCH_OMIT_LIVE, 1);

      return_reset_fixture(&f); f.child = s;
      entry = return_map_entry(f.map, f.snap[s].mapofs, f.snap[s].nent,
                               (BCReg)(base+local));
      assert(entry != UINT32_MAX);
      return_remove_entry(&f, s, entry);
      return_expect_reject(&f, RET_NEG_BRANCH_OMIT_LIVE, 0);
      return_expect_reject(&f, RET_NEG_BRANCH_OMIT_LIVE, 1);

      /* Exercise the actual common-tail map, not a terminal RET map. These
      ** clones must independently bind the selected local and its exact IR
      ** value, and must retain the source comparison's numeric operand. */
      for (int postra = 0; postra < 2; postra++) {
        return_test_negative(&f, s, RET_NEG_BRANCH_WRONG_LOCAL, postra,
                             RET_NEG_BRANCH_WRONG_LOCAL);
        return_test_negative(&f, s, RET_NEG_BRANCH_WRONG_REF, postra,
                             RET_NEG_BRANCH_WRONG_REF);
        return_test_negative(&f, s, RET_NEG_BRANCH_SOURCE_TYPE, postra,
                             RET_NEG_BRANCH_SOURCE_TYPE);
      }
      for (unsigned id = RET_NEG_BRANCH_TARGET;
           id <= RET_NEG_BRANCH_SOURCE_TYPE; id++)
        if (id == RET_NEG_BRANCH_TARGET || id == RET_NEG_BRANCH_OPERAND ||
            id == RET_NEG_BRANCH_POLARITY || id == RET_NEG_BRANCH_OMIT_LIVE ||
            id >= RET_NEG_BRANCH_WRONG_LOCAL)
          assert(join_mutation_count[id-RET_NEG_BRANCH_TARGET][0] &&
                 join_mutation_count[id-RET_NEG_BRANCH_TARGET][1]);
      join_snapshot_test = 0;
      tested = 1;
    }
    assert(tested);
    free(f.root); free(f.leafpt); free(f.leaf); free(f.J);
    free(f.ir); free(f.snap); free(f.map);
    return;
  }

  if (early_source_map) {
    int tested = 0;
    for (SnapNo s = 0; s < T->nsnap && !tested; s++) {
      uint64_t footer = snapshot_footer(T, s);
      const BCIns *pc = (const BCIns *)(uintptr_t)(footer>>8);
      MSize pos, terminal = UINT32_MAX, compare = UINT32_MAX;
      BCIns source;
      if (!(uint8_t)footer || proto_bcpos(pt, pc) >= pt->sizebc) continue;
      pos = proto_bcpos(pt, pc);
      source = (BCIns)la_load32_acq((const uint32_t *)pc);
      if (bc_op(source) < BC_ADDVN || bc_op(source) > BC_DIVVV) continue;
      for (MSize p = 1; p < pt->sizebc; p++)
        if (bc_op(proto_bc(pt)[p]) >= BC_ISLT &&
            bc_op(proto_bc(pt)[p]) <= BC_ISGT) { compare = p; break; }
      if (compare == UINT32_MAX || pos <= compare) continue;
      for (MSize p = pos; p < pt->sizebc; p++) {
        BCIns ins = (BCIns)la_load32_acq((const uint32_t *)&proto_bc(pt)[p]);
        if (bc_op(ins) == BC_RET1) { terminal = p; break; }
        if (bc_op(ins) == BC_JMP) {
          ptrdiff_t target = (ptrdiff_t)p+1+bc_j(ins);
          if (target <= (ptrdiff_t)p || target >= (ptrdiff_t)pt->sizebc) break;
          p = (MSize)target-1u;
        }
      }
      if (terminal == UINT32_MAX) continue;
      f.child = s; return_reset_fixture(&f);
      assert(return_admit(&f, 0) && return_admit(&f, 1));
      {
        BCIns ret = (BCIns)la_load32_acq(
          (const uint32_t *)&proto_bc(f.leafpt)[terminal]);
        BCReg wrong = f.leafpt->framesize;
        for (MSize p = 1; p < compare; p++) {
          BCIns ins = (BCIns)la_load32_acq(
            (const uint32_t *)&proto_bc(f.leafpt)[p]);
          if (bc_op(ins) == BC_KSHORT && bc_a(ins) != bc_a(ret)) {
            wrong = bc_a(ins); break;
          }
        }
        assert(wrong < f.leafpt->framesize);
        setbc_a(&proto_bc(f.leafpt)[terminal], wrong);
      }
      return_expect_reject(&f, RET_NEG_UNKNOWN_RETURN, 0);
      return_expect_reject(&f, RET_NEG_UNKNOWN_RETURN, 1);
      tested = 1;
    }
    assert(tested);
    {
      int geometry_tested = 0;
      for (SnapNo s = 0; s < T->nsnap && !geometry_tested; s++) {
        uint64_t footer = snapshot_footer(T, s);
        MSize base = (uint8_t)footer+2u;
        if (!(uint8_t)footer || s == 4u || base >= T->snap[s].nslots)
          continue;
        for (int postra = 0; postra < 2; postra++) {
          return_test_negative(&f, s, RET_NEG_BRANCH_NSLOTS_LOW, postra,
                               RET_NEG_BRANCH_NSLOTS_LOW);
          return_test_negative(&f, s, RET_NEG_BRANCH_NSLOTS_HIGH, postra,
                               RET_NEG_BRANCH_NSLOTS_HIGH);
        }
        geometry_tested = 1;
      }
      assert(geometry_tested);
    }
    if (return_is_sequential(active_name)) {
      MSize compares[4], ncompare = 0;
      int branch_tested = 0;
      for (MSize p = 1; p+2u < pt->sizebc; p++) {
        BCOp op = bc_op((BCIns)la_load32_acq(
          (const uint32_t *)&proto_bc(pt)[p]));
        if (op >= BC_ISLT && op <= BC_ISGT) {
          assert(ncompare < sizeof(compares)/sizeof(compares[0]));
          compares[ncompare++] = p;
        }
      }
      assert(ncompare >= 2u && ncompare <= 4u);
      for (SnapNo s = 0; s < T->nsnap && !branch_tested; s++) {
        uint64_t edge = snapshot_footer(T, s);
        const BCIns *resume_pc = (const BCIns *)(uintptr_t)(edge>>8);
        MSize resume, base = (uint8_t)edge+2u;
        int has_leaf = 0;
        if (!(uint8_t)edge || (uintptr_t)resume_pc < (uintptr_t)proto_bc(pt) ||
            (uintptr_t)resume_pc >= (uintptr_t)(proto_bc(pt)+pt->sizebc))
          continue;
        resume = proto_bcpos(pt, resume_pc);
        if (s == 4u || resume < compares[1]+2u ||
            resume >= pt->sizebc-1u) continue;
        for (MSize i = 0; i < T->snap[s].nent; i++) {
          SnapEntry entry = T->snapmap[T->snap[s].mapofs+i];
          IRRef value = snap_ref(entry);
          if (snap_slot(entry) == base-2u && !(entry & 0x00ff0000u) &&
              value < T->nins && T->ir[value].o == IR_KGC &&
              ir_kgc_acq(&T->ir[value]) == obj2gco(leaf)) has_leaf = 1;
        }
        if (!has_leaf) continue;
        f.child = s; return_reset_fixture(&f); f.child = s;
        assert(return_admit(&f, 0) && return_admit(&f, 1));
        for (int postra = 0; postra < 2; postra++)
          return_test_negative(&f, s, RET_NEG_BRANCH_SECOND_OPERAND,
                               postra, RET_NEG_BRANCH_SECOND_OPERAND);
        for (int postra = 0; postra < 2; postra++) {
          return_test_negative(&f, s, RET_NEG_BRANCH_NSLOTS_LOW,
                               postra, RET_NEG_BRANCH_NSLOTS_LOW);
          return_test_negative(&f, s, RET_NEG_BRANCH_NSLOTS_HIGH,
                               postra, RET_NEG_BRANCH_NSLOTS_HIGH);
          return_test_negative(&f, s, RET_NEG_BRANCH_FINAL_RET_A,
                               postra, RET_NEG_BRANCH_FINAL_RET_A);
        }
        branch_tested = 1;
      }
      assert(branch_tested);
      ret_sequential_maps++;
    }
    free(f.root); free(f.leafpt); free(f.leaf); free(f.J);
    free(f.ir); free(f.snap); free(f.map);
    return;
  }

  for (SnapNo s = 0; s < T->nsnap; s++) {
    uint64_t footer = snapshot_footer(T, s);
    const BCIns *pc;
    MSize pos;
    unsigned postcall = (uint8_t)footer;
    if (!postcall) continue;
    pc = (const BCIns *)(uintptr_t)(footer>>8);
    pos = proto_bcpos(pt, pc);
    if (pos >= pt->sizebc ||
        bc_op((BCIns)la_load32_acq((const uint32_t *)pc)) != BC_RET1)
      continue;
    f.child = s;
    return_reset_fixture(&f);
    assert(return_admit(&f, 0) && return_admit(&f, 1));
    ret_terminal_maps++;

    for (int postra = 0; postra < 2; postra++) {
      return_test_negative(&f, s, RET_NEG_SWAP, postra, RET_NEG_SWAP);
      return_test_negative(&f, s, RET_NEG_OMIT, postra, RET_NEG_OMIT);
      return_test_negative(&f, s, RET_NEG_NORESTORE, postra, RET_NEG_NORESTORE);
      return_test_negative(&f, s, RET_NEG_A, postra, RET_NEG_A);
      return_test_negative(&f, s, RET_NEG_D, postra, RET_NEG_D);
      return_test_negative(&f, s, RET_NEG_PC, postra, RET_NEG_PC);
      return_test_negative(&f, s, RET_NEG_CSET_SRC, postra, RET_NEG_CSET_SRC);
      return_test_negative(&f, s, RET_NEG_CSET_DST, postra, RET_NEG_CSET_DST);
      return_test_negative(&f, s, RET_NEG_CALL_A, postra, RET_NEG_CALL_A);
      return_test_negative(&f, s, RET_NEG_SLOAD_SLOT, postra, RET_NEG_SLOAD_SLOT);
      return_test_negative(&f, s, RET_NEG_SLOAD_MODE, postra, RET_NEG_SLOAD_MODE);
      return_test_negative(&f, s, RET_NEG_SLOAD_TYPE, postra, RET_NEG_SLOAD_TYPE);
      return_test_negative(&f, s, RET_NEG_NSLOTS, postra, RET_NEG_NSLOTS);
      return_test_negative(&f, s, RET_NEG_TOPSLOT, postra, RET_NEG_TOPSLOT);
      if (s+1u < T->nsnap) {
        return_test_negative(&f, s, RET_NEG_NEXT_PC, postra, RET_NEG_NEXT_PC);
        ret_next_map_bad++;
      }
      return_test_negative(&f, s, RET_NEG_DCE_GUARD, postra,
                           RET_NEG_DCE_GUARD);
      return_test_negative(&f, s, RET_NEG_NEXT_OMIT, postra, RET_NEG_NEXT_OMIT);
      return_test_negative(&f, s, RET_NEG_UNKNOWN_RETURN, postra,
                           RET_NEG_UNKNOWN_RETURN);
      if (strncmp(active_name, "literal-", 8) == 0) {
        return_test_negative(&f, s, RET_NEG_KPRI_SWAP, postra,
                             RET_NEG_KPRI_SWAP);
        return_test_negative(&f, s, RET_NEG_KPRI_RANGE, postra,
                             RET_NEG_KPRI_RANGE);
        return_test_negative(&f, s, RET_NEG_KPRI_ARITH, postra,
                             RET_NEG_KPRI_ARITH);
      }
      if (postra)
        return_test_negative(&f, s, RET_NEG_ALIAS, postra, RET_NEG_ALIAS);
      if (strncmp(active_name, "dead-prefix-", 12) == 0)
        return_test_negative(&f, s, RET_NEG_DEAD_NONNUM, postra,
                             RET_NEG_DEAD_NONNUM);
      if (strncmp(active_name, "comparison-", 11) == 0) {
        return_test_negative(&f, s, RET_NEG_BRANCH_TARGET, postra,
                             RET_NEG_BRANCH_TARGET);
        return_test_negative(&f, s, RET_NEG_BRANCH_OPERAND, postra,
                             RET_NEG_BRANCH_OPERAND);
        return_test_negative(&f, s, RET_NEG_BRANCH_POLARITY, postra,
                             RET_NEG_BRANCH_POLARITY);
        return_test_negative(&f, s, RET_NEG_BRANCH_FUTURE_MAPOFS, postra,
                             RET_NEG_BRANCH_FUTURE_MAPOFS);
        return_test_negative(&f, s, RET_NEG_BRANCH_FUTURE_NENT, postra,
                             RET_NEG_BRANCH_FUTURE_NENT);
        return_test_negative(&f, s, RET_NEG_BRANCH_OMIT_LIVE, postra,
                             RET_NEG_BRANCH_OMIT_LIVE);
        return_test_negative(&f, s, RET_NEG_BRANCH_ARM_ARITH, postra,
                             RET_NEG_BRANCH_ARM_ARITH);
        return_test_negative(&f, s, RET_NEG_BRANCH_EXTRA_REF, postra,
                             RET_NEG_BRANCH_EXTRA_REF);
        return_test_negative(&f, s, RET_NEG_BRANCH_EXTRA_DUP, postra,
                             RET_NEG_BRANCH_EXTRA_DUP);
        return_test_negative(&f, s, RET_NEG_BRANCH_EXTRA_FRAME, postra,
                             RET_NEG_BRANCH_EXTRA_FRAME);
        return_test_negative(&f, s, RET_NEG_BRANCH_SECOND_OPERAND, postra,
                             RET_NEG_BRANCH_SECOND_OPERAND);
      }
    }
  }
  if (!strcmp(active_name, "dead-ignored-actual")) {
    unsigned tested = 0;
    for (SnapNo s = 0; s+1u < T->nsnap; s++) {
      uint64_t footer = snapshot_footer(T, s);
      IRRef at = T->snap[s].ref, end = T->snap[s+1u].ref;
      unsigned missing = 0;
      return_reset_fixture(&f);
      if ((uint8_t)footer || at <= f.loopref || end != at+1u ||
          (const BCIns *)(uintptr_t)(footer>>8) !=
            only_call(trace_startpt_acq(T)) ||
          T->ir[at].o != IR_ADD ||
          (T->ir[at].t.irt & ~IRT_ISPHI) != IRT_INT) continue;
      for (MSize i = 0; i < T->snap[s].nent; i++) {
        IRRef r = snap_ref(T->snapmap[T->snap[s].mapofs+i]);
        RegSP loc;
        if (irref_isk(r)) continue;
        loc = return_value_location(&f, r, s);
        if (ra_noreg(regsp_reg(loc)) && !ra_hasspill(regsp_spill(loc))) missing++;
      }
      assert(missing && return_admit(&f, 0) && return_admit(&f, 1));
      f.child = s;
      f.ir[at].o = IR_ADDOV; f.ir[at].t.irt |= IRT_GUARD;
      return_expect_reject(&f, RET_NEG_CALLMAP_GUARD, 1);
      tested++; ret_callmap_guards++;
    }
    assert(tested == 1);
  }
  assert(ret_terminal_maps > 0);
  free(f.root); free(f.leafpt); free(f.leaf); free(f.J);
  free(f.ir); free(f.snap); free(f.map);
}

static void run_case(lua_State *L, const ReturnCase *shape)
{
  GCtrace *T = NULL;
  unsigned low_mutations, high_mutations;
  if (!strcmp(shape->name, "comparison-nan"))
    ljt_lua_dostring(L, "arg_payload=2.5");
  else if (!strcmp(shape->name, "comparison-negative-zero"))
    ljt_lua_dostring(L, "arg_payload=-0.0");
  install_case(L, shape);
  assert(lj_trace_arm64_lua_leaf(global_function(L, "leaf_candidate")));
  for (unsigned attempt = 0; attempt < 8 && !T; attempt++) {
    checked(L, NULL, 0,
            !strcmp(shape->name, "comparison-early-return") ? 20 : 1,
            96);
    T = root_trace(L);
  }
  assert(T);
  checked(L, T, 0, 9, 40);
  if (!strcmp(shape->name, "comparison-negative-warm"))
    checked(L, T, 1, 1, 4);
  else if (!strcmp(shape->name, "comparison-early-return"))
    checked(L, T, 0, 9, 40);
  else if (!strcmp(shape->name, "comparison-empty-arm"))
    checked(L, T, 0, 9, 40);
  else
    checked(L, T, 1, 9, 40);
  checked(L, T, 0, 9, 40);
  if (strncmp(shape->name, "comparison-", 11) == 0) {
    int negative_warm = strcmp(shape->name, "comparison-negative-warm") == 0;
    checked(L, T, 0, negative_warm ? 10 : -4, negative_warm ? 14 : 4);
    if (return_is_sequential(shape->name)) {
      if (!strcmp(shape->name, "comparison-sequential-early-return")) {
        checked(L, T, 0, -4, -2); assert_branch_exit(L, T);
        checked(L, T, 0, 12, 14); assert_branch_exit(L, T);
      } else if (!strcmp(shape->name, "comparison-sequential-three")) {
        checked(L, T, 0, -4, -2); assert_branch_exit(L, T);
        checked(L, T, 0, 60, 62); assert_branch_exit(L, T);
        checked(L, T, 0, 30, 32); assert_branch_exit(L, T);
      } else {
        checked(L, T, 0, -4, -2); assert_branch_exit(L, T);
        checked(L, T, 0, 60, 62); assert_branch_exit(L, T);
        checked(L, T, 0, 40, 42); assert_branch_exit(L, T);
        checked(L, T, 0, 15, 17); assert_branch_exit(L, T);
      }
    }
    if (!strcmp(shape->name, "comparison-nan")) {
      ljt_lua_dostring(L, "arg_payload=0/0");
      checked(L, T, 0, 1, 4);
    }
    assert_branch_exit(L, T);
  }
  lua_gc(L, LUA_GCCOLLECT, 0);
  checked(L, T, 0, 1, 24); gc_reuses++;
  low_mutations = branch_mutation_count[
    RET_NEG_BRANCH_NSLOTS_LOW-RET_NEG_BRANCH_TARGET][0];
  high_mutations = branch_mutation_count[
    RET_NEG_BRANCH_NSLOTS_HIGH-RET_NEG_BRANCH_TARGET][0];
  admission(T);
  if (!strcmp(shape->name, "comparison-early-return"))
    assert(branch_mutation_count[
             RET_NEG_BRANCH_NSLOTS_LOW-RET_NEG_BRANCH_TARGET][0] >
             low_mutations &&
           branch_mutation_count[
             RET_NEG_BRANCH_NSLOTS_LOW-RET_NEG_BRANCH_TARGET][1] > 0u &&
           branch_mutation_count[
             RET_NEG_BRANCH_NSLOTS_HIGH-RET_NEG_BRANCH_TARGET][0] >
             high_mutations &&
           branch_mutation_count[
             RET_NEG_BRANCH_NSLOTS_HIGH-RET_NEG_BRANCH_TARGET][1] > 0u);
  if (return_is_sequential(shape->name))
    assert(branch_mutation_count[RET_NEG_BRANCH_SECOND_OPERAND-
                                 RET_NEG_BRANCH_TARGET][0] > 0u &&
           branch_mutation_count[RET_NEG_BRANCH_SECOND_OPERAND-
                                 RET_NEG_BRANCH_TARGET][1] > 0u);
  cases_run++;
  printf("Lua return %s: native %s exit and reuse verified\n", shape->name,
         return_is_sequential(shape->name) ?
           "sequential branch" :
           (!strcmp(shape->name, "comparison-early-return") ?
             "branch-edge" : "terminal"));
}

int main(void)
{
  static const char *payloads[] = {
    "nil", "false", "true", "7", ".5", "string.rep('payload',100)",
    "{}", "function() return 7 end", "coroutine.create(function() end)",
    "newproxy(true)", "require('ffi').new('int[1]',17)", NULL
  };
  static const char *names[] = {
    "nil", "false", "true", "int", "num", "string", "table", "function",
    "thread", "userdata", "cdata", "lightuserdata"
  };
  static const ReturnCase layouts[] = {
    {"argument","a,b","return b","i,payload",0},
    {"copy","a,b","local value=b; return value","i,payload",0},
    {"overwrite","a,b","a=b; return a","i,payload",0},
    {"dead-prefix","a,b","local dead=a*3; return b","i,payload",0},
    {"captured","a,b","return b","i,payload",1},
    {"dead-overwrite","a,b","local x=a*3; x=b; return x","i,payload",0}
  };
  static const ReturnCase cases[] = {
    {"literal-nil","a","local value=1; value=nil; return value","i",0},
    {"literal-false","a","local value=1; value=false; return value","i",0},
    {"literal-true","a","local value=1; value=true; return value","i",0},
    {"literal-prefix-overwrite","a",
      "local flag=true; local n=a+1; a=flag; return a","i",0},
    {"missing","a,b","return b","i",0},
    {"missing-all","a,b","return b","",0},
    {"extra","a,b","return b","i,payload,true,nil",0},
    {"earlier-temp","a,b","local x=a*3; a=b; return x","i,payload",0},
    {"compound","a,b","local x=a*3; local y=x+2; a=b; return y","i,payload",0},
    {"constant","a,b","local x=7; a=b; return x","i,payload",0},
    {"dead-chain","a,b","local x=a*3; local y=x+2; return b","i,payload",0},
    {"dead-ignored-actual","a,b,c","local x=a*3; return c","i,i+1,payload",0},
    {"comparison-lt","a","local value=7; if a < 0 then value=1 else value=2 end; return value","i",0},
    {"comparison-le","a","local value=7; if a <= 0 then value=1 else value=2 end; return value","i",0},
    {"comparison-gt","a","local value=7; if a > 0 then value=1 else value=2 end; return value","i",0},
    {"comparison-ge","a","local value=7; if a >= 0 then value=1 else value=2 end; return value","i",0},
    {"comparison-reversed","a","local value=7; if 0 > a then value=1 else value=2 end; return value","i",0},
    {"comparison-positive-zero","a","local value=7; if a < 0.0 then value=1 else value=2 end; return value","i",0},
    {"comparison-negative-zero","a,b","local value=7; if a < b then value=1 else value=2 end; return value","i,payload",0},
    {"comparison-nan","a,b","local value=7; if a < b then value=1 else value=2 end; return value","i/100,payload",0},
    {"comparison-negative-warm","a","local value=7; if a < 0 then value=1 else value=2 end; return value","i-5",0},
    {"comparison-primitive-overwrite","a","local value=true; if a < 0 then value=false else value=true end; return value","i",0},
    {"comparison-arm-liveness","a","local value=7; if a < 0 then value=a else value=2 end; return value","i",0},
    {"comparison-arm-multiop","a","local value=7; if a < 0 then local x=a*3; value=x+2 else local y=a+1; value=y*2-4 end; return value","i",0},
    {"comparison-empty-arm","a","if a < 0 then a=a+.5 end; return a+.25","i",0},
    {"comparison-early-return","a","if a > 16 then return a+.25 else return a-.25 end","i",0},
    {"comparison-sequential-early-return","a",
      "if a < 0 then return a*-1 end; if a > 10 then return a*.5 end; return a+.25",
      "i",0},
    {"comparison-sequential-three","a",
      "if a < 0 then return a*-1 end; local b=a+100; if b > 150 then return b*.5 end; local c=a*2; if c > 60 then return c*.25 end; return a+.25",
      "i",0},
    {"comparison-sequential-four","a",
      "if a < 0 then return a*-1 end; local b=a+100; if b > 150 then return b*.5 end; local c=a*2; if c > 60 then return c*.25 end; local d=a+1; if d > 11 then return d*3 end; return a+.25",
      "i",0}
  };
  lua_State *L = ljt_lua_newstate_openlibs();
  ljt_lua_dostring(L,
    "local th=require('threading'); ready=th.channel(1); stop=th.channel(1); "
    "peer=assert(th.spawn(function(r,s) assert(r:send(true,5)); "
    "assert(select(2,s:recv(60))); return true end,ready,stop)); "
    "assert(select(2,ready:recv(5)))");
  for (unsigned p = 0; p < sizeof(payloads)/sizeof(payloads[0]); p++) {
    char source[256];
    if (payloads[p]) {
      snprintf(source, sizeof(source), "arg_payload=%s", payloads[p]);
      ljt_lua_dostring(L, source);
    } else {
      lua_pushlightuserdata(L, (void *)&native_runs); lua_setglobal(L, "arg_payload");
    }
    for (unsigned k = 0; k < sizeof(layouts)/sizeof(layouts[0]); k++) {
      ReturnCase shape = layouts[k];
      char name[64];
      snprintf(name, sizeof(name), "%s-%s", shape.name, names[p]);
      shape.name = name; run_case(L, &shape);
    }
  }
  for (unsigned k = 0; k < sizeof(cases)/sizeof(cases[0]); k++) run_case(L, &cases[k]);
  ljt_lua_dostring(L,
    "leaf_overcap=function(a) if a<0 then return -a end; "
    "if a>40 then return a end; if a>30 then return a end; "
    "if a>20 then return a end; if a>10 then return a end; return a end; "
    "assert(leaf_overcap(-3)==3 and leaf_overcap(5)==5)");
  assert(!lj_trace_arm64_lua_leaf(global_function(L, "leaf_overcap")));
  ljt_lua_dostring(L,
    "assert(stop:send(true,5)); local ok,v=peer:join(5); assert(ok and v)");
  lua_close(L);
  assert(ret_terminal_maps + ret_join_maps + ret_sequential_maps + 1u ==
           cases_run &&
         ret_sequential_maps == 3u &&
         ret_join_maps == 1 && ret_alias_bad && ret_callmap_guards == 1);
  for (unsigned m = 0; m < RET_NEG_ALIAS; m++)
    assert(ret_mutation_count[m][0] && ret_mutation_count[m][1]);
  for (unsigned m = 0; m < 17; m++)
    assert(branch_mutation_count[m][0] && branch_mutation_count[m][1]);
  assert(cases_run == 101 && terminal_exits == 96 && gc_reuses == 101 &&
         primitive_mismatches == 96);
  printf("Lua return exits OK: cases=%u native=%u terminal=%u terminal-maps=%u "
         "join-maps=%u sequential-maps=%u join-semantic-negative=%u join-postRA-negative=%u "
         "reuse=%u gc=%u controlled-old-tags=%u semantic-negative=%u "
         "postRA-negative=%u aliases=%u callmap-guard=%u\n", cases_run,native_runs,terminal_exits,
         ret_terminal_maps, ret_join_maps, ret_sequential_maps,
         ret_join_semantic_bad,
         ret_join_postra_bad,
         same_trace_reuses,gc_reuses,primitive_mismatches,
         ret_semantic_bad,ret_postra_bad,ret_alias_bad,ret_callmap_guards);
  return 0;
}
#else
int main(void) { puts("t-arm64-jit-lua-return-exits SKIP"); return 0; }
#endif
