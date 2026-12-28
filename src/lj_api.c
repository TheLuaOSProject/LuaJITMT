/*
** Public Lua/C API.
** Copyright (C) 2005-2026 Mike Pall. See Copyright Notice in luajit.h
**
** Major portions taken verbatim or adapted from the Lua interpreter.
** Copyright (C) 1994-2008 Lua.org, PUC-Rio. See Copyright Notice in lua.h
*/

#define lj_api_c
#define LUA_CORE

#include <limits.h>

#include "lauxlib.h"
#include "lj_obj.h"
#include "lj_atomic.h"
#include "lj_gc.h"
#include "lj_gc2.h"
#include "lj_err.h"
#include "lj_debug.h"
#include "lj_str.h"
#include "lj_arena.h"
#include "lj_tab.h"
#include "lj_func.h"
#include "lj_udata.h"
#include "lj_meta.h"
#include "lj_state.h"
#include "lj_bc.h"
#include "lj_frame.h"
#include "lj_trace.h"
#include "lj_dispatch.h"
#include "lj_tg.h"
#include "lj_thr.h"
#include "lj_vm.h"
#include "lj_strscan.h"
#include "lj_strfmt.h"

/* -- Common helper functions --------------------------------------------- */

#define lj_checkapi_slot(idx) \
  lj_checkapi((idx) <= (L->top - L->base), "stack slot %d out of range", (idx))

static lua_State *api_errstate(lua_State *L);
static void api_checkclaim(lua_State *L, LJStateClaim *claim);

static LJ_AINLINE int api_tv_on_stack(lua_State *L, cTValue *tv)
{
  uintptr_t p, lo, hi;
  if (!L || !tv)
    return 0;
  p = (uintptr_t)(const void *)tv;
  lo = (uintptr_t)(const void *)tvref(L->stack);
  hi = (uintptr_t)(const void *)tvref(L->maxstack);
  return p >= lo && p < hi;
}

/* The claimed frame retains fn. Retain its selected environment (or L's
** global environment) before publishing the sampled table to the root. */
static TValue *index2adr_envcapture(lua_State *L, GCfunc *fn, TValue *root,
				    int stackroot)
{
  ptrdiff_t rootofs = stackroot ? savestack(L, root) : 0;
  for (;;) {
    LJGC2Lease lease;
    TValue snap;
    TValue *curroot = stackroot ? restorestack(L, rootofs) : root;
    GCtab *env = fn ? lj_func_env_acq(fn) : lj_state_env_acq(L);
    if (env)
      setgcVraw(&snap, obj2gco(env), LJ_TTAB);
    else
      setnilV(&snap);
    if (lj_gc2_tv_lease_acquire(G(L), &snap, &lease) == LJ_GC2_TV_EDGE_VALID &&
        (fn ? lj_func_env_acq(fn) : lj_state_env_acq(L)) == env) {
      copyTVrel(L, curroot, &snap);
      if (stackroot)
	lj_state_stack_pubtv(L, L, curroot);
      else if (env)
	lj_gc_pubroot(L, curroot);
      lj_gc2_lease_release(&lease);
      return stackroot ? restorestack(L, rootofs) : root;
    }
    lj_gc2_lease_release(&lease);
    lj_tab_wait_l(L);
  }
}

static TValue *index2adr_envroot(lua_State *L, GCfunc *fn)
{
  return index2adr_envcapture(L, fn, &L2TG(L)->tmptv, 0);
}

static TValue *index2adr(lua_State *L, int idx)
{
  if (idx > 0) {
    TValue *o = L->base + (idx - 1);
    return o < L->top ? o : niltv(L);
  } else if (idx > LUA_REGISTRYINDEX) {
    lj_checkapi(idx != 0 && -idx <= L->top - L->base,
		"bad stack slot %d", idx);
    return L->top + idx;
  } else if (idx == LUA_GLOBALSINDEX) {
    return index2adr_envroot(L, NULL);
  } else if (idx == LUA_REGISTRYINDEX) {
    return registry(L);
  } else {
    GCfunc *fn = curr_func(L);
    lj_checkapi(fn->c.gct == ~LJ_TFUNC && !isluafunc(fn),
		"calling frame is not a C function");
    if (idx == LUA_ENVIRONINDEX) {
      return index2adr_envroot(L, fn);
    } else {
      idx = LUA_GLOBALSINDEX - idx;
      return (uint32_t)idx <= lj_funcC_nupvalues(&fn->c) ?
	     &fn->c.upvalue[idx-1] : niltv(L);
    }
  }
}

static LJ_AINLINE TValue *index2adr_check(lua_State *L, int idx)
{
  TValue *o = index2adr(L, idx);
  lj_checkapi(o != niltv(L), "invalid stack slot %d", idx);
  return o;
}

static LJ_AINLINE int index_iscupvalue(int idx)
{
  return idx < LUA_GLOBALSINDEX;
}

static LJ_AINLINE TValue *index2adr_read(lua_State *L, int idx, TValue *snap)
{
  TValue *o = index2adr(L, idx);
  if (idx == LUA_REGISTRYINDEX) {
    lj_registry_load_acq(G(L), snap);
    return snap;
  } else if (index_iscupvalue(idx) && o != niltv(L)) {
    lj_tv_load_acq(snap, o);
    return snap;
  }
  return o;
}

static LJ_AINLINE TValue *index2adr_check_read(lua_State *L, int idx,
					       TValue *snap)
{
  TValue *o = index2adr_read(L, idx, snap);
  lj_checkapi(o != niltv(L), "invalid stack slot %d", idx);
  return o;
}

static LJ_AINLINE void api_trace_flush_mutation(lua_State *L)
{
  if (lj_trace_hasany(G(L)) && lj_trace_flushall_hs(L))
    lj_err_caller(L, LJ_ERR_NOGCMM);
}

static LJ_AINLINE void api_trace_flush_mutation_claimed(lua_State *L,
							lua_State *errL,
							LJStateClaim *claim)
{
  if (lj_trace_hasany(G(L)) && lj_trace_flushall_hs(L)) {
    lj_state_dropresumeclaim(claim);
    lj_err_caller(errL, LJ_ERR_NOGCMM);
  }
}

static LJ_AINLINE void index2adr_cupvalue_store_rel(lua_State *L, int idx,
						    const TValue *src)
{
  TValue *o = index2adr(L, idx);
  if (index_iscupvalue(idx) && o != niltv(L)) {
    GCfunc *fn = curr_func(L);
    TValue snap;
    copyTV(L, &snap, src);
    api_trace_flush_mutation(L);
    copyTVrel(L, o, &snap);
    lj_gc_pubobjtv(L, fn, &snap);
  }
}

enum {
  API_TOSTR_BAD = -1,
  API_TOSTR_NIL = 0,
  API_TOSTR_OK = 1
};

typedef struct ApiGCRoot {
  TGState *tg;
  uint32_t idx;
} ApiGCRoot;

static void api_gcroot_release(ApiGCRoot *root)
{
  if (!root || !root->tg)
    return;
  lj_tg_root_anchor_pop(root->tg, root->idx);
  root->tg = NULL;
  root->idx = 0;
}

static TValue *api_gcroot_push_reserved(lua_State *L, cTValue *tv,
					ApiGCRoot *root)
{
  TValue *slot;
  TGState *tg = L2TG(L);
  uint32_t idx;
  lj_assertL(root != NULL && tg != NULL,
	     "API GC root without an owner TG");
  slot = lj_tg_root_anchor_push(L, tg, tv, &idx);
  lj_assertL(slot != NULL, "reserved API GC root allocation failed");
  root->tg = tg;
  root->idx = idx;
  lj_gc_pubroot(L, slot);
  return slot;
}

/* Capture an edge whose storage address is stable for this operation (for
** example a claimed stack/upvalue slot or the global registry root). Push a
** nil anchor first, so the allocation/debug hook cannot observe an unretained
** candidate. Confirm the edge under its exact allocation lease and retain it
** through publication to the reserved anchor. */
static TValue *api_gcroot_capture_edge_reserved(lua_State *L,
						cTValue *edge,
						ApiGCRoot *root)
{
  TValue nilv;
  TValue *slot;
  int edgestack = api_tv_on_stack(L, edge);
  ptrdiff_t edgeofs = edgestack ?
			   savestack(L, (TValue *)(void *)edge) : 0;
  setnilV(&nilv);
  slot = api_gcroot_push_reserved(L, &nilv, root);
  for (;;) {
    LJGC2Lease lease;
    TValue snap;
    cTValue *curedge = edgestack ? restorestack(L, edgeofs) : edge;
    int status = lj_gc2_root_lease_acquire(G(L), curedge, &snap, &lease, 0);
    if (status == LJ_GC2_TV_EDGE_VALID) {
      slot = lj_tg_root_anchor_slot_acq(root->tg, root->idx);
      lj_assertL(slot != NULL, "lost reserved API capture root");
      copyTVrel(L, slot, &snap);
      lj_gc_pubroot(L, slot);
      lj_gc2_lease_release(&lease);
      return slot;
    }
    /* STALE can be the old side of a raced root replacement; reacquire the
    ** root rather than publishing that unretained incarnation as nil/data. */
    lj_tab_wait_l(L);
  }
}

/* Transfer a stable authoritative edge into an already-enumerated stack slot.
** Recheck the original edge after exact admission, including for a mutable
** registry or C upvalue, and publish before releasing its lease. */
static TValue *api_stackroot_capture_edge(lua_State *L, cTValue *edge,
					   TValue *out)
{
  int edgestack = api_tv_on_stack(L, edge);
  ptrdiff_t edgeofs = edgestack ?
			   savestack(L, (TValue *)(void *)edge) : 0;
  ptrdiff_t outofs;
  lj_assertL(api_tv_on_stack(L, out),
	     "API stack-root destination is not on the stack");
  outofs = savestack(L, out);
  for (;;) {
    LJGC2Lease lease;
    TValue snap;
    cTValue *curedge = edgestack ? restorestack(L, edgeofs) : edge;
    TValue *curout = restorestack(L, outofs);
    int status = lj_gc2_root_lease_acquire(G(L), curedge, &snap, &lease, 0);
    if (status == LJ_GC2_TV_EDGE_VALID) {
      copyTVrel(L, curout, &snap);
      lj_state_stack_pubtv(L, L, curout);
      lj_gc2_lease_release(&lease);
      return restorestack(L, outofs);
    }
    lj_tab_wait_l(L);
  }
}

static LJ_AINLINE int api_index_is_envroot(int idx)
{
  return idx == LUA_GLOBALSINDEX || idx == LUA_ENVIRONINDEX;
}

typedef enum ApiIndexRefKind {
  API_INDEXREF_INVALID,
  API_INDEXREF_EDGE,
  API_INDEXREF_GLOBAL_ENV,
  API_INDEXREF_CFUNC_ENV
} ApiIndexRefKind;

typedef struct ApiIndexRef {
  cTValue *edge;
  GCfunc *fn;
  ptrdiff_t ofs;
  uint8_t kind;
  uint8_t stack;
} ApiIndexRef;

/* Resolve an API index before any temporary root changes L->top. In
** particular, two ordinary negative indices must both retain their original
** meaning, and GLOBALS/ENVIRON must retain separate authoritative source
** descriptors rather than two aliases of TG.tmptv. */
static void api_indexref_resolve(lua_State *L, int idx, ApiIndexRef *ref)
{
  cTValue *edge = NULL;
  memset(ref, 0, sizeof(*ref));
  if (idx > 0) {
    edge = L->base + (idx - 1);
    if (edge >= L->top) {
      ref->kind = API_INDEXREF_INVALID;
      return;
    }
  } else if (idx > LUA_REGISTRYINDEX) {
    lj_checkapi(idx != 0 && -idx <= L->top - L->base,
		"bad stack slot %d", idx);
    edge = L->top + idx;
  } else if (idx == LUA_GLOBALSINDEX) {
    ref->kind = API_INDEXREF_GLOBAL_ENV;
    return;
  } else if (idx == LUA_REGISTRYINDEX) {
    edge = registry(L);
  } else {
    GCfunc *fn = curr_func(L);
    uint32_t n;
    lj_checkapi(fn->c.gct == ~LJ_TFUNC && !isluafunc(fn),
		"calling frame is not a C function");
    if (idx == LUA_ENVIRONINDEX) {
      ref->kind = API_INDEXREF_CFUNC_ENV;
      ref->fn = fn;
      return;
    }
    n = (uint32_t)(LUA_GLOBALSINDEX - idx);
    if (n > lj_funcC_nupvalues(&fn->c)) {
      ref->kind = API_INDEXREF_INVALID;
      return;
    }
    edge = &fn->c.upvalue[n-1];
  }
  ref->kind = API_INDEXREF_EDGE;
  ref->edge = edge;
  ref->stack = (uint8_t)api_tv_on_stack(L, edge);
  ref->ofs = ref->stack ? savestack(L, (TValue *)(void *)edge) : 0;
}

static LJ_AINLINE int api_indexref_valid(const ApiIndexRef *ref)
{
  return ref->kind != API_INDEXREF_INVALID;
}

/* Capture a pre-resolved index into an already-enumerated stack root. */
static TValue *api_stackroot_capture_indexref(lua_State *L,
					       const ApiIndexRef *ref,
					       TValue *out)
{
  cTValue *edge;
  switch ((ApiIndexRefKind)ref->kind) {
  case API_INDEXREF_GLOBAL_ENV:
    return index2adr_envcapture(L, NULL, out, 1);
  case API_INDEXREF_CFUNC_ENV:
    return index2adr_envcapture(L, ref->fn, out, 1);
  case API_INDEXREF_EDGE:
    edge = ref->stack ? restorestack(L, ref->ofs) : ref->edge;
    return api_stackroot_capture_edge(L, edge, out);
  default:
    lj_assertL(0, "capture of invalid API index descriptor");
    return out;
  }
}

/* Append |nslot| published nil roots, then fill the first one from a
** descriptor resolved against the original stack shape. The extra slots stay
** enumerated for callers which need a result root and an overlap-safe call
** frame scratch slot. Capacity has already been checked. */
static TValue *api_stackroot_push_indexref(lua_State *L,
					    const ApiIndexRef *ref,
					    MSize nslot)
{
  ptrdiff_t outofs = savestack(L, L->top);
  MSize i;
  lj_assertL(nslot != 0 && api_indexref_valid(ref),
	     "bad API index-root reservation");
  for (i = 0; i < nslot; i++) {
    setnilV(L->top);
    lj_state_stack_pubtv(L, L, L->top);
    L->top++;
  }
  return api_stackroot_capture_indexref(L, ref, restorestack(L, outofs));
}

/* Capture a pseudo-index from its authoritative mutable GCRef, never from the
** shared TG scratch returned by index2adr(). The current C closure is retained
** by the claimed frame while its environment edge is admitted. */
static TValue *api_stackroot_capture_envindex(lua_State *L, int idx,
					       TValue *out)
{
  GCfunc *fn = NULL;
  lj_assertL(api_index_is_envroot(idx), "bad API environment pseudo-index");
  if (idx == LUA_ENVIRONINDEX) {
    fn = curr_func(L);
    lj_checkapi(fn->c.gct == ~LJ_TFUNC && !isluafunc(fn),
		"calling frame is not a C function");
  }
  return index2adr_envcapture(L, fn, out, 1);
}

/* Push an exact indexed value as a natural stack root. Ordinary negative
** indices are resolved before top moves, preserving receiver/key/value
** self-aliasing. Environment pseudo-indices bypass TG scratch and transfer
** directly from their authoritative mutable source. The caller has already
** reserved one stack slot. */
static TValue *api_stackroot_push_index(lua_State *L, int idx)
{
  TValue *edge = NULL;
  TValue *out;
  ptrdiff_t edgeofs = 0, outofs;
  int edgestack = 0;
  if (!api_index_is_envroot(idx)) {
    edge = index2adr(L, idx);
    edgestack = api_tv_on_stack(L, edge);
    if (edgestack)
      edgeofs = savestack(L, edge);
  }
  out = L->top;
  outofs = savestack(L, out);
  setnilV(out);
  lj_state_stack_pubtv(L, L, out);
  L->top++;
  out = restorestack(L, outofs);
  if (api_index_is_envroot(idx))
    return api_stackroot_capture_envindex(L, idx, out);
  if (edgestack)
    edge = restorestack(L, edgeofs);
  return api_stackroot_capture_edge(L, edge, out);
}

static uint32_t api_envroot_claimed(lua_State *errL, GCtab *env,
				    LJStateClaim *claim, ApiGCRoot *root)
{
  TValue envv;
  if (LJ_UNLIKELY(!lj_tg_root_anchor_reserve_nothrow(errL, L2TG(errL)))) {
    lj_state_dropclaim(claim);
    lj_err_mem(errL);
  }
  if (env)
    settabV(errL, &envv, env);
  else
    setnilV(&envv);
  (void)api_gcroot_push_reserved(errL, &envv, root);
  return root->idx;
}

static GCstr *api_str_new_rooted(lua_State *L, const char *str, size_t len,
				 ApiGCRoot *root)
{
  TValue tv;
  GCstr *s;
  if (LJ_UNLIKELY(!lj_tg_root_anchor_reserve_nothrow(L, L2TG(L))))
    lj_err_mem(L);
  s = lj_str_new(L, str, len);
  setstrV(L, &tv, s);
  (void)api_gcroot_push_reserved(L, &tv, root);
  return s;
}

static GCstr *api_str_newz_rooted(lua_State *L, const char *str,
				  ApiGCRoot *root)
{
  return api_str_new_rooted(L, str, strlen(str), root);
}

static void api_gcroot_replace(lua_State *L, ApiGCRoot *root, cTValue *tv)
{
  TValue *slot = lj_tg_root_anchor_slot_acq(root->tg, root->idx);
  lj_assertL(slot != NULL, "missing API GC root slot");
  copyTVrel(L, slot, tv);
  lj_gc_pubroot(L, slot);
}

typedef struct ApiStringView {
  const char *bytes;
  size_t len;
} ApiStringView;

static LJ_AINLINE int api_string_rescue_held(GCstr *str)
{
  return lj_str_canon_acq(str) == LJ_STR_CANON_LIVE ||
    lj_str_gc2_rescue_held(str, NULL);
}

static LJ_AINLINE void api_string_view(ApiStringView *view, GCstr *str)
{
  view->bytes = strdata(str);
  view->len = str->len;
}

typedef struct ApiStringRead {
  TGState *tg;
  LJGC2Lease lease;
  int leased;
} ApiStringRead;

static LJ_AINLINE void api_string_read_release(ApiStringRead *read)
{
  if (read->tg)
    lj_str_source_unpin(read->tg);
  else if (read->leased)
    lj_gc2_lease_release(&read->lease);
}

/* A claimed stack slot retains its body. A shared strong source needs a
** separate read scope before revalidation. Scalar copies need no arena read. */
static TValue *api_string_read_claimed(lua_State *L, int idx, TValue *snap,
				       ApiStringRead *read)
{
  TValue *o;
  read->tg = NULL;
  read->leased = 0;
  if (idx != LUA_REGISTRYINDEX && !index_iscupvalue(idx)) {
    o = index2adr_read(L, idx, snap);
  } else {
    global_State *g = G(L);
    o = index2adr(L, idx);
    lj_tv_load_acq(snap, o);
    if (!tvisstr(snap))
      return snap;
    read->tg = lj_str_source_pin(L, (GCstr *)(void *)gcval(snap));
    if (!read->tg) {
      /* A nested borrow may already occupy this actor's string pin. Retain
      ** the sampled body and confirm the source before inspecting its bytes. */
      if (lj_gc2_tv_lease_acquire(g, snap, &read->lease) !=
          LJ_GC2_TV_EDGE_VALID)
        return NULL;
      read->leased = 1;
    }
    if (tv_rawload_acq(o) != tv_rawload(snap)) {
      api_string_read_release(read);
      return NULL;
    }
    o = snap;
  }
  if (tvisstr(o) && !api_string_rescue_held(strV(o))) {
    api_string_read_release(read);
    return NULL;
  }
  return o;
}

/* The caller retains the source Lua value while borrowing returned bytes. */
static TValue *api_tolstring_read_claimed(lua_State *L, int idx, TValue *snap,
					 ApiStringView *view)
{
  ApiStringRead read;
  TValue *o = api_string_read_claimed(L, idx, snap, &read);
  if (o) {
    if (tvisstr(o))
      api_string_view(view, strV(o));
    api_string_read_release(&read);
  }
  return o;
}

/* Parse while the exact allocation is retained. Only scalar results escape
** the claim, so retrying a changing shared source can never expose old bytes. */
static void api_numeric_read(lua_State *L, int idx, TValue *out, int integer)
{
  for (;;) {
    LJStateClaim claim;
    ApiStringRead read;
    TValue snap;
    const TValue *o;
    api_checkclaim(L, &claim);
    o = api_string_read_claimed(L, idx, &snap, &read);
    if (LJ_LIKELY(o != NULL)) {
      if (tvisnumber(o) || tvisnil(o)) {
	copyTV(L, out, o);
      } else if (!tvisstr(o) ||
	  !(integer ? lj_strscan_number(strV(o), out) :
		      lj_strscan_num(strV(o), out))) {
	setboolV(out, 0);
      }
      api_string_read_release(&read);
      lj_state_dropclaim(&claim);
      return;
    }
    lj_state_dropclaim(&claim);
    lj_tab_wait_l(api_errstate(L));
  }
}

static int index2adr_storestr_noflush(lua_State *L, int idx, TValue *o,
				     cTValue *number, GCstr *str)
{
  if (index_iscupvalue(idx) || idx == LUA_REGISTRYINDEX) {
    TValue expect = *number, value;
    setstrV(L, &value, str);
    o = index2adr(L, idx);
    if (!lj_tv_cas(o, &expect, &value))
      return 0;
    if (idx == LUA_REGISTRYINDEX)
      lj_gc_pubroot(L, o);
    else
      lj_gc_pubobjtv(L, curr_func(L), &value);
  } else {
    setstrV(L, o, str);
    lj_state_stack_pubtv(L, L, o);
  }
  return 1;
}

static int api_tolstring_claimed(lua_State *L, int idx, ApiStringView *view)
{
  for (;;) {
    LJStateClaim claim;
    ApiGCRoot root = { NULL, 0 };
    TValue snap, numtv;
    TValue *o;
    GCstr *s;
    api_checkclaim(L, &claim);
    o = api_tolstring_read_claimed(L, idx, &snap, view);
    if (LJ_UNLIKELY(!o)) {
      lj_state_dropclaim(&claim);
      lj_tab_wait_l(api_errstate(L));
      continue;
    }
    if (LJ_LIKELY(tvisstr(o))) {
      lj_state_dropclaim(&claim);
      return API_TOSTR_OK;
    }
    if (!tvisnumber(o)) {
      int status = tvisnil(o) ? API_TOSTR_NIL : API_TOSTR_BAD;
      lj_state_dropclaim(&claim);
      return status;
    }
    copyTV(L, &numtv, o);
    lj_state_dropclaim(&claim);

    {
      lua_State *errL = api_errstate(L);
      TValue strtv;
      lj_gc_check(errL);
      if (LJ_UNLIKELY(!lj_tg_root_anchor_reserve_nothrow(errL,
							 L2TG(errL))))
	lj_err_mem(errL);
      s = lj_strfmt_number(errL, &numtv);
      setstrV(errL, &strtv, s);
      (void)api_gcroot_push_reserved(errL, &strtv, &root);
    }

    if (!lj_state_tryclaim(L, lj_thr_api_id(G(L)), &claim)) {
      api_gcroot_release(&root);
      lj_err_callermsg(api_errstate(L), "thread busy");
    }
    o = api_tolstring_read_claimed(L, idx, &snap, view);
    if (LJ_UNLIKELY(!o)) {
      lj_state_dropclaim(&claim);
      api_gcroot_release(&root);
      lj_tab_wait_l(api_errstate(L));
      continue;
    }
    if (tvisstr(o)) {
      lj_state_dropclaim(&claim);
      api_gcroot_release(&root);
      return API_TOSTR_OK;
    }
    if (tvisnumber(o)) {
      if (tv_rawload_acq(o) == tv_rawload(&numtv)) {
	if (index_iscupvalue(idx) && lj_trace_hasany(G(L))) {
	  lj_state_dropclaim(&claim);
	  api_gcroot_release(&root);
	  api_trace_flush_mutation(api_errstate(L));
	  continue;
	}
	if (api_string_rescue_held(s) &&
	    index2adr_storestr_noflush(L, idx, o, &numtv, s)) {
	  api_string_view(view, s);
	  lj_state_dropclaim(&claim);
	  api_gcroot_release(&root);
	  return API_TOSTR_OK;
	}
      }
      lj_state_dropclaim(&claim);
      api_gcroot_release(&root);
      continue;
    } else {
      int status = tvisnil(o) ? API_TOSTR_NIL : API_TOSTR_BAD;
      lj_state_dropclaim(&claim);
      api_gcroot_release(&root);
      return status;
    }
  }
}

static TValue *index2adr_stack(lua_State *L, int idx)
{
  if (idx > 0) {
    TValue *o = L->base + (idx - 1);
    if (o < L->top) {
      return o;
    } else {
      lj_checkapi(0, "invalid stack slot %d", idx);
      return niltv(L);
    }
    return o < L->top ? o : niltv(L);
  } else {
    lj_checkapi(idx != 0 && -idx <= L->top - L->base,
		"invalid stack slot %d", idx);
    return L->top + idx;
  }
}

static GCtab *getcurrenv(lua_State *L)
{
  GCfunc *fn = curr_func(L);
  return fn->c.gct == ~LJ_TFUNC ? lj_func_env_acq(fn) :
				  lj_state_env_acq(L);
}

static lua_State *api_errstate(lua_State *L)
{
  TGState *tg = lj_thr_api_tg(G(L));
  lua_State *cur = tg ? lj_tg_load_cur_L(tg) : lj_tg_cur_L(G(L));
  return cur && G(cur) == G(L) ? cur : L;
}

static void api_checkclaim(lua_State *L, LJStateClaim *claim)
{
  if (!lj_state_tryclaim(L, lj_thr_api_id(G(L)), claim))
    lj_err_callermsg(api_errstate(L), "thread busy");
}

/* Collect before sampling the constructor's environment, arguments or roots.
** A finalizer can call Lua again or throw. Return any temporary claim on a
** suspended target and run the collector on this caller's stack. */
static void api_check_allocation(lua_State *L)
{
  if (LJ_UNLIKELY(lj_gc_should_step(G(L)))) {
    LJStateClaim claim;
    lua_State *errL;
    api_checkclaim(L, &claim);
    errL = api_errstate(L);
    lj_state_dropclaim(&claim);
    lj_gc_step_top(errL);
  }
}

static void api_checkstack1_claimed(lua_State *L, lua_State *errL,
				    LJStateClaim *claim)
{
  if ((mref(L->maxstack, char) - (char *)L->top) <=
      (ptrdiff_t)sizeof(TValue)) {
    int status = lj_state_cpgrowstack(L, 1);
    if (status != LUA_OK) {
      if (L->top > L->base) L->top--;
      lj_state_dropresumeclaim(claim);
      lj_err_callermsg(errL, status == LUA_ERRMEM ?
		       "not enough memory" : "stack overflow");
    }
  }
}

/* api_checkclaim() uses tryclaim rather than resumeclaim and therefore does
** not save/replace an ownerless coroutine's tg_hint. Its failure cleanup must
** only release ownership; dropresumeclaim() would incorrectly clear an
** existing hint. */
static void api_checkstack1_preclaimed(lua_State *L, lua_State *errL,
				       LJStateClaim *claim)
{
  if ((mref(L->maxstack, char) - (char *)L->top) <=
      (ptrdiff_t)sizeof(TValue)) {
    int status = lj_state_cpgrowstack(L, 1);
    if (status != LUA_OK) {
      if (L->top > L->base) L->top--;
      lj_state_dropclaim(claim);
      lj_err_callermsg(errL, status == LUA_ERRMEM ?
		       "not enough memory" : "stack overflow");
    }
  }
}

static void api_checkstack1_gcroot_claimed(lua_State *L, lua_State *errL,
					   LJStateClaim *claim,
					   ApiGCRoot *root)
{
  if ((mref(L->maxstack, char) - (char *)L->top) <=
      (ptrdiff_t)sizeof(TValue)) {
    int status = lj_state_cpgrowstack(L, 1);
    if (status != LUA_OK) {
      if (L->top > L->base) L->top--;
      lj_state_dropresumeclaim(claim);
      api_gcroot_release(root);
      lj_err_callermsg(errL, status == LUA_ERRMEM ?
		       "not enough memory" : "stack overflow");
    }
  }
}

#if defined(LJ_API_ROOT_TEST_HELPERS)
typedef void (*LJApiRawMetatablePublishHook)(lua_State *L, TValue *result);
static LJApiRawMetatablePublishHook api_test_raw_mt_publish_hook;
static uint32_t api_test_field_key_fail_after;

void lj_api_test_set_raw_mt_publish_hook(LJApiRawMetatablePublishHook hook)
{
  api_test_raw_mt_publish_hook = hook;
}

void lj_api_test_fail_field_key_alloc(uint32_t nth)
{
  api_test_field_key_fail_after = nth;
}

static void api_test_field_key_alloc(lua_State *L)
{
  if (api_test_field_key_fail_after != 0 &&
      --api_test_field_key_fail_after == 0)
    lj_err_mem(L);
}

static void api_test_raw_mt_publish(lua_State *L, TValue *result)
{
  LJApiRawMetatablePublishHook hook = api_test_raw_mt_publish_hook;
  if (hook) {
    api_test_raw_mt_publish_hook = NULL;
    hook(L, result);
  }
}
#else
#define api_test_raw_mt_publish(L, result) ((void)(L), (void)(result))
#define api_test_field_key_alloc(L) ((void)(L))
#endif

/* Transfer the raw metatable of an authoritative object root into an
** enumerated result root. Object and result may alias: the object is replaced
** only after every retry and exact metatable admission has completed. This is
** deliberately raw; lua_getmetatable() must not apply __metatable hiding. */
static TValue *api_getmt_raw_rooted(lua_State *L, cTValue *objroot,
				     TValue *outroot)
{
  ptrdiff_t outofs = savestack(L, outroot);
  TValue *out;
  lj_assertL(api_tv_on_stack(L, objroot) && api_tv_on_stack(L, outroot),
             "raw metatable API roots must be stack slots");
  out = lj_meta_getmt_raw_rooted(L, objroot, outroot);
  if (tvistab(out))
    api_test_raw_mt_publish(L, out);
  return restorestack(L, outofs);
}

typedef struct ApiResumeError {
  lua_State *L;
  ptrdiff_t topofs;
  uint8_t active;
} ApiResumeError;

/* Reserve carrier capacity before acquiring an ownerless target. Do not
** change errL->top yet: errL can still alias L and negative API indices must
** retain their original meaning until resumeclaim proves the target was
** temporarily acquired. */
static void api_resume_error_reserve(lua_State *L, lua_State *errL,
				     ApiResumeError *error)
{
  memset(error, 0, sizeof(*error));
  if (errL == L)
    return;
  if ((mref(errL->maxstack, char) - (char *)errL->top) <=
      (ptrdiff_t)sizeof(TValue))
    lj_state_growstack(errL, 1);  /* No target claim is live yet. */
  error->L = errL;
  error->topofs = savestack(errL, errL->top);
}

static void api_resume_error_activate(ApiResumeError *error)
{
  TValue *slot;
  if (!error->L)
    return;
  slot = restorestack(error->L, error->topofs);
  if (error->L->top != slot)
    abort();
  setnilV(slot);
  lj_state_stack_pubtv(error->L, error->L, slot);
  error->L->top = slot+1;
  error->active = 1;
}

static void api_resume_error_discard(ApiResumeError *error)
{
  if (error->active) {
    error->L->top = restorestack(error->L, error->topofs);
    error->active = 0;
  }
}

static void api_resumeclaim_prepare(lua_State *L, lua_State *errL,
				    LJStateClaim *claim,
				    ApiResumeError *error)
{
  api_resume_error_reserve(L, errL, error);
  if (!lj_state_resumeclaim(L, lj_thr_api_id(G(L)), claim))
    lj_err_callermsg(errL, "thread busy");
  if (claim->release)
    api_resume_error_activate(error);
}

/* Restore the suspended target before the caller can run its error handler.
** Even a successful metamethod can catch an inner error which cleared status. */
static int api_vm_finish_claimed(lua_State *L, lua_State *errL,
                                 LJStateClaim *claim, ApiResumeError *error,
                                 LJStateResumeBoundary *boundary,
                                 ptrdiff_t entrytopofs, uint8_t savedstatus,
                                 int status)
{
  L->status = savedstatus;
  if (status != LUA_OK) {
    TValue *dst;
    if (!error->active || errL == L) {
      /* There is no distinct protected caller to receive this error. This is
      ** the legacy terminal panic path; retain claim authority while it runs. */
      lj_state_resumeboundary_restore(claim, boundary, status);
      lj_err_throw(L, status);
    }
    lj_assertL(L->top > restorestack(L, entrytopofs),
	       "protected API operation lost its error value");
    dst = restorestack(errL, error->topofs);
    copyTVrel(errL, dst, L->top-1);
    lj_state_stack_pubtv(L, errL, dst);
    L->top = restorestack(L, entrytopofs);
    lj_state_resumeboundary_restore(claim, boundary, status);
    lj_state_dropresumeclaim(claim);
    error->active = 0;  /* The caller's protected unwind owns this slot now. */
    errL->top = dst+1;
    return status;
  }
  lj_state_resumeboundary_restore(claim, boundary, status);
  return LUA_OK;
}

/* Run only the allocation/wait/error-capable preparation which precedes an
** actual metamethod call. A temporary ownerless claim gets its own protected
** C frame. If that frame catches an error, transfer the exact error TValue to
** the pre-reserved caller stack before restoring and releasing the target.
** Already-owned states execute directly and retain the ordinary throw path. */
static int api_vm_prepare_entry_claimed(lua_State *L, lua_State *errL,
					LJStateClaim *claim,
					ApiResumeError *error,
					ptrdiff_t entrytopofs, void *ud,
					lua_CPFunction cp)
{
  LJStateResumeBoundary boundary;
  void *cframe;
  uint8_t savedstatus;
  int status;
  if (!claim->release) {
    (void)cp(L, NULL, ud);
    return LUA_OK;
  }
  cframe = L->cframe;
  savedstatus = L->status;
  lj_state_resumeboundary_begin(claim, &boundary);
  status = lj_vm_cpcall(L, NULL, ud, cp);
  if (L->cframe != cframe)
    abort();
  return api_vm_finish_claimed(L, errL, claim, error, &boundary,
                               entrytopofs, savedstatus, status);
}

static int api_vm_prepare_claimed(lua_State *L, lua_State *errL,
				  LJStateClaim *claim,
				  ApiResumeError *error, void *ud,
				  lua_CPFunction cp)
{
  return api_vm_prepare_entry_claimed(L, errL, claim, error,
				      savestack(L, L->top), ud, cp);
}

/* Protected actual-call edge for the ownerless rooted meta APIs below. Keep
** the caller carrier live until the call has completed: pcall leaves both the
** physical TG current-state mirror and any caught error on the target. */
static int api_vm_call_prepared_claimed(lua_State *L, TValue *base, int nres1,
					LJStateClaim *claim,
					ApiResumeError *error,
					lua_State *errL,
					ptrdiff_t entrytopofs)
{
  LJStateResumeBoundary boundary;
  void *cframe;
  uint8_t savedstatus;
  int status;
  if (!claim->release) {
    lj_vm_call(L, base, nres1);
    return LUA_OK;
  }
  cframe = L->cframe;
  savedstatus = L->status;
  lj_state_resumeboundary_begin(claim, &boundary);
  {
    global_State *g = G(L);
    uint8_t oldh = hook_save(g);
    status = lj_vm_pcall_unwind(L, base, nres1, 0);
    if (status)
      hook_restore(g, oldh);
  }
  if (L->cframe != cframe)
    abort();
  return api_vm_finish_claimed(L, errL, claim, error, &boundary,
                               entrytopofs, savedstatus, status);
}

/* -- Miscellaneous API functions ----------------------------------------- */

LUA_API int lua_status(lua_State *L)
{
  LJStateClaim claim;
  uint32_t tid = lj_thr_api_id(G(L));
  int status;
  if (!lj_state_tryclaim(L, tid, &claim))
    lj_err_callermsg(api_errstate(L), "thread busy");
  status = L->status;
  lj_state_dropclaim(&claim);
  return status;
}

LUA_API int lua_checkstack(lua_State *L, int size)
{
  LJStateClaim claim;
  if (!lj_state_resumeclaim(L, lj_thr_api_id(G(L)), &claim))
    lj_err_callermsg(api_errstate(L), "thread busy");
  if (size > LUAI_MAXCSTACK || (L->top - L->base + size) > LUAI_MAXCSTACK) {
    lj_state_dropresumeclaim(&claim);
    return 0;  /* Stack overflow. */
  } else if (size > 0) {
    int avail = (int)(mref(L->maxstack, TValue) - L->top);
    if (size > avail &&
	lj_state_cpgrowstack(L, (MSize)(size - avail)) != LUA_OK) {
      L->top--;
      lj_state_dropresumeclaim(&claim);
      return 0;  /* Out of memory. */
    }
  }
  lj_state_dropresumeclaim(&claim);
  return 1;
}

LUALIB_API void luaL_checkstack(lua_State *L, int size, const char *msg)
{
  if (!lua_checkstack(L, size))
    lj_err_callerv(L, LJ_ERR_STKOVM, msg);
}

LUA_API void lua_xmove(lua_State *L, lua_State *to, int n)
{
  LJStateClaim fromclaim, toclaim;
  TValue *f, *t;
  uint32_t tid;
  lua_State *errL;
  if (L == to) return;
  lj_checkapi(G(L) == G(to), "move across global states");
  tid = lj_thr_api_id(G(L));
  errL = api_errstate(L);
  if (!lj_state_tryclaim(to, tid, &toclaim))
    lj_err_callermsg(errL, "thread busy");
  if (!lj_state_tryclaim(L, tid, &fromclaim)) {
    lj_state_dropclaim(&toclaim);
    lj_err_callermsg(errL, "thread busy");
  }
  lj_checkapi_slot(n);
  if ((mref(to->maxstack, char) - (char *)to->top) <=
      (ptrdiff_t)n*(ptrdiff_t)sizeof(TValue)) {
    int status = lj_state_cpgrowstack(to, (MSize)n);
    if (status != LUA_OK) {
      if (to->top > to->base) to->top--;
      lj_state_dropclaim(&fromclaim);
      lj_state_dropclaim(&toclaim);
      lj_err_callermsg(errL, status == LUA_ERRMEM ?
			     "not enough memory" : "stack overflow");
    }
  }
  f = L->top;
  t = to->top = to->top + n;
  while (--n >= 0) {
    copyTV(to, --t, --f);
    lj_state_stack_pubtv(L, to, t);
  }
  L->top = f;
  lj_state_dropclaim(&fromclaim);
  lj_state_dropclaim(&toclaim);
}

LUA_API const lua_Number *lua_version(lua_State *L)
{
  static const lua_Number version = LUA_VERSION_NUM;
  UNUSED(L);
  return &version;
}

/* -- Stack manipulation -------------------------------------------------- */

LUA_API int lua_gettop(lua_State *L)
{
  LJStateClaim claim;
  int top;
  if (!lj_state_tryclaim(L, lj_thr_api_id(G(L)), &claim))
    lj_err_callermsg(api_errstate(L), "thread busy");
  top = (int)(L->top - L->base);
  lj_state_dropclaim(&claim);
  return top;
}

LUA_API void lua_settop(lua_State *L, int idx)
{
  LJStateClaim claim;
  lua_State *errL = api_errstate(L);
  if (!lj_state_resumeclaim(L, lj_thr_api_id(G(L)), &claim))
    lj_err_callermsg(errL, "thread busy");
  if (idx >= 0) {
    lj_checkapi(idx <= tvref(L->maxstack) - L->base, "bad stack slot %d", idx);
    if (L->base + idx > L->top) {
      if (L->base + idx >= tvref(L->maxstack)) {
	int status = lj_state_cpgrowstack(L,
		      (MSize)idx - (MSize)(L->top - L->base));
	if (status != LUA_OK) {
	  if (L->top > L->base) L->top--;
	  lj_state_dropresumeclaim(&claim);
	  lj_err_callermsg(errL, status == LUA_ERRMEM ?
			   "not enough memory" : "stack overflow");
	}
      }
      do { setnilV(L->top++); } while (L->top < L->base + idx);
    } else {
      L->top = L->base + idx;
    }
  } else {
    lj_checkapi(-(idx+1) <= (L->top - L->base), "bad stack slot %d", idx);
    L->top += idx+1;  /* Shrinks top (idx < 0). */
  }
  (void)lj_tg_stack_dirty_epoch_add_rlx(L2TG(L), 1);
  lj_state_dropresumeclaim(&claim);
}

LUA_API void lua_remove(lua_State *L, int idx)
{
  LJStateClaim claim;
  TValue *p;
  if (!lj_state_tryclaim(L, lj_thr_api_id(G(L)), &claim))
    lj_err_callermsg(api_errstate(L), "thread busy");
  p = index2adr_stack(L, idx);
  while (++p < L->top) copyTV(L, p-1, p);
  L->top--;
  lj_state_stack_pubrange(L, L);
  lj_state_dropclaim(&claim);
}

LUA_API void lua_insert(lua_State *L, int idx)
{
  LJStateClaim claim;
  TValue *q, *p;
  if (!lj_state_tryclaim(L, lj_thr_api_id(G(L)), &claim))
    lj_err_callermsg(api_errstate(L), "thread busy");
  p = index2adr_stack(L, idx);
  for (q = L->top; q > p; q--) copyTV(L, q, q-1);
  copyTV(L, p, L->top);
  lj_state_stack_pubrange(L, L);
  lj_state_dropclaim(&claim);
}

static void copy_slot(lua_State *L, TValue *f, int idx)
{
  if (idx == LUA_GLOBALSINDEX) {
    GCtab *t;
    lj_checkapi(tvistab(f), "stack slot %d is not a table", idx);
    t = tabV(f);
    api_trace_flush_mutation(L);
    /* NOBARRIER: A thread (i.e. L) is never black. */
    lj_state_env_rel(L, t);
  } else if (idx == LUA_ENVIRONINDEX) {
    GCfunc *fn = curr_func(L);
    GCtab *t;
    if (fn->c.gct != ~LJ_TFUNC)
      lj_err_msg(L, LJ_ERR_NOENV);
    lj_checkapi(tvistab(f), "stack slot %d is not a table", idx);
    t = tabV(f);
    api_trace_flush_mutation(L);
    lj_func_env_rel(fn, t);
    lj_gc_pubobjobj(L, fn, t);
  } else {
    TValue *o = index2adr_check(L, idx);
    if (idx == LUA_REGISTRYINDEX) {
      lj_gc_pubroot(L, f);
      UNUSED(o);
      lj_registry_store_rel(L, f);
    } else if (idx < LUA_GLOBALSINDEX) {
      UNUSED(o);
      index2adr_cupvalue_store_rel(L, idx, f);
    } else {
      copyTV(L, o, f);
      lj_state_stack_pubtv(L, L, o);
    }
  }
}

LUA_API void lua_replace(lua_State *L, int idx)
{
  LJStateClaim claim;
  if (!lj_state_tryclaim(L, lj_thr_api_id(G(L)), &claim))
    lj_err_callermsg(api_errstate(L), "thread busy");
  lj_checkapi_slot(1);
  copy_slot(L, L->top - 1, idx);
  L->top--;
  lj_state_dropclaim(&claim);
}

LUA_API void lua_copy(lua_State *L, int fromidx, int toidx)
{
  LJStateClaim claim;
  TValue snap;
  if (!lj_state_tryclaim(L, lj_thr_api_id(G(L)), &claim))
    lj_err_callermsg(api_errstate(L), "thread busy");
  copy_slot(L, index2adr_read(L, fromidx, &snap), toidx);
  lj_state_dropclaim(&claim);
}

LUA_API void lua_pushvalue(lua_State *L, int idx)
{
  lua_State *errL = api_errstate(L);
  for (;;) {
    LJStateClaim claim;
    ApiStringRead read;
    TValue snap;
    TValue *o;
    if (!lj_state_resumeclaim(L, lj_thr_api_id(G(L)), &claim))
      lj_err_callermsg(errL, "thread busy");
    api_checkstack1_claimed(L, errL, &claim);
    o = api_string_read_claimed(L, idx, &snap, &read);
    if (LJ_LIKELY(o != NULL)) {
      copyTV(L, L->top, o);
      lj_state_stack_pubtv(L, L, L->top);
      L->top++;
      api_string_read_release(&read);
      lj_state_dropresumeclaim(&claim);
      return;
    }
    lj_state_dropresumeclaim(&claim);
    lj_tab_wait_l(errL);
  }
}

/* -- Stack getters ------------------------------------------------------- */

LUA_API int lua_type(lua_State *L, int idx)
{
  LJStateClaim claim;
  TValue snap;
  cTValue *o;
  int tt;
  api_checkclaim(L, &claim);
  o = index2adr_read(L, idx, &snap);
  if (tvisnumber(o)) {
    tt = LUA_TNUMBER;
  } else if (o == niltv(L)) {
    tt = LUA_TNONE;
  } else {  /* Magic internal/external tag conversion. ORDER LJ_T */
    uint32_t t = ~itype(o);
#if LJ_64
    tt = (int)((U64x(75a06,98042110) >> 4*t) & 15u);
#else
    tt = (int)(((t < 8 ? 0x98042110u : 0x75a06u) >> 4*(t&7)) & 15u);
#endif
    lj_assertL(tt != LUA_TNIL || tvisnil(o), "bad tag conversion");
  }
  lj_state_dropclaim(&claim);
  return tt;
}

LUALIB_API void luaL_checktype(lua_State *L, int idx, int tt)
{
  if (lua_type(L, idx) != tt)
    lj_err_argt(L, idx, tt);
}

LUALIB_API void luaL_checkany(lua_State *L, int idx)
{
  LJStateClaim claim;
  TValue snap;
  cTValue *o;
  api_checkclaim(L, &claim);
  o = index2adr_read(L, idx, &snap);
  lj_state_dropclaim(&claim);
  if (o == niltv(L))
    lj_err_arg(L, idx, LJ_ERR_NOVAL);
}

LUA_API const char *lua_typename(lua_State *L, int t)
{
  UNUSED(L);
  return lj_obj_typename[t+1];
}

LUA_API int lua_iscfunction(lua_State *L, int idx)
{
  LJStateClaim claim;
  TValue snap;
  cTValue *o;
  int ok;
  api_checkclaim(L, &claim);
  o = index2adr_read(L, idx, &snap);
  ok = tvisfunc(o) && !isluafunc(funcV(o));
  lj_state_dropclaim(&claim);
  return ok;
}

LUA_API int lua_isnumber(lua_State *L, int idx)
{
  TValue number;
  api_numeric_read(L, idx, &number, 1);
  return tvisnumber(&number);
}

LUA_API int lua_isstring(lua_State *L, int idx)
{
  LJStateClaim claim;
  TValue snap;
  cTValue *o;
  int ok;
  api_checkclaim(L, &claim);
  o = index2adr_read(L, idx, &snap);
  ok = (tvisstr(o) || tvisnumber(o));
  lj_state_dropclaim(&claim);
  return ok;
}

LUA_API int lua_isuserdata(lua_State *L, int idx)
{
  LJStateClaim claim;
  TValue snap;
  cTValue *o;
  int ok;
  api_checkclaim(L, &claim);
  o = index2adr_read(L, idx, &snap);
  ok = (tvisudata(o) || tvislightud(o));
  lj_state_dropclaim(&claim);
  return ok;
}

typedef struct ApiComparePrepare {
  ApiIndexRef ref1, ref2;
  ptrdiff_t topofs;
  ptrdiff_t callbaseofs;
  int idx1, idx2;
  int ok;
  uint8_t call;
} ApiComparePrepare;

static TValue *api_rawequal_prepare_cp(lua_State *L, lua_CFunction dummy,
				       void *ud)
{
  ApiComparePrepare *ctx = (ApiComparePrepare *)ud;
  TValue *o1, *o2;
  UNUSED(dummy);
  api_indexref_resolve(L, ctx->idx1, &ctx->ref1);
  api_indexref_resolve(L, ctx->idx2, &ctx->ref2);
  if (!api_indexref_valid(&ctx->ref1) ||
      !api_indexref_valid(&ctx->ref2)) {
    ctx->ok = 0;
    return NULL;
  }
  if ((mref(L->maxstack, char) - (char *)L->top) <=
      2*(ptrdiff_t)sizeof(TValue))
    lj_state_growstack(L, 2);
  ctx->topofs = savestack(L, L->top);
  (void)api_stackroot_push_indexref(L, &ctx->ref1, 1);
  (void)api_stackroot_push_indexref(L, &ctx->ref2, 1);
  o1 = restorestack(L, ctx->topofs);
  o2 = o1+1;
  ctx->ok = lj_obj_equal(o1, o2);
  L->top = o1;
  return NULL;
}

static TValue *api_equal_prepare_cp(lua_State *L, lua_CFunction dummy,
				    void *ud)
{
  ApiComparePrepare *ctx = (ApiComparePrepare *)ud;
  TValue *o1, *o2;
  UNUSED(dummy);
  api_indexref_resolve(L, ctx->idx1, &ctx->ref1);
  api_indexref_resolve(L, ctx->idx2, &ctx->ref2);
  if (!api_indexref_valid(&ctx->ref1) ||
      !api_indexref_valid(&ctx->ref2)) {
    ctx->ok = 0;
    return NULL;
  }
  if ((mref(L->maxstack, char) - (char *)L->top) <=
      2*(ptrdiff_t)sizeof(TValue))
    lj_state_growstack(L, 2);
  ctx->topofs = savestack(L, L->top);
  (void)api_stackroot_push_indexref(L, &ctx->ref1, 1);
  (void)api_stackroot_push_indexref(L, &ctx->ref2, 1);
  o1 = restorestack(L, ctx->topofs);
  o2 = o1+1;
  if (tvisint(o1) && tvisint(o2)) {
    ctx->ok = intV(o1) == intV(o2);
  } else if (tvisnumber(o1) && tvisnumber(o2)) {
    ctx->ok = numberVnum(o1) == numberVnum(o2);
  } else if (itype(o1) != itype(o2)) {
    ctx->ok = 0;
  } else if (tvispri(o1)) {
    ctx->ok = 1;
  } else if (gcrefeq(o1->gcr, o2->gcr)) {
    ctx->ok = 1;
  } else if (!tvistabud(o1)) {
    ctx->ok = 0;
  } else {
    TValue *base = lj_meta_equal_rooted(L, o1, o2, 0);
    if ((uintptr_t)base <= 1) {
      ctx->ok = (int)(uintptr_t)base;
    } else {
      L->top = base+2;
      ctx->callbaseofs = savestack(L, base);
      ctx->call = 1;
      return NULL;
    }
  }
  L->top = restorestack(L, ctx->topofs);
  return NULL;
}

static TValue *api_lessthan_prepare_cp(lua_State *L, lua_CFunction dummy,
				       void *ud)
{
  ApiComparePrepare *ctx = (ApiComparePrepare *)ud;
  TValue *o1, *o2;
  UNUSED(dummy);
  api_indexref_resolve(L, ctx->idx1, &ctx->ref1);
  api_indexref_resolve(L, ctx->idx2, &ctx->ref2);
  if (!api_indexref_valid(&ctx->ref1) ||
      !api_indexref_valid(&ctx->ref2)) {
    ctx->ok = 0;
    return NULL;
  }
  if ((mref(L->maxstack, char) - (char *)L->top) <=
      2*(ptrdiff_t)sizeof(TValue))
    lj_state_growstack(L, 2);
  ctx->topofs = savestack(L, L->top);
  (void)api_stackroot_push_indexref(L, &ctx->ref1, 1);
  (void)api_stackroot_push_indexref(L, &ctx->ref2, 1);
  o1 = restorestack(L, ctx->topofs);
  o2 = o1+1;
  if (tvisint(o1) && tvisint(o2)) {
    ctx->ok = intV(o1) < intV(o2);
  } else if (tvisnumber(o1) && tvisnumber(o2)) {
    ctx->ok = numberVnum(o1) < numberVnum(o2);
  } else {
    TValue *base = lj_meta_comp_rooted(L, o1, o2, 0);
    if ((uintptr_t)base <= 1) {
      ctx->ok = (int)(uintptr_t)base;
    } else {
      L->top = base+2;
      ctx->callbaseofs = savestack(L, base);
      ctx->call = 1;
      return NULL;
    }
  }
  L->top = restorestack(L, ctx->topofs);
  return NULL;
}

LUA_API int lua_rawequal(lua_State *L, int idx1, int idx2)
{
  LJStateClaim claim;
  ApiResumeError error;
  ApiComparePrepare ctx;
  lua_State *errL = api_errstate(L);
  int status;
  memset(&ctx, 0, sizeof(ctx));
  ctx.idx1 = idx1;
  ctx.idx2 = idx2;
  api_resumeclaim_prepare(L, errL, &claim, &error);
  status = api_vm_prepare_claimed(L, errL, &claim, &error, &ctx,
				  api_rawequal_prepare_cp);
  if (status)
    lj_err_propagate(errL, status);
  api_resume_error_discard(&error);
  lj_state_dropresumeclaim(&claim);
  return ctx.ok;
}

LUA_API int lua_equal(lua_State *L, int idx1, int idx2)
{
  LJStateClaim claim;
  ApiResumeError error;
  ApiComparePrepare ctx;
  lua_State *errL = api_errstate(L);
  int status;
  memset(&ctx, 0, sizeof(ctx));
  ctx.idx1 = idx1;
  ctx.idx2 = idx2;
  api_resumeclaim_prepare(L, errL, &claim, &error);
  status = api_vm_prepare_claimed(L, errL, &claim, &error, &ctx,
				  api_equal_prepare_cp);
  if (status)
    lj_err_propagate(errL, status);
  if (ctx.call) {
    TValue *base = restorestack(L, ctx.callbaseofs);
    status = api_vm_call_prepared_claimed(L, base, 1+1, &claim, &error,
					  errL, ctx.topofs);
    if (status)
      lj_err_propagate(errL, status);
    L->top -= 2+LJ_FR2;
    ctx.ok = tvistruecond(L->top+1+LJ_FR2);
    L->top = restorestack(L, ctx.topofs);
  }
  api_resume_error_discard(&error);
  lj_state_dropresumeclaim(&claim);
  return ctx.ok;
}

LUA_API int lua_lessthan(lua_State *L, int idx1, int idx2)
{
  LJStateClaim claim;
  ApiResumeError error;
  ApiComparePrepare ctx;
  lua_State *errL = api_errstate(L);
  int status;
  memset(&ctx, 0, sizeof(ctx));
  ctx.idx1 = idx1;
  ctx.idx2 = idx2;
  api_resumeclaim_prepare(L, errL, &claim, &error);
  status = api_vm_prepare_claimed(L, errL, &claim, &error, &ctx,
				  api_lessthan_prepare_cp);
  if (status)
    lj_err_propagate(errL, status);
  if (ctx.call) {
    TValue *base = restorestack(L, ctx.callbaseofs);
    status = api_vm_call_prepared_claimed(L, base, 1+1, &claim, &error,
					  errL, ctx.topofs);
    if (status)
      lj_err_propagate(errL, status);
    L->top -= 2+LJ_FR2;
    ctx.ok = tvistruecond(L->top+1+LJ_FR2);
    L->top = restorestack(L, ctx.topofs);
  }
  api_resume_error_discard(&error);
  lj_state_dropresumeclaim(&claim);
  return ctx.ok;
}

LUA_API lua_Number lua_tonumberx(lua_State *L, int idx, int *ok)
{
  TValue number;
  int isnum;
  api_numeric_read(L, idx, &number, 0);
  isnum = tvisnumber(&number);
  if (ok) *ok = isnum;
  return isnum ? numberVnum(&number) : 0;
}

LUA_API lua_Number lua_tonumber(lua_State *L, int idx)
{
  return lua_tonumberx(L, idx, NULL);
}

LUALIB_API lua_Number luaL_checknumber(lua_State *L, int idx)
{
  TValue number;
  api_numeric_read(L, idx, &number, 0);
  if (!tvisnumber(&number))
    lj_err_argt(L, idx, LUA_TNUMBER);
  return numberVnum(&number);
}

LUALIB_API lua_Number luaL_optnumber(lua_State *L, int idx, lua_Number def)
{
  TValue number;
  api_numeric_read(L, idx, &number, 0);
  if (tvisnil(&number))
    return def;
  if (!tvisnumber(&number))
    lj_err_argt(L, idx, LUA_TNUMBER);
  return numberVnum(&number);
}

static LJ_AINLINE lua_Integer api_integer_value(cTValue *o)
{
  return tvisint(o) ? intV(o) : lj_num2int_type(numV(o), lua_Integer);
}

LUA_API lua_Integer lua_tointegerx(lua_State *L, int idx, int *ok)
{
  TValue number;
  int isnum;
  api_numeric_read(L, idx, &number, 1);
  isnum = tvisnumber(&number);
  if (ok) *ok = isnum;
  return isnum ? api_integer_value(&number) : 0;
}

LUA_API lua_Integer lua_tointeger(lua_State *L, int idx)
{
  return lua_tointegerx(L, idx, NULL);
}

LUALIB_API lua_Integer luaL_checkinteger(lua_State *L, int idx)
{
  TValue number;
  api_numeric_read(L, idx, &number, 1);
  if (!tvisnumber(&number))
    lj_err_argt(L, idx, LUA_TNUMBER);
  return api_integer_value(&number);
}

LUALIB_API lua_Integer luaL_optinteger(lua_State *L, int idx, lua_Integer def)
{
  TValue number;
  api_numeric_read(L, idx, &number, 1);
  if (tvisnil(&number))
    return def;
  if (!tvisnumber(&number))
    lj_err_argt(L, idx, LUA_TNUMBER);
  return api_integer_value(&number);
}

LUA_API int lua_toboolean(lua_State *L, int idx)
{
  LJStateClaim claim;
  TValue snap;
  cTValue *o;
  int ok;
  api_checkclaim(L, &claim);
  o = index2adr_read(L, idx, &snap);
  ok = tvistruecond(o);
  lj_state_dropclaim(&claim);
  return ok;
}

LUA_API const char *lua_tolstring(lua_State *L, int idx, size_t *len)
{
  ApiStringView view;
  if (api_tolstring_claimed(L, idx, &view) != API_TOSTR_OK) {
    if (len != NULL) *len = 0;
    return NULL;
  }
  if (len != NULL) *len = view.len;
  return view.bytes;
}

LUALIB_API const char *luaL_checklstring(lua_State *L, int idx, size_t *len)
{
  ApiStringView view;
  if (api_tolstring_claimed(L, idx, &view) != API_TOSTR_OK)
    lj_err_argt(L, idx, LUA_TSTRING);
  if (len != NULL) *len = view.len;
  return view.bytes;
}

LUALIB_API const char *luaL_optlstring(lua_State *L, int idx,
				       const char *def, size_t *len)
{
  ApiStringView view;
  int status = api_tolstring_claimed(L, idx, &view);
  if (status == API_TOSTR_NIL) {
    if (len != NULL) *len = def ? strlen(def) : 0;
    return def;
  } else if (status != API_TOSTR_OK) {
    lj_err_argt(L, idx, LUA_TSTRING);
  }
  if (len != NULL) *len = view.len;
  return view.bytes;
}

LUALIB_API int luaL_checkoption(lua_State *L, int idx, const char *def,
				const char *const lst[])
{
  ptrdiff_t i;
  const char *s = lua_tolstring(L, idx, NULL);
  if (s == NULL && (s = def) == NULL)
    lj_err_argt(L, idx, LUA_TSTRING);
  for (i = 0; lst[i]; i++)
    if (strcmp(lst[i], s) == 0)
      return (int)i;
  lj_err_argv(L, idx, LJ_ERR_INVOPTM, s);
}

LUA_API size_t lua_objlen(lua_State *L, int idx)
{
  LJStateClaim claim;
  lua_State *errL = api_errstate(L);
  TValue *o;
  ptrdiff_t rootoffs;
  size_t len;
  if (!lj_state_resumeclaim(L, lj_thr_api_id(G(L)), &claim))
    lj_err_callermsg(errL, "thread busy");
  api_checkstack1_claimed(L, errL, &claim);
  o = api_stackroot_push_index(L, idx);
  rootoffs = savestack(L, o);
  if (tvisstr(o)) {
    len = strV(o)->len;
  } else if (tvistab(o)) {
    len = (size_t)lj_tab_len_rooted(L, o);
  } else if (tvisudata(o)) {
    len = udataV(o)->len;
  } else if (tvisnumber(o)) {
    ApiStringView view;
    L->top = restorestack(L, rootoffs);
    lj_state_dropresumeclaim(&claim);
    return api_tolstring_claimed(L, idx, &view) == API_TOSTR_OK ? view.len : 0;
  } else {
    len = 0;
  }
  L->top = restorestack(L, rootoffs);
  lj_state_dropresumeclaim(&claim);
  return len;
}

LUA_API lua_CFunction lua_tocfunction(lua_State *L, int idx)
{
  LJStateClaim claim;
  TValue snap;
  cTValue *o;
  lua_CFunction f = NULL;
  api_checkclaim(L, &claim);
  o = index2adr_read(L, idx, &snap);
  if (tvisfunc(o)) {
    BCOp op = bc_op(bc_load_acq(mref(funcV(o)->c.pc, BCIns)));
    if (op == BC_FUNCC || op == BC_FUNCCW)
      f = funcV(o)->c.f;
  }
  lj_state_dropclaim(&claim);
  return f;
}

LUA_API void *lua_touserdata(lua_State *L, int idx)
{
  LJStateClaim claim;
  TValue snap;
  cTValue *o;
  void *p;
  api_checkclaim(L, &claim);
  o = index2adr_read(L, idx, &snap);
  if (tvisudata(o))
    p = uddata(udataV(o));
  else if (tvislightud(o))
    p = lightudV(G(L), o);
  else
    p = NULL;
  lj_state_dropclaim(&claim);
  return p;
}

LUA_API lua_State *lua_tothread(lua_State *L, int idx)
{
  LJStateClaim claim;
  TValue snap;
  cTValue *o;
  lua_State *th;
  api_checkclaim(L, &claim);
  o = index2adr_read(L, idx, &snap);
  th = (!tvisthread(o)) ? NULL : threadV(o);
  lj_state_dropclaim(&claim);
  return th;
}

LUA_API const void *lua_topointer(lua_State *L, int idx)
{
  LJStateClaim claim;
  TValue snap;
  const void *p;
  api_checkclaim(L, &claim);
  p = lj_obj_ptr(G(L), index2adr_read(L, idx, &snap));
  lj_state_dropclaim(&claim);
  return p;
}

/* -- Stack setters (object creation) ------------------------------------- */

LUA_API void lua_pushnil(lua_State *L)
{
  LJStateClaim claim;
  lua_State *errL = api_errstate(L);
  if (!lj_state_resumeclaim(L, lj_thr_api_id(G(L)), &claim))
    lj_err_callermsg(errL, "thread busy");
  api_checkstack1_claimed(L, errL, &claim);
  setnilV(L->top);
  lj_state_stack_pubtv(L, L, L->top);
  L->top++;
  lj_state_dropresumeclaim(&claim);
}

LUA_API void lua_pushnumber(lua_State *L, lua_Number n)
{
  LJStateClaim claim;
  lua_State *errL = api_errstate(L);
  if (!lj_state_resumeclaim(L, lj_thr_api_id(G(L)), &claim))
    lj_err_callermsg(errL, "thread busy");
  api_checkstack1_claimed(L, errL, &claim);
  setnumV(L->top, n);
  if (LJ_UNLIKELY(tvisnan(L->top)))
    setnanV(L->top);  /* Canonicalize injected NaNs. */
  lj_state_stack_pubtv(L, L, L->top);
  L->top++;
  lj_state_dropresumeclaim(&claim);
}

LUA_API void lua_pushinteger(lua_State *L, lua_Integer n)
{
  LJStateClaim claim;
  lua_State *errL = api_errstate(L);
  if (!lj_state_resumeclaim(L, lj_thr_api_id(G(L)), &claim))
    lj_err_callermsg(errL, "thread busy");
  api_checkstack1_claimed(L, errL, &claim);
  setintptrV(L->top, n);
  lj_state_stack_pubtv(L, L, L->top);
  L->top++;
  lj_state_dropresumeclaim(&claim);
}

static void api_finish_string_push(lua_State *L, LJStateClaim *claim)
{
  int status = L->cframe ? LUA_OK : lj_gc_auto_string_checkpoint(L, 0);
  lj_state_dropresumeclaim(claim);
  if (LJ_UNLIKELY(status != LUA_OK))
    lj_err_throw(L, status);
}

LUA_API void lua_pushlstring(lua_State *L, const char *str, size_t len)
{
  LJStateClaim preclaim, claim;
  ApiGCRoot root = { NULL, 0 };
  lua_State *errL;
  GCstr *s;
  api_checkclaim(L, &preclaim);
  lj_state_dropclaim(&preclaim);
  errL = api_errstate(L);
  lj_gc_check(errL);
  s = api_str_new_rooted(errL, str, len, &root);
  if (!lj_state_resumeclaim(L, lj_thr_api_id(G(L)), &claim)) {
    api_gcroot_release(&root);
    lj_err_callermsg(errL, "thread busy");
  }
  api_checkstack1_gcroot_claimed(L, errL, &claim, &root);
  setstrV(L, L->top, s);
  lj_state_stack_pubtv(L, L, L->top);
  L->top++;
  api_gcroot_release(&root);
  api_finish_string_push(L, &claim);
}

LUA_API void lua_pushstring(lua_State *L, const char *str)
{
  LJStateClaim preclaim, claim;
  ApiGCRoot root = { NULL, 0 };
  lua_State *errL;
  GCstr *s = NULL;
  if (str == NULL) {
    errL = api_errstate(L);
  } else {
    api_checkclaim(L, &preclaim);
    lj_state_dropclaim(&preclaim);
    errL = api_errstate(L);
    lj_gc_check(errL);
    s = api_str_newz_rooted(errL, str, &root);
  }
  if (!lj_state_resumeclaim(L, lj_thr_api_id(G(L)), &claim)) {
    api_gcroot_release(&root);
    lj_err_callermsg(errL, "thread busy");
  }
  if (str == NULL)
    api_checkstack1_claimed(L, errL, &claim);
  else
    api_checkstack1_gcroot_claimed(L, errL, &claim, &root);
  if (str == NULL)
    setnilV(L->top);
  else
    setstrV(L, L->top, s);
  lj_state_stack_pubtv(L, L, L->top);
  L->top++;
  api_gcroot_release(&root);
  if (str != NULL)
    api_finish_string_push(L, &claim);
  else
    lj_state_dropresumeclaim(&claim);
}

LUA_API const char *lua_pushvfstring(lua_State *L, const char *fmt,
				     va_list argp)
{
  LJStateClaim preclaim, claim;
  ApiGCRoot root = { NULL, 0 };
  lua_State *errL;
  GCstr *s;
  TValue strtv;
  api_checkclaim(L, &preclaim);
  lj_state_dropclaim(&preclaim);
  errL = api_errstate(L);
  lj_gc_check(errL);
  if (LJ_UNLIKELY(!lj_tg_root_anchor_reserve_nothrow(errL, L2TG(errL))))
    lj_err_mem(errL);
  s = lj_strfmt_vstr(errL, fmt, argp);
  setstrV(errL, &strtv, s);
  (void)api_gcroot_push_reserved(errL, &strtv, &root);
  if (!lj_state_resumeclaim(L, lj_thr_api_id(G(L)), &claim)) {
    api_gcroot_release(&root);
    lj_err_callermsg(errL, "thread busy");
  }
  api_checkstack1_gcroot_claimed(L, errL, &claim, &root);
  setstrV(L, L->top, s);
  lj_state_stack_pubtv(L, L, L->top);
  L->top++;
  api_gcroot_release(&root);
  api_finish_string_push(L, &claim);
  return strdata(s);
}

LUA_API const char *lua_pushfstring(lua_State *L, const char *fmt, ...)
{
  const char *ret;
  va_list argp;
  va_start(argp, fmt);
  ret = lua_pushvfstring(L, fmt, argp);
  va_end(argp);
  return ret;
}

LUA_API void lua_pushcclosure(lua_State *L, lua_CFunction f, int n)
{
  LJStateClaim preclaim, claim;
  ApiGCRoot root = { NULL, 0 };
  lua_State *errL;
  GCtab *env;
  GCfunc *fn;
  TValue fnv;
  TValue *src;
  TGState *construct_tg;
  uint32_t anchoridx;
  int nup = n;
  api_check_allocation(L);
  api_checkclaim(L, &preclaim);
  lj_checkapi_slot(n);
  env = getcurrenv(L);
  errL = api_errstate(L);
  if (nup == 0)
    api_checkstack1_preclaimed(L, errL, &preclaim);
  anchoridx = api_envroot_claimed(errL, env, &preclaim, &root);
  lj_state_dropclaim(&preclaim);
  construct_tg = root.tg;
  fn = lj_func_newC_envrooted(errL, (MSize)n, env, anchoridx);
  fn->c.f = f;
  if (!lj_state_resumeclaim(L, lj_thr_api_id(G(L)), &claim)) {
    lj_tg_root_anchor_pop(construct_tg, anchoridx);
    lj_err_callermsg(errL, "thread busy");
  }
  lj_checkapi_slot(nup);
  src = L->top - nup;
  while (nup--) {
    copyTVrel(L, &fn->c.upvalue[nup], src+nup);
    lj_gc_pubobjtv(L, fn, &fn->c.upvalue[nup]);
  }
  L->top = src;
  lj_assertL(iswhite(obj2gco(fn)), "new GC object is not white");
  setfuncV(L, &fnv, fn);
  copyTVrel(L, L->top, &fnv);
  lj_state_stack_pubtv(L, L, L->top);
  L->top++;
  lj_tg_root_anchor_pop(construct_tg, anchoridx);
  lj_state_dropresumeclaim(&claim);
}

LUA_API void lua_pushboolean(lua_State *L, int b)
{
  LJStateClaim claim;
  lua_State *errL = api_errstate(L);
  if (!lj_state_resumeclaim(L, lj_thr_api_id(G(L)), &claim))
    lj_err_callermsg(errL, "thread busy");
  api_checkstack1_claimed(L, errL, &claim);
  setboolV(L->top, (b != 0));
  lj_state_stack_pubtv(L, L, L->top);
  L->top++;
  lj_state_dropresumeclaim(&claim);
}

LUA_API void lua_pushlightuserdata(lua_State *L, void *p)
{
  LJStateClaim preclaim, claim;
  lua_State *errL;
  api_checkclaim(L, &preclaim);
  lj_state_dropclaim(&preclaim);
  errL = api_errstate(L);
#if LJ_64
  p = lj_lightud_intern(errL, p);
#endif
  if (!lj_state_resumeclaim(L, lj_thr_api_id(G(L)), &claim))
    lj_err_callermsg(errL, "thread busy");
  api_checkstack1_claimed(L, errL, &claim);
  setrawlightudV(L->top, p);
  lj_state_stack_pubtv(L, L, L->top);
  L->top++;
  lj_state_dropresumeclaim(&claim);
}

LUA_API void lua_createtable(lua_State *L, int narray, int nrec)
{
  LJStateClaim preclaim, claim;
  lua_State *errL;
  GCtab *t;
  LJTabRoot root;
  api_checkclaim(L, &preclaim);
  errL = api_errstate(L);
  /* Reserve the common-case destination before releasing the target claim.
  ** A racy peer may still consume it, so the reacquired path rechecks and has
  ** explicit root cleanup around its protected grow. */
  api_checkstack1_preclaimed(L, errL, &preclaim);
  lj_state_dropclaim(&preclaim);
  lj_gc_check(errL);
  t = lj_tab_new_ah_rooted(errL, (uint32_t)narray, (uint32_t)nrec, &root);
  if (!lj_state_resumeclaim(L, lj_thr_api_id(G(L)), &claim)) {
    lj_tab_root_release(&root);
    lj_err_callermsg(errL, "thread busy");
  }
  if ((mref(L->maxstack, char) - (char *)L->top) <=
      (ptrdiff_t)sizeof(TValue)) {
    int status = lj_state_cpgrowstack(L, 1);
    if (status != LUA_OK) {
      if (L->top > L->base) L->top--;
      lj_state_dropresumeclaim(&claim);
      lj_tab_root_release(&root);
      lj_err_callermsg(errL, status == LUA_ERRMEM ?
		       "not enough memory" : "stack overflow");
    }
  }
  settabV(L, L->top, t);
  lj_state_stack_pubtv(L, L, L->top);
  L->top++;
  lj_tab_root_release(&root);
  lj_state_dropresumeclaim(&claim);
}

typedef struct ApiNewMetatableCtx {
  lua_State *target;
  const char *tname;
  int result;
} ApiNewMetatableCtx;

#if defined(LJ_API_ROOT_TEST_HELPERS)
typedef void (*LJApiNewMetatableHook)(lua_State *L, int stage, GCtab *regt,
				      GCstr *key, TValue *valueslot,
				      TValue *rootslot);
static LJApiNewMetatableHook api_test_newmetatable_hook;

void lj_api_test_set_newmetatable_hook(LJApiNewMetatableHook hook)
{
  api_test_newmetatable_hook = hook;
}

static void api_test_newmetatable(lua_State *L, int stage, GCtab *regt,
				  GCstr *key, TValue *valueslot,
				  TValue *rootslot)
{
  LJApiNewMetatableHook hook = api_test_newmetatable_hook;
  if (hook) {
    if (stage == 0 || stage == 2)
      api_test_newmetatable_hook = NULL;
    hook(L, stage, regt, key, valueslot, rootslot);
  }
}
#else
#define api_test_newmetatable(L, stage, regt, key, valueslot, rootslot) \
  ((void)0)
#endif

static void api_newmetatable_push(lua_State *errL, ApiNewMetatableCtx *ctx,
				  ApiGCRoot *root)
{
  LJStateClaim claim;
  TValue out;
  TValue *slot;
  lua_State *L = ctx->target;
  if (!lj_state_resumeclaim(L, lj_thr_api_id(G(L)), &claim)) {
    api_gcroot_release(root);
    lj_err_callermsg(errL, "thread busy");
  }
  api_checkstack1_gcroot_claimed(L, errL, &claim, root);
  slot = lj_tg_root_anchor_slot_acq(root->tg, root->idx);
  lj_assertL(slot != NULL, "lost new-metatable result root");
  lj_tv_load_acq(&out, slot);
  copyTV(L, L->top, &out);
  lj_state_stack_pubtv(L, L, L->top);
  L->top++;
  api_gcroot_release(root);
  lj_state_dropresumeclaim(&claim);
}

static TValue *api_newmetatable_cp(lua_State *errL, lua_CFunction dummy,
				    void *ud)
{
  ApiNewMetatableCtx *ctx = (ApiNewMetatableCtx *)ud;
  ApiGCRoot regroot = { NULL, 0 };
  ApiGCRoot keyroot = { NULL, 0 };
  ApiGCRoot winnerroot = { NULL, 0 };
  GCtab *regt;
  GCstr *key;
  TValue nilv;
  TValue *regslot, *keyslot, *winner;
  UNUSED(dummy);
  cframe_errfunc(errL->cframe) = -1;
  if (LJ_UNLIKELY(!lj_tg_root_anchor_reserve_nothrow(errL, L2TG(errL))))
    lj_err_mem(errL);
  regslot = api_gcroot_capture_edge_reserved(
    errL, registry(errL), &regroot);
  lj_assertX(tvistab(regslot), "registry root is not a table");
  regt = tabV(regslot);
  key = api_str_newz_rooted(errL, ctx->tname, &keyroot);
  keyslot = lj_tg_root_anchor_slot_acq(keyroot.tg, keyroot.idx);
  lj_assertX(keyslot != NULL, "missing new-metatable key root");
  if (LJ_UNLIKELY(!lj_tg_root_anchor_reserve_nothrow(errL, L2TG(errL))))
    lj_err_mem(errL);
  setnilV(&nilv);
  winner = api_gcroot_push_reserved(errL, &nilv, &winnerroot);
  for (;;) {
    TValue *tv;
    int rc;
    regslot = lj_tg_root_anchor_slot_acq(regroot.tg, regroot.idx);
    keyslot = lj_tg_root_anchor_slot_acq(keyroot.tg, keyroot.idx);
    winner = lj_tg_root_anchor_slot_acq(winnerroot.tg, winnerroot.idx);
    lj_assertX(regslot != NULL && keyslot != NULL && winner != NULL,
	       "missing new-metatable transaction root");
    (void)lj_tab_gettv_rooted(errL, regslot, keyslot, winner);
    if (!tvisnil(winner))
      api_test_newmetatable(errL, 0, regt, key, NULL, winner);
    if (tvisnil(winner)) {
      LJTabRoot mtroot;
      GCtab *mt = lj_tab_new_ah_rooted(errL, 0, 1, &mtroot);
      TValue mtv;
      settabV(errL, &mtv, mt);
      tv = lj_tab_setstr(errL, regt, key);
      api_test_newmetatable(errL, 1, regt, key, tv, keyslot);
      rc = lj_tab_trysetnil_cas_keyed_rooted(
	errL, regt, tv, keyslot, &mtv, winner);
      if (rc == LJ_TAB_STORE_CAS_OK) {
	lj_gc_pubtab(errL, regt);
	/* Transfer the result into the dedicated enumerated output root before
	** dropping the top constructor root. */
	api_gcroot_replace(errL, &winnerroot, &mtv);
	lj_tab_root_release(&mtroot);
	ctx->result = 1;
	api_newmetatable_push(errL, ctx, &winnerroot);
	api_gcroot_release(&keyroot);
	api_gcroot_release(&regroot);
	return NULL;
      }
      if (rc == LJ_TAB_STORE_CAS_EXISTS) {
	/* The NIL-CAS published the competing winner directly into winnerroot
	** before releasing its vector lifetime. */
	api_test_newmetatable(errL, 2, regt, key, tv,
	  lj_tg_root_anchor_slot_acq(winnerroot.tg, winnerroot.idx));
	lj_tab_root_release(&mtroot);
	ctx->result = 0;
	api_newmetatable_push(errL, ctx, &winnerroot);
	api_gcroot_release(&keyroot);
	api_gcroot_release(&regroot);
	return NULL;
      }
      lj_tab_root_release(&mtroot);
      lj_tab_store_wait_l(errL);
      continue;
    }
    /* The by-value lookup copied the winner into an enumerated root and ran
    ** its publication barrier before releasing result/vector leases. */
    ctx->result = 0;
    api_newmetatable_push(errL, ctx, &winnerroot);
    api_gcroot_release(&keyroot);
    api_gcroot_release(&regroot);
    return NULL;
  }
}

LUALIB_API int luaL_newmetatable(lua_State *L, const char *tname)
{
  LJStateClaim preclaim;
  ApiNewMetatableCtx ctx;
  lua_State *errL;
  int status;
  api_checkclaim(L, &preclaim);
  lj_state_dropclaim(&preclaim);
  errL = api_errstate(L);
  ctx.target = L;
  ctx.tname = tname;
  ctx.result = 0;
  /* Nested protection is intentional: Lua fast pcall/xpcall does not pass
  ** through the C wrapper checkpoint, so every key/table anchor is unwound
  ** here before the original error is rethrown. This path is initialization-
  ** oriented and not part of ordinary field-access performance. */
  status = lj_vm_cpcall(errL, NULL, &ctx, api_newmetatable_cp);
  if (LJ_UNLIKELY(status != LUA_OK))
    lj_err_throw(errL, status);
  return ctx.result;
}

/* A reference table owns a directory of bitmap pages through a weak-key map.
** Holding the bit spans every resize retry and prevents equal user values or
** a cleared weak value from being mistaken for another issuer's reservation. */
#define API_REF_WORDS 8
#define API_REF_BITS (64u * API_REF_WORDS)
typedef struct ApiRefPage {
  uint64_t used[API_REF_WORDS];
  uint32_t hint;  /* Page zero holds the directory search hint. */
} ApiRefPage;

typedef struct ApiRefCtx {
  lua_State *target;
  int idx, ref, insert;
  ApiGCRoot table, value;
} ApiRefCtx;

static void api_ref_root(lua_State *L, ApiGCRoot *root)
{
  TValue nilv;
  if (!lj_tg_root_anchor_reserve_nothrow(L, L2TG(L))) lj_err_mem(L);
  setnilV(&nilv);
  (void)api_gcroot_push_reserved(L, &nilv, root);
}

static TValue *api_ref_capture(lua_State *L, lua_CFunction dummy, void *ud)
{
  ApiRefCtx *ctx = (ApiRefCtx *)ud;
  ApiIndexRef index;
  TValue *table;
  UNUSED(dummy);
  if (ctx->insert) {
    lj_checkapi_slot(1);
    if (tvisnil(L->top-1)) {
      L->top--;
      ctx->ref = LUA_REFNIL;
      return NULL;
    }
  }
  api_indexref_resolve(L, ctx->idx, &index);
  lj_checkapi(api_indexref_valid(&index), "invalid reference table index");
  lj_state_checkstack(L, 1);
  table = api_stackroot_push_indexref(L, &index, 1);
  lj_checkapi(tvistab(table), "reference receiver is not a table");
  api_gcroot_replace(L, &ctx->table, table);
  L->top--;
  if (ctx->insert) {
    api_gcroot_replace(L, &ctx->value, L->top-1);
    L->top--;
  }
  return NULL;
}

static void api_ref_pushroot(lua_State *L, ApiGCRoot *root)
{
  copyTVrel(L, L->top, lj_tg_root_anchor_slot_acq(root->tg, root->idx));
  lj_state_stack_pubtv(L, L, L->top);
  L->top++;
}

/* Push the sole map for this VM. The winning GC root outlives all callers. */
static void api_ref_map(lua_State *L)
{
  global_State *g = G(L);
  GCobj *map = lj_gcroot_acq(g, GCROOT_AUX_REFS);
  if (!map) {
    lua_newtable(L);
    lua_newtable(L);
    lua_pushliteral(L, "k");
    lua_setfield(L, -2, "__mode");
    lua_setmetatable(L, -2);
    if (gcref_cas(lj_gcroot_ref(g, GCROOT_AUX_REFS), &map,
                  obj2gco(tabV(L->top-1)))) {
      lj_gc_pubroot(L, L->top-1);
      return;
    }
    L->top--;
  }
  settabV(L, L->top, gco2tab(map));
  lj_state_stack_pubtv(L, L, L->top);
  L->top++;
}

/* Replace the top key with its directory or page. The parent and key stay
** rooted through lookup, candidate allocation and conditional publication. */
static void api_ref_lookup(lua_State *L, int parent, int page, int create)
{
  ptrdiff_t keyofs = savestack(L, L->top-1);
  GCtab *t = tabV(index2adr(L, parent));
  TValue key;
  copyTV(L, &key, L->top-1);
  for (;;) {
    TValue candidate, *dst;
    int result;
    lua_pushvalue(L, -1);
    lua_rawget(L, parent);
    if (!tvisnil(L->top-1) || !create) break;
    L->top--;
    if (page) {
      void *p = lua_newuserdata(L, sizeof(ApiRefPage));
      memset(p, 0, sizeof(ApiRefPage));
      /* Avoid retaining an unrelated creator environment through the page. */
      lua_pushvalue(L, parent);
      lua_setfenv(L, -2);
    } else {
      lua_newtable(L);
    }
    copyTV(L, &candidate, L->top-1);
    dst = lj_tab_set(L, t, &key);
    result = lj_tab_trysetnil_cas_keyed(L, t, dst, &key, &candidate, NULL);
    if (result == LJ_TAB_STORE_CAS_OK) {
      lj_gc_pubtab(L, t);
      lj_gc2_barrier_weak_write(L, t, &key, &candidate);
      break;
    }
    L->top--;
    if (result != LJ_TAB_STORE_CAS_EXISTS) lj_tab_store_wait_l(L);
  }
  copyTVrel(L, restorestack(L, keyofs), L->top-1);
  lj_state_stack_pubtv(L, L, restorestack(L, keyofs));
  L->top--;
}

typedef struct ApiRefStore {
  int table, value, id, occupied;
} ApiRefStore;

static TValue *api_ref_store(lua_State *L, lua_CFunction dummy, void *ud)
{
  ApiRefStore *op = (ApiRefStore *)ud;
  UNUSED(dummy);
  /* Preserve integer entries which predate this table's first reference. */
  lua_rawgeti(L, op->table, op->id);
  op->occupied = !tvisnil(L->top-1);
  L->top--;
  if (!op->occupied) {
    lua_pushvalue(L, op->value);
    lua_rawseti(L, op->table, op->id);
  }
  return NULL;
}

static void api_ref_releasebit(uint64_t *word, uint64_t mask)
{
  uint64_t used = la_load64_acq(word);
  while (!la_cas64(word, &used, used & ~mask, LA_ACQ_REL, LA_ACQ)) {}
}

/* The rooted directory owns each installed page until the reference table
** dies. Only the bit, which stays claimed until the raw store completes, is
** authoritative. Racing hint updates merely change search order. */
static ApiRefPage *api_ref_page(lua_State *L, int directory, uint32_t pageno,
                                int create)
{
  ApiRefPage *page = NULL;
  lua_pushinteger(L, (int)pageno);
  api_ref_lookup(L, directory, 1, create);
  if (!tvisnil(L->top-1))
    page = (ApiRefPage *)uddata(udataV(L->top-1));
  L->top--;
  return page;
}

static int api_ref_claimpage(lua_State *L, ApiRefPage *page, uint32_t pageno,
                             int table, int value)
{
  uint32_t i;
  int status;
  for (i = 0; i < API_REF_WORDS; i++) {
    uint64_t skip = 0, used = la_load64_acq(&page->used[i]);
    while (~(used | skip)) {
      uint32_t bit = lj_ffs64(~(used | skip));
      uint32_t id = pageno * API_REF_BITS + i * 64u + bit + 1u;
      uint64_t mask = (uint64_t)1u << bit;
      ApiRefStore op;
      if (id > (uint32_t)INT_MAX) break;
      if (!la_cas64(&page->used[i], &used, used | mask, LA_ACQ_REL, LA_ACQ))
        continue;
      op.table = table; op.value = value; op.id = (int)id; op.occupied = 0;
      /* The directory retains the page across protected store errors. */
      status = lj_vm_cpcall(L, NULL, &op, api_ref_store);
      if (!status && !op.occupied) {
        return (int)id;
      }
      api_ref_releasebit(&page->used[i], mask);
      if (status) lj_err_throw(L, status);
      skip |= mask;
      used = la_load64_acq(&page->used[i]);
    }
  }
  return 0;
}

static int api_ref_allocate(lua_State *L, int directory, ApiRefPage *first,
                            int table, int value)
{
  const uint32_t maxpage = ((uint32_t)INT_MAX-1u)/API_REF_BITS;
  uint32_t hint = la_load32_acq(&first->hint);
  uint32_t n, next;
  int id;
  ApiRefPage *page;
  /* Search from the hint, then cover all older pages before growing. */
  for (n = hint; n <= maxpage; n++) {
    page = n ? api_ref_page(L, directory, n, 0) : first;
    if (!page) break;
    id = api_ref_claimpage(L, page, n, table, value);
    if (id) goto found;
  }
  next = n;
  for (n = 0; n < hint; n++) {
    page = n ? api_ref_page(L, directory, n, 0) : first;
    lj_assertL(page != NULL, "missing reference bitmap page");
    id = api_ref_claimpage(L, page, n, table, value);
    if (id) goto found;
  }
  for (n = next; n <= maxpage; n++) {
    page = api_ref_page(L, directory, n, 1);
    id = api_ref_claimpage(L, page, n, table, value);
    if (id) goto found;
  }
  lj_err_callermsg(L, "too many references");
  return 0;
found:
  la_store32_rel(&first->hint, n);
  return id;
}

static TValue *api_ref_run(lua_State *L, lua_CFunction dummy, void *ud)
{
  ApiRefCtx *ctx = (ApiRefCtx *)ud;
  ApiResumeError error;
  LJStateClaim claim;
  ptrdiff_t topofs;
  int table, value, map, directory, status;
  UNUSED(dummy);
  api_ref_root(L, &ctx->table);
  api_ref_root(L, &ctx->value);
  api_resumeclaim_prepare(ctx->target, L, &claim, &error);
  status = api_vm_prepare_claimed(ctx->target, L, &claim, &error, ctx,
                                  api_ref_capture);
  if (status) lj_err_throw(L, status);
  api_resume_error_discard(&error);
  lj_state_dropresumeclaim(&claim);
  topofs = savestack(L, L->top);
  if (ctx->ref == LUA_REFNIL) goto done;
  lj_state_checkstack(L, 12);
  api_ref_pushroot(L, &ctx->table);
  table = lua_gettop(L);
  api_ref_pushroot(L, &ctx->value);
  value = table+1;
  api_ref_map(L);
  map = value+1;
  lua_pushvalue(L, table);
  api_ref_lookup(L, map, 0, ctx->insert);
  directory = map+1;
  if (!tvisnil(L->top-1)) {
    ApiRefPage *first = api_ref_page(L, directory, 0, ctx->insert);
    if (ctx->insert) {
      ctx->ref = api_ref_allocate(L, directory, first, table, value);
    } else if (first) {
      uint32_t bit = (uint32_t)ctx->ref - 1u;
      uint32_t n = bit / API_REF_BITS;
      ApiRefPage *page = n ? api_ref_page(L, directory, n, 0) : first;
      if (page) {
        uint64_t mask = (uint64_t)1u << (bit & 63u);
        uint64_t *word = &page->used[(bit / 64u) % API_REF_WORDS];
        if (la_load64_acq(word) & mask) {
          lua_pushnil(L);
          lua_rawseti(L, table, ctx->ref);
          api_ref_releasebit(word, mask);
          la_store32_rel(&first->hint, n);
        }
      }
    }
  }
done:
  L->top = restorestack(L, topofs);
  api_gcroot_release(&ctx->value);
  api_gcroot_release(&ctx->table);
  return NULL;
}

static int api_ref(lua_State *target, int idx, int ref, int insert)
{
  ApiRefCtx ctx = { target, idx, ref, insert, {NULL, 0}, {NULL, 0} };
  lua_State *L = api_errstate(target);
  int status = lj_vm_cpcall(L, NULL, &ctx, api_ref_run);
  if (status) lj_err_propagate(L, status);
  return ctx.ref;
}

LUALIB_API int luaL_ref(lua_State *L, int idx)
{
  LJStateClaim claim;
  api_checkclaim(L, &claim);
  lj_checkapi_slot(1);
  if (tvisnil(L->top-1)) {
    L->top--;
    lj_state_dropclaim(&claim);
    return LUA_REFNIL;
  }
  lj_state_dropclaim(&claim);
  return api_ref(L, idx, 0, 1);
}

LUALIB_API void luaL_unref(lua_State *L, int idx, int ref)
{
  if (ref > 0) (void)api_ref(L, idx, ref, 0);
}

LUA_API int lua_pushthread(lua_State *L)
{
  LJStateClaim claim;
  lua_State *errL = api_errstate(L);
  int ismain;
  if (!lj_state_resumeclaim(L, lj_thr_api_id(G(L)), &claim))
    lj_err_callermsg(errL, "thread busy");
  api_checkstack1_claimed(L, errL, &claim);
  setthreadV(L, L->top, L);
  lj_state_stack_pubtv(L, L, L->top);
  L->top++;
  ismain = (mainthread_acq(G(L)) == L);
  lj_state_dropresumeclaim(&claim);
  return ismain;
}

lua_State *lj_state_pushthread(lua_State *L, GCfunc *entry)
{
  LJStateClaim preclaim, claim;
  ApiGCRoot root = { NULL, 0 };
  lua_State *errL;
  GCtab *env;
  lua_State *L1;
  TGState *anchor_tg;
  uint32_t anchoridx;
  api_checkclaim(L, &preclaim);
  env = getcurrenv(L);
  errL = api_errstate(L);
  anchoridx = api_envroot_claimed(errL, env, &preclaim, &root);
  lj_state_dropclaim(&preclaim);
  anchor_tg = root.tg;
  L1 = lj_state_new_withenv_envrooted(errL, env, anchoridx, entry);
  if (!lj_state_resumeclaim(L, lj_thr_api_id(G(L)), &claim)) {
    lj_tg_root_anchor_pop(anchor_tg, anchoridx);
    lj_err_callermsg(errL, "thread busy");
  }
  if ((mref(L->maxstack, char) - (char *)L->top) <=
      (ptrdiff_t)sizeof(TValue)) {
    int status = lj_state_cpgrowstack(L, 1);
    if (status != LUA_OK) {
      if (L->top > L->base) L->top--;
      lj_state_dropresumeclaim(&claim);
      lj_tg_root_anchor_pop(anchor_tg, anchoridx);
      lj_err_callermsg(errL, status == LUA_ERRMEM ?
		       "not enough memory" : "stack overflow");
    }
  }
  setthreadV(L, L->top, L1);
  lj_state_stack_pubtv(L, L, L->top);
  L->top++;
  lj_tg_root_anchor_pop(anchor_tg, anchoridx);
  lj_state_dropresumeclaim(&claim);
  return L1;
}

LUA_API lua_State *lua_newthread(lua_State *L)
{
  api_check_allocation(L);
  return lj_state_pushthread(L, NULL);
}

LUA_API void *lua_newuserdata(lua_State *L, size_t size)
{
  LJStateClaim preclaim, claim;
  ApiGCRoot envroot = { NULL, 0 };
  lua_State *errL;
  GCtab *env;
  GCudata *ud;
  LJUdataRoot root;
  api_check_allocation(L);
  api_checkclaim(L, &preclaim);
  env = getcurrenv(L);
  errL = api_errstate(L);
  if (size > LJ_MAX_UDATA - sizeof(GCudata)) {
    lj_state_dropclaim(&preclaim);
    lj_err_msg(errL, LJ_ERR_UDATAOV);
  }
  (void)api_envroot_claimed(errL, env, &preclaim, &envroot);
  root.tg = envroot.tg;
  root.idx = envroot.idx;
  lj_state_dropclaim(&preclaim);
  ud = lj_udata_newrooted_envrooted(errL, (MSize)size, env, &root);
  if (!lj_state_resumeclaim(L, lj_thr_api_id(G(L)), &claim)) {
    lj_udata_root_release(&root);
    lj_err_callermsg(errL, "thread busy");
  }
  if ((mref(L->maxstack, char) - (char *)L->top) <=
      (ptrdiff_t)sizeof(TValue)) {
    int status = lj_state_cpgrowstack(L, 1);
    if (status != LUA_OK) {
      if (L->top > L->base) L->top--;
      lj_state_dropresumeclaim(&claim);
      lj_udata_root_release(&root);
      lj_err_callermsg(errL, status == LUA_ERRMEM ?
		       "not enough memory" : "stack overflow");
    }
  }
  setudataV(L, L->top, ud);
  lj_state_stack_pubtv(L, L, L->top);
  L->top++;
  lj_udata_root_release(&root);
  lj_state_dropresumeclaim(&claim);
  return uddata(ud);
}

typedef struct ApiConcatPrepare {
  ptrdiff_t callbaseofs;
  int n;
  uint8_t copyargs;
  uint8_t started;
  uint8_t call;
  uint8_t done;
} ApiConcatPrepare;

static TValue *api_concat_prepare_cp(lua_State *L, lua_CFunction dummy,
				     void *ud)
{
  ApiConcatPrepare *ctx = (ApiConcatPrepare *)ud;
  TValue *top;
  UNUSED(dummy);
  ctx->call = 0;
  if (!ctx->started) {
    lj_checkapi_slot(ctx->n);
    ctx->started = 1;
    if (ctx->n == 0) {
      setstrV(L, L->top, &G(L)->strempty);
      lj_state_stack_pubtv(L, L, L->top);
      incr_top(L);
      ctx->done = 1;
      return NULL;
    } else if (ctx->n <= 1) {
      ctx->done = 1;
      return NULL;
    }
    if (ctx->copyargs) {
      int i;
      /* CAT reduces its operands in place, including partial results from
      ** earlier metamethods. Keep the suspended stack intact until success. */
      lj_state_checkstack(L, (MSize)ctx->n);
      for (i = 0; i < ctx->n; i++) {
        copyTVrel(L, L->top, L->top-ctx->n);
        lj_state_stack_pubtv(L, L, L->top);
        L->top++;
      }
    }
    ctx->n--;
  }
  top = lj_meta_cat(L, L->top-1, -ctx->n);
  if (top == NULL) {
    L->top -= ctx->n;
    ctx->done = 1;
    return NULL;
  }
  ctx->n -= (int)(L->top - (top - 2*LJ_FR2));
  L->top = top+2;
  ctx->callbaseofs = savestack(L, top);
  ctx->call = 1;
  return NULL;
}

LUA_API void lua_concat(lua_State *L, int n)
{
  LJStateClaim claim;
  ApiResumeError error;
  ApiConcatPrepare ctx;
  lua_State *errL = api_errstate(L);
  ptrdiff_t entrytopofs;
  int status;
  api_resumeclaim_prepare(L, errL, &claim, &error);
  entrytopofs = savestack(L, L->top);
  memset(&ctx, 0, sizeof(ctx));
  ctx.n = n;
  ctx.copyargs = (uint8_t)(error.active && n > 1);
  do {
    TValue *top;
    status = api_vm_prepare_entry_claimed(
      L, errL, &claim, &error, entrytopofs, &ctx, api_concat_prepare_cp);
    if (status)
      lj_err_propagate(errL, status);
    if (ctx.done)
      break;
    lj_assertL(ctx.call, "concat preparation produced no action");
    top = restorestack(L, ctx.callbaseofs);
    status = api_vm_call_prepared_claimed(
      L, top, 1+1, &claim, &error, errL, entrytopofs);
    if (status)
      lj_err_propagate(errL, status);
    L->top -= 1+LJ_FR2;
    copyTV(L, L->top-1, L->top+LJ_FR2);
    lj_state_stack_pubtv(L, L, L->top-1);
  } while (--ctx.n > 0);
  if (ctx.copyargs) {
    TValue *dst = restorestack(L, entrytopofs)-n;
    copyTVrel(L, dst, L->top-1);
    lj_state_stack_pubtv(L, L, dst);
    L->top = dst+1;
  }
  api_resume_error_discard(&error);
  lj_state_dropresumeclaim(&claim);
}

/* -- Object getters ------------------------------------------------------ */

typedef struct ApiGetPrepare {
  const char *field;
  ptrdiff_t callbaseofs;
  int idx;
  uint8_t receiver_root;
  uint8_t call;
} ApiGetPrepare;

static TValue *api_get_prepare_cp(lua_State *L, lua_CFunction dummy, void *ud)
{
  ApiGetPrepare *ctx = (ApiGetPrepare *)ud;
  TValue *out;
  cTValue *t, *v;
  int idx = ctx->idx;
  MSize need = (MSize)ctx->receiver_root + (ctx->field != NULL ? 1u : 0u);
  UNUSED(dummy);
  if (need != 0 &&
      (mref(L->maxstack, char) - (char *)L->top) <=
      (ptrdiff_t)need*(ptrdiff_t)sizeof(TValue))
    lj_state_growstack(L, need);
  if (ctx->field != NULL) {
    api_test_field_key_alloc(L);
    setstrV(L, L->top, lj_str_newz(L, ctx->field));
    lj_state_stack_pubtv(L, L, L->top);
    L->top++;
  }
  if (ctx->receiver_root) {
    t = api_stackroot_push_index(L, idx);
  } else {
    if (ctx->field != NULL && idx < 0 && idx > LUA_REGISTRYINDEX)
      idx--;
    t = index2adr_check(L, idx);
  }
  out = L->top - (ctx->receiver_root ? 2 : 1);
  v = lj_meta_tgettv_rooted(L, t, out, out);
  if (v == NULL) {
    L->top += 2;
    ctx->callbaseofs = savestack(L, L->top-2);
    ctx->call = 1;
    return NULL;
  }
  copyTV(L, out, v);
  lj_state_stack_pubtv(L, L, out);
  if (ctx->receiver_root)
    L->top--;
  return NULL;
}

static void api_get_finish_call(lua_State *L, const ApiGetPrepare *ctx)
{
  TValue *out;
  cTValue *v;
  L->top -= 2+LJ_FR2;
  v = L->top+1+LJ_FR2;
  out = L->top - (ctx->receiver_root ? 2 : 1);
  copyTV(L, out, v);
  lj_state_stack_pubtv(L, L, out);
  if (ctx->receiver_root)
    L->top--;
}

LUA_API void lua_gettable(lua_State *L, int idx)
{
  LJStateClaim claim;
  ApiResumeError error;
  ApiGetPrepare ctx;
  lua_State *errL = api_errstate(L);
  ptrdiff_t entrytopofs;
  int status;
  memset(&ctx, 0, sizeof(ctx));
  ctx.idx = idx;
  ctx.receiver_root = (uint8_t)api_index_is_envroot(idx);
  api_resumeclaim_prepare(L, errL, &claim, &error);
  entrytopofs = savestack(L, L->top);
  status = api_vm_prepare_entry_claimed(
    L, errL, &claim, &error, entrytopofs, &ctx, api_get_prepare_cp);
  if (status)
    lj_err_propagate(errL, status);
  if (ctx.call) {
    TValue *base = restorestack(L, ctx.callbaseofs);
    status = api_vm_call_prepared_claimed(
      L, base, 1+1, &claim, &error, errL, entrytopofs);
    if (status)
      lj_err_propagate(errL, status);
    api_get_finish_call(L, &ctx);
  }
  api_resume_error_discard(&error);
  lj_state_dropresumeclaim(&claim);
}

LUA_API void lua_getfield(lua_State *L, int idx, const char *k)
{
  LJStateClaim claim;
  ApiResumeError error;
  ApiGetPrepare ctx;
  lua_State *errL = api_errstate(L);
  ptrdiff_t entrytopofs;
  int status;
  memset(&ctx, 0, sizeof(ctx));
  ctx.idx = idx;
  ctx.field = k;
  ctx.receiver_root = (uint8_t)api_index_is_envroot(idx);
  api_resumeclaim_prepare(L, errL, &claim, &error);
  entrytopofs = savestack(L, L->top);
  status = api_vm_prepare_entry_claimed(
    L, errL, &claim, &error, entrytopofs, &ctx, api_get_prepare_cp);
  if (status)
    lj_err_propagate(errL, status);
  if (ctx.call) {
    TValue *base = restorestack(L, ctx.callbaseofs);
    status = api_vm_call_prepared_claimed(
      L, base, 1+1, &claim, &error, errL, entrytopofs);
    if (status)
      lj_err_propagate(errL, status);
    api_get_finish_call(L, &ctx);
  }
  api_resume_error_discard(&error);
  lj_state_dropresumeclaim(&claim);
}

LUA_API void lua_rawget(lua_State *L, int idx)
{
  LJStateClaim claim;
  lua_State *errL = api_errstate(L);
  TValue *troot;
  api_checkclaim(L, &claim);
  /* Resolve idx before extending top, then capture its exact incarnation into
  ** a temporary stack parent. This covers mutable pseudo/upvalue roots and the
  ** valid table/key self-alias without a durable anchor. */
  api_checkstack1_preclaimed(L, errL, &claim);
  troot = api_stackroot_push_index(L, idx);
  lj_checkapi(tvistab(troot), "stack slot %d is not a table", idx);
  (void)lj_tab_gettv_rooted(L, troot, L->top-2, L->top-2);
  L->top--;  /* Pop the temporary parent; result replaced the key. */
  lj_state_dropclaim(&claim);
}

LUA_API void lua_rawgeti(lua_State *L, int idx, int n)
{
  LJStateClaim claim;
  lua_State *errL = api_errstate(L);
  TValue *troot;
  if (!lj_state_resumeclaim(L, lj_thr_api_id(G(L)), &claim))
    lj_err_callermsg(errL, "thread busy");
  api_checkstack1_claimed(L, errL, &claim);
  /* Resolve idx before extending top. Parent/output aliasing is supported, so
  ** the exact captured table can become the eventual result in place. */
  troot = api_stackroot_push_index(L, idx);
  lj_checkapi(tvistab(troot), "stack slot %d is not a table", idx);
  (void)lj_tab_getinttv_rooted(L, troot, n, troot);
  lj_state_dropresumeclaim(&claim);
}

typedef struct ApiGetmetatablePrepare {
  ApiIndexRef ref;
  int idx;
  int ok;
} ApiGetmetatablePrepare;

typedef struct ApiGetmetafieldPrepare {
  cTValue *fieldroot;
  ptrdiff_t topofs;
  ptrdiff_t callbaseofs;
  int idx;
  int ok;
  uint8_t keep_receiver;
} ApiGetmetafieldPrepare;

static int api_getmetafield_key_claimed(lua_State *L, int idx,
					cTValue *fieldroot,
					int keep_receiver);

static TValue *api_getmetatable_prepare_cp(lua_State *L,
					   lua_CFunction dummy, void *ud)
{
  ApiGetmetatablePrepare *ctx = (ApiGetmetatablePrepare *)ud;
  TValue *root;
  UNUSED(dummy);
  api_indexref_resolve(L, ctx->idx, &ctx->ref);
  if (!api_indexref_valid(&ctx->ref)) {
    ctx->ok = 0;
    return NULL;
  }
  if ((mref(L->maxstack, char) - (char *)L->top) <=
      (ptrdiff_t)sizeof(TValue))
    lj_state_growstack(L, 1);
  root = api_stackroot_push_indexref(L, &ctx->ref, 1);
  root = api_getmt_raw_rooted(L, root, root);
  if (tvisnil(root)) {
    L->top--;
    ctx->ok = 0;
  } else {
    lj_assertL(tvistab(root), "raw metatable helper returned non-table");
    ctx->ok = 1;
  }
  return NULL;
}

static TValue *api_getmetafield_prepare_cp(lua_State *L,
					   lua_CFunction dummy, void *ud)
{
  ApiGetmetafieldPrepare *ctx = (ApiGetmetafieldPrepare *)ud;
  MSize need = ctx->keep_receiver ? 3u : 1u;
  UNUSED(dummy);
  ctx->topofs = savestack(L, L->top);
  if ((mref(L->maxstack, char) - (char *)L->top) <=
      (ptrdiff_t)need*(ptrdiff_t)sizeof(TValue))
    lj_state_growstack(L, need);
  ctx->ok = api_getmetafield_key_claimed(L, ctx->idx, ctx->fieldroot,
					 ctx->keep_receiver);
  if (ctx->ok && ctx->keep_receiver) {
    TValue *receiver = L->top-3;
    TValue *method = receiver+1;
    TValue *scratch = receiver+2;
    TValue *base;
    /* Publish every destination before removing its old semantic root. On
    ** FR2 the scratch slot is the eventual receiver argument; without FR2 it
    ** first retains the method while receiver/method swap places. */
    if (LJ_FR2) {
      copyTV(L, scratch, receiver);
      lj_state_stack_pubtv(L, L, scratch);
      copyTV(L, receiver, method);
      lj_state_stack_pubtv(L, L, receiver);
      setnilV(method);
      base = scratch;
    } else {
      copyTV(L, scratch, method);
      lj_state_stack_pubtv(L, L, scratch);
      copyTV(L, method, receiver);
      lj_state_stack_pubtv(L, L, method);
      copyTV(L, receiver, scratch);
      lj_state_stack_pubtv(L, L, receiver);
      L->top = scratch;
      base = method;
    }
    ctx->callbaseofs = savestack(L, base);
  }
  return NULL;
}

LUA_API int lua_getmetatable(lua_State *L, int idx)
{
  LJStateClaim claim;
  ApiResumeError error;
  ApiGetmetatablePrepare ctx;
  lua_State *errL = api_errstate(L);
  int status;
  memset(&ctx, 0, sizeof(ctx));
  ctx.idx = idx;
  api_resumeclaim_prepare(L, errL, &claim, &error);
  status = api_vm_prepare_claimed(L, errL, &claim, &error, &ctx,
				  api_getmetatable_prepare_cp);
  if (status)
    lj_err_propagate(errL, status);
  api_resume_error_discard(&error);
  lj_state_dropresumeclaim(&claim);
  return ctx.ok;
}

LUALIB_API int luaL_getmetafield(lua_State *L, int idx, const char *field)
{
  LJStateClaim preclaim, claim;
  ApiGCRoot root = { NULL, 0 };
  ApiResumeError error;
  ApiGetmetafieldPrepare ctx;
  lua_State *errL;
  cTValue *keyroot;
  int status;
  api_checkclaim(L, &preclaim);
  lj_state_dropclaim(&preclaim);
  errL = api_errstate(L);
  (void)api_str_newz_rooted(errL, field, &root);
  api_resume_error_reserve(L, errL, &error);
  if (!lj_state_resumeclaim(L, lj_thr_api_id(G(L)), &claim)) {
    api_gcroot_release(&root);
    lj_err_callermsg(errL, "thread busy");
  }
  if (claim.release)
    api_resume_error_activate(&error);
  keyroot = lj_tg_root_anchor_slot_acq(root.tg, root.idx);
  lj_assertL(keyroot != NULL && tvisstr(keyroot),
	     "lost API metafield key root");
  memset(&ctx, 0, sizeof(ctx));
  ctx.idx = idx;
  ctx.fieldroot = keyroot;
  status = api_vm_prepare_claimed(L, errL, &claim, &error, &ctx,
				  api_getmetafield_prepare_cp);
  if (status) {
    api_gcroot_release(&root);
    lj_err_propagate(errL, status);
  }
  api_resume_error_discard(&error);
  api_gcroot_release(&root);
  lj_state_dropresumeclaim(&claim);
  return ctx.ok;
}

static int api_getmetafield_key_claimed(lua_State *L, int idx,
					cTValue *fieldroot,
					int keep_receiver)
{
  ApiIndexRef ref;
  TValue *receiver, *result;
  MSize nslot = keep_receiver ? 3u : 1u;
  api_indexref_resolve(L, idx, &ref);
  if (!api_indexref_valid(&ref))
    return 0;
  receiver = api_stackroot_push_indexref(L, &ref, nslot);
  result = keep_receiver ? receiver+1 : receiver;
  result = api_getmt_raw_rooted(L, receiver, result);
  if (tvisnil(result)) {
    L->top -= nslot;
    return 0;
  }
  lj_assertL(tvistab(result), "raw metafield parent is not a table");
  result = lj_tab_gettv_rooted(L, result, fieldroot, result);
  if (tvisnil(result)) {
    L->top -= nslot;
    return 0;
  }
  return 1;
}

LUA_API void lua_getfenv(lua_State *L, int idx)
{
  LJStateClaim claim;
  lua_State *errL = api_errstate(L);
  TValue snap;
  cTValue *o;
  if (!lj_state_resumeclaim(L, lj_thr_api_id(G(L)), &claim))
    lj_err_callermsg(errL, "thread busy");
  api_checkstack1_claimed(L, errL, &claim);
  o = index2adr_check_read(L, idx, &snap);
  if (tvisfunc(o)) {
    settabV(L, L->top, lj_func_env_acq(funcV(o)));
  } else if (tvisudata(o)) {
    settabV(L, L->top, lj_udata_env_acq(udataV(o)));
  } else if (tvisthread(o)) {
    LJStateClaim thclaim;
    lua_State *L1 = threadV(o);
    GCtab *env;
    if (!lj_state_tryclaim(L1, lj_thr_api_id(G(L)), &thclaim)) {
      lj_state_dropresumeclaim(&claim);
      lj_err_callermsg(errL, "thread busy");
    }
    env = lj_state_env_acq(L1);
    settabV(L, L->top, env);
    lj_state_stack_pubtv(L, L, L->top);
    lj_state_dropclaim(&thclaim);
  } else {
    setnilV(L->top);
  }
  lj_state_stack_pubtv(L, L, L->top);
  incr_top(L);
  lj_state_dropresumeclaim(&claim);
}

LUA_API int lua_next(lua_State *L, int idx)
{
  LJStateClaim claim;
  lua_State *errL = api_errstate(L);
  TValue *troot = NULL, *key;
  ptrdiff_t keyofs;
  int more;
  if (!lj_state_resumeclaim(L, lj_thr_api_id(G(L)), &claim))
    lj_err_callermsg(errL, "thread busy");
  lj_checkapi_slot(1);
  api_checkstack1_claimed(L, errL, &claim);
  /* The iterator admits the receiver from its authoritative slot and can
  ** rebind that slot after a wait. Resolve negative indices before reserving
  ** the value result, including the self-key form lua_next(L, -1). */
  keyofs = savestack(L, L->top-1);
  if (!api_index_is_envroot(idx))
    troot = index2adr_check(L, idx);
  setnilV(L->top);
  lj_state_stack_pubtv(L, L, L->top);
  L->top++;
  if (!troot) {  /* Thread and function environments are GCRef edges. */
    api_checkstack1_claimed(L, errL, &claim);
    troot = api_stackroot_push_index(L, idx);
  }
  lj_checkapi(tvistab(troot), "stack slot %d is not a table", idx);
  key = restorestack(L, keyofs);
  more = lj_tab_next_rooted(L, troot, key, key, key+1, NULL);
  L->top = restorestack(L, keyofs) + (more > 0 ? 2 : 0);
  if (more < 0) {
    lj_state_dropresumeclaim(&claim);
    lj_err_msg(L, LJ_ERR_NEXTIDX);
  }
  lj_state_dropresumeclaim(&claim);
  return more;
}

enum {
  API_UV_RETRY = -1,
  API_UV_INVALID,
  API_UV_OK,
  API_UV_FLUSH,
  API_UV_GROW
};

typedef struct ApiUpvalueFunction {
  cTValue *source;
  TValue value;
  LJGC2Lease lease;
} ApiUpvalueFunction;

static int api_upvalue_function_current(const ApiUpvalueFunction *f)
{
  return tv_rawload_acq(f->source) == tv_rawload(&f->value);
}

/* The claimed frame retains the storage for stack and C upvalue indices.
** A C upvalue or registry index can select a different closure at any time. */
static int api_upvalue_function_try(lua_State *L, int idx, uint32_t uv,
                                    ApiUpvalueFunction *f)
{
  if (api_index_is_envroot(idx))
    return API_UV_INVALID;
  f->source = index2adr(L, idx);
  lj_tv_load_acq(&f->value, f->source);
  if (!tvisfunc(&f->value))
    return API_UV_INVALID;
  if (lj_gc2_tv_lease_acquire(G(L), &f->value, &f->lease) !=
      LJ_GC2_TV_EDGE_VALID || !api_upvalue_function_current(f))
    return API_UV_RETRY;
  return uv < lj_func_nupvalues(funcV(&f->value)) ? API_UV_OK : API_UV_INVALID;
}

/* Stack growth and trace-flush callbacks can move the stack or replace a
** closure edge. Return to the caller for either operation, then resolve the
** original API index again with no outstanding lease. */
static int api_accessupvalue_try(lua_State *L, int idx, uint32_t n,
                                 int store, int flushed, const char **name)
{
  ApiUpvalueFunction f = {0};
  LJGC2Lease cell_lease = {0}, value_lease = {0};
  GCfunc *fn;
  GCobj *parent;
  TValue value, *slot;
  cTValue *input;
  int open = 0, lua, write;
  int status = api_upvalue_function_try(L, idx, n, &f);
  if (status != API_UV_OK)
    goto leave;
  if (!store && L->top + 1 >= tvref(L->maxstack)) {
    status = API_UV_GROW;
    goto leave;
  }
  status = API_UV_RETRY;
  fn = funcV(&f.value);
  lua = isluafunc(fn);
  if (lua) {
    parent = func_uvptr_acq(&fn->l, n);
    if (!lj_func_uv_lease_try(G(L), parent, &cell_lease) ||
        func_uvptr_acq(&fn->l, n) != parent)
      goto leave;
    slot = mref_acq(parent->uv.v, TValue);
    if (slot != &parent->uv.tv) {
      if (!lj_gc2_smr_read_try(G(L)))
        goto leave;
      open = 1;
      slot = mref_acq(parent->uv.v, TValue);
    }
  } else {
    parent = obj2gco(fn);
    slot = &fn->c.upvalue[n];
  }
  input = store ? L->top - 1 : slot;
  if (lj_gc2_root_lease_acquire(G(L), input, &value, &value_lease, 0) !=
      LJ_GC2_TV_EDGE_VALID || !api_upvalue_function_current(&f) ||
      (lua && (func_uvptr_acq(&fn->l, n) != parent ||
               mref_acq(parent->uv.v, TValue) != slot)) ||
      !lj_str_tv_rescue_held(&value))
    goto leave;
  write = store && (!lua || tv_rawload_acq(slot) != tv_rawload(&value));
  /* First attachment retires old code before publishing mt_active. Shared
  ** x64 traces read a closed Lua cell again at each UGET or captured CGET.
  ** C upvalues and open stack aliases still require invalidation. */
  if (write && !flushed &&
      !(LJ_HAS_X64_MT_JIT_HELPERS && lua && !open && mt_active_acq(G(L)))) {
    status = API_UV_FLUSH;
    goto leave;
  }
  *name = lua ? lj_debug_uvname(funcproto(fn), n) : "";
  if (store) {
    /* An equal Lua value needs no invalidation. That observation completes
    ** the assignment even if a sibling immediately writes a different value. */
    if (write) {
      copyTVrel(L, slot, &value);
      if (tvisgcv(&value))
        lj_gc2_barrier_tv_pair_g(G(L), parent, &value);
      if (open)
        lj_gc2_publish_read_root(L, &value, 1);
    }
    L->top--;
  } else {
    copyTVrel(L, L->top, &value);
    L->top++;
    lj_gc2_publish_read_root(L, L->top-1, 1);
  }
  status = API_UV_OK;
leave:
  if (open)
    lj_gc2_smr_read_leave(G(L));
  lj_gc2_lease_release(&value_lease);
  lj_gc2_lease_release(&cell_lease);
  lj_gc2_lease_release(&f.lease);
  return status;
}

static const char *api_accessupvalue(lua_State *L, int idx, int n, int store)
{
  LJStateClaim claim;
  lua_State *errL = api_errstate(L);
  const char *name = NULL;
  int flushed = 0;
  if (!lj_state_resumeclaim(L, lj_thr_api_id(G(L)), &claim))
    lj_err_callermsg(errL, "thread busy");
  if (store)
    lj_checkapi_slot(1);
  for (;;) {
    int status = api_accessupvalue_try(L, idx, (uint32_t)n - 1u,
                                       store, flushed, &name);
    if (status == API_UV_GROW) {
      api_checkstack1_claimed(L, errL, &claim);
    } else if (status == API_UV_FLUSH) {
      api_trace_flush_mutation_claimed(L, errL, &claim);
      flushed = 1;
    } else if (status == API_UV_RETRY) {
      lj_tab_wait_l(L);
    } else {
      break;
    }
  }
  lj_state_dropresumeclaim(&claim);
  return name;
}

static TValue *api_debug_pushlocal(lua_State *L, lua_CFunction dummy, void *ud)
{
  ptrdiff_t ofs = *(ptrdiff_t *)ud;
  UNUSED(dummy);
  lj_state_checkstack(L, 1);
  while (!lj_debug_pushlocal_try(L, restorestack(L, ofs)))
    lj_tab_wait_l(L);
  return NULL;
}

LUA_API const char *lua_getlocal(lua_State *L, const lua_Debug *ar, int n)
{
  lua_State *errL = api_errstate(L);
  ApiResumeError error;
  LJStateClaim claim;
  const char *name;
  TValue *slot;
  api_resumeclaim_prepare(L, errL, &claim, &error);
  slot = lj_debug_local_slot(L, (const lj_Debug *)ar, n, &name, NULL);
  if (slot) {
    /* Stack growth can relocate the local. Protect the same suspended-state
    ** boundary as getinfo and rebind the slot after any growth or retry. */
    ptrdiff_t ofs = savestack(L, slot);
    int status = api_vm_prepare_claimed(L, errL, &claim, &error, &ofs,
                                        api_debug_pushlocal);
    if (status) lj_err_propagate(errL, status);
  }
  api_resume_error_discard(&error);
  lj_state_dropresumeclaim(&claim);
  return name;
}

typedef struct ApiDebugResults {
  GCfunc *fn, *lines;
  int input;
} ApiDebugResults;

static TValue *api_debug_results(lua_State *L, lua_CFunction dummy, void *ud)
{
  ApiDebugResults *ctx = (ApiDebugResults *)ud;
  int push = !ctx->input + (ctx->lines != NULL);
  UNUSED(dummy);
  if (push) lj_state_checkstack(L, push);
  if (!ctx->input) {
    setfuncV(L, L->top, ctx->fn ? ctx->fn : ctx->lines);
    lj_state_stack_pubtv(L, L, L->top);
    L->top++;
  }
  if (ctx->lines) lj_debug_pushactivelines(L, ctx->lines);
  if (!ctx->fn) {
    /* Replace the input function or its temporary root with the line result. */
    copyTVrel(L, L->top-2, L->top-1);
    lj_state_stack_pubtv(L, L, L->top-2);
    L->top--;
  }
  return NULL;
}

LUA_API int lua_getinfo(lua_State *L, const char *what, lua_Debug *ar)
{
  lua_State *errL = api_errstate(L);
  ApiDebugResults ctx = { NULL, NULL, *what == '>' };
  LJStateClaim claim;
  ApiResumeError error;
  GCfunc *input = NULL;
  int ok, status;
  api_resumeclaim_prepare(L, errL, &claim, &error);
  if (ctx.input) {
    if (L->top == L->base || !tvisfunc(L->top-1)) {
      ok = 0;
      goto done;
    }
    input = funcV(L->top-1);
  }
  /* Inspect the suspended frames before installing any protected C frame.
  ** The input function remains rooted on the target stack through allocation. */
  ok = lj_debug_getinfo_claimed(L, what, (lj_Debug *)ar, 0, input,
                                &ctx.fn, &ctx.lines);
  if (ok && (ctx.fn || ctx.lines)) {
    status = api_vm_prepare_claimed(L, errL, &claim, &error, &ctx,
                                    api_debug_results);
    if (status) lj_err_propagate(errL, status);
  } else if (ctx.input) {
    L->top--;
  }
done:
  api_resume_error_discard(&error);
  lj_state_dropresumeclaim(&claim);
  return ok;
}

LUA_API const char *lua_getupvalue(lua_State *L, int idx, int n)
{
  return api_accessupvalue(L, idx, n, 0);
}

LUA_API void *lua_upvalueid(lua_State *L, int idx, int n)
{
  LJStateClaim claim;
  uint32_t uv = (uint32_t)n - 1u;
  void *id = NULL;
  api_checkclaim(L, &claim);
  for (;;) {
    ApiUpvalueFunction f = {0};
    int status = api_upvalue_function_try(L, idx, uv, &f);
    if (status == API_UV_OK) {
      GCfunc *fn = funcV(&f.value);
      id = isluafunc(fn) ? (void *)func_uvptr_acq(&fn->l, uv) :
                          (void *)&fn->c.upvalue[uv];
    }
    lj_gc2_lease_release(&f.lease);
    lj_checkapi(status != API_UV_INVALID, "bad upvalue %d", n);
    if (status != API_UV_RETRY)
      break;
    lj_tab_wait_l(L);
  }
  lj_state_dropclaim(&claim);
  return id;
}

static int api_upvaluejoin_try(lua_State *L, int idx1, uint32_t n1,
                               int idx2, uint32_t n2, int flushed)
{
  ApiUpvalueFunction dest = {0}, source = {0};
  LJGC2Lease old_lease = {0}, lease = {0};
  GCfunc *to, *from;
  GCobj *old, *cell;
  int status = api_upvalue_function_try(L, idx1, n1, &dest);
  if (status != API_UV_OK)
    goto leave;
  status = api_upvalue_function_try(L, idx2, n2, &source);
  if (status != API_UV_OK)
    goto leave;
  to = funcV(&dest.value);
  from = funcV(&source.value);
  if (!isluafunc(to) || !isluafunc(from)) {
    status = API_UV_INVALID;
    goto leave;
  }
  cell = func_uvptr_acq(&from->l, n2);
  old = func_uvptr_acq(&to->l, n1);
  if (old != cell) {
    if (!flushed && !(LJ_HAS_X64_MT_JIT_HELPERS && mt_active_acq(G(L)))) {
      status = API_UV_FLUSH;
      goto leave;
    }
    if (!lj_func_uv_lease_try(G(L), cell, &lease)) {
      status = API_UV_RETRY;
      goto leave;
    }
    /* Only the no-flush fast path needs to inspect the displaced cell.
    ** If it is unavailable, release the leases and use the normal trace
    ** invalidation path. The CAS still verifies the exact old edge. */
    if (!flushed && (!lj_func_uv_lease_try(G(L), old, &old_lease) ||
                     mref_acq(old->uv.v, TValue) != &old->uv.tv ||
                     mref_acq(cell->uv.v, TValue) != &cell->uv.tv)) {
      status = API_UV_FLUSH;
      goto leave;
    }
  }
  if (!api_upvalue_function_current(&dest) ||
      !api_upvalue_function_current(&source) ||
      func_uvptr_acq(&from->l, n2) != cell ||
      func_uvptr_acq(&to->l, n1) != old) {
    status = API_UV_RETRY;
  } else if (old != cell) {
    if (gcref_cas(&to->l.uvptr[n1], &old, cell))
      lj_gc_pubobjobj(L, to, cell);
    else
      status = API_UV_RETRY;
  }
leave:
  lj_gc2_lease_release(&old_lease);
  lj_gc2_lease_release(&lease);
  lj_gc2_lease_release(&source.lease);
  lj_gc2_lease_release(&dest.lease);
  return status;
}

LUA_API void lua_upvaluejoin(lua_State *L, int idx1, int n1, int idx2, int n2)
{
  LJStateClaim claim;
  lua_State *errL = api_errstate(L);
  int flushed = 0;
  if (!lj_state_resumeclaim(L, lj_thr_api_id(G(L)), &claim))
    lj_err_callermsg(errL, "thread busy");
  for (;;) {
    int status = api_upvaluejoin_try(L, idx1, (uint32_t)n1 - 1u,
                                    idx2, (uint32_t)n2 - 1u, flushed);
    lj_checkapi(status != API_UV_INVALID, "invalid Lua upvalue join");
    if (status == API_UV_FLUSH) {
      api_trace_flush_mutation_claimed(L, errL, &claim);
      flushed = 1;
    } else if (status == API_UV_RETRY) {
      lj_tab_wait_l(L);
    } else {
      break;
    }
  }
  lj_state_dropresumeclaim(&claim);
}

LUALIB_API void *luaL_testudata(lua_State *L, int idx, const char *tname)
{
  LJStateClaim claim;
  ApiGCRoot root = { NULL, 0 };
  ApiGCRoot regroot = { NULL, 0 };
  ApiGCRoot mtroot = { NULL, 0 };
  lua_State *errL;
  TValue snap, nilv;
  TValue *keyslot, *regslot, *mtslot;
  cTValue *o;
  void *p = NULL;
  api_checkclaim(L, &claim);
  o = index2adr_read(L, idx, &snap);
  if (!tvisudata(o)) {
    lj_state_dropclaim(&claim);
    return NULL;
  }
  lj_state_dropclaim(&claim);
  errL = api_errstate(L);
  (void)api_str_newz_rooted(errL, tname, &root);
  if (LJ_UNLIKELY(!lj_tg_root_anchor_reserve_nothrow(errL, L2TG(errL)))) {
    api_gcroot_release(&root);
    lj_err_mem(errL);
  }
  regslot = api_gcroot_capture_edge_reserved(
    errL, registry(errL), &regroot);
  lj_assertX(tvistab(regslot), "registry root is not a table");
  if (LJ_UNLIKELY(!lj_tg_root_anchor_reserve_nothrow(errL, L2TG(errL)))) {
    api_gcroot_release(&regroot);
    api_gcroot_release(&root);
    lj_err_mem(errL);
  }
  setnilV(&nilv);
  (void)api_gcroot_push_reserved(errL, &nilv, &mtroot);
  if (!lj_state_tryclaim(L, lj_thr_api_id(G(L)), &claim)) {
    api_gcroot_release(&mtroot);
    api_gcroot_release(&regroot);
    api_gcroot_release(&root);
    lj_err_callermsg(errL, "thread busy");
  }
  o = index2adr_read(L, idx, &snap);
  if (tvisudata(o)) {
    keyslot = lj_tg_root_anchor_slot_acq(root.tg, root.idx);
    regslot = lj_tg_root_anchor_slot_acq(regroot.tg, regroot.idx);
    mtslot = lj_tg_root_anchor_slot_acq(mtroot.tg, mtroot.idx);
    lj_assertX(keyslot != NULL && regslot != NULL && mtslot != NULL,
	       "missing testudata lookup root");
    (void)lj_tab_gettv_rooted(errL, regslot, keyslot, mtslot);
    /* The rooted registry lookup may wait. Reload the selected API edge only
    ** afterwards, then retain that exact userdata incarnation through its
    ** final metatable/body access. A shared C-upvalue may race replacement;
    ** either valid incarnation is a lawful racy result, never a stale body. */
    for (;;) {
      LJGC2Lease udlease;
      TValue udsnap;
      TValue *udedge;
      GCudata *ud;
      int status;
      udedge = index2adr(L, idx);
      status = lj_gc2_root_lease_acquire(G(L), udedge, &udsnap, &udlease, 0);
      if (status == LJ_GC2_TV_EDGE_RETRY) {
        lj_tab_wait_l(L);
        continue;
      }
      if (status != LJ_GC2_TV_EDGE_VALID)
        break;
      if (tvisudata(&udsnap)) {
        ud = udataV(&udsnap);
        mtslot = lj_tg_root_anchor_slot_acq(mtroot.tg, mtroot.idx);
        if (tvistab(mtslot) && tabV(mtslot) == lj_udata_metatable_acq(ud))
          p = uddata(ud);
      }
      lj_gc2_lease_release(&udlease);
      break;
    }
  }
  lj_state_dropclaim(&claim);
  api_gcroot_release(&mtroot);
  api_gcroot_release(&regroot);
  api_gcroot_release(&root);
  return p;  /* NULL if value is not a userdata with a matching metatable. */
}

LUALIB_API void *luaL_checkudata(lua_State *L, int idx, const char *tname)
{
  void *p = luaL_testudata(L, idx, tname);
  if (!p) lj_err_argtype(L, idx, tname);
  return p;
}

/* -- Object setters ------------------------------------------------------ */

typedef struct ApiSetPrepare {
  const char *field;
  ptrdiff_t resulttopofs;
  ptrdiff_t valofs;
  ptrdiff_t callbaseofs;
  int idx;
  uint8_t receiver_root;
  uint8_t call;
} ApiSetPrepare;

static TValue *api_set_prepare_cp(lua_State *L, lua_CFunction dummy, void *ud)
{
  ApiSetPrepare *ctx = (ApiSetPrepare *)ud;
  TValue *key, *val;
  cTValue *t;
  int idx = ctx->idx;
  MSize need = (MSize)ctx->receiver_root + (ctx->field != NULL ? 1u : 0u);
  UNUSED(dummy);
  lj_checkapi_slot(ctx->field != NULL ? 1 : 2);
  ctx->resulttopofs = savestack(L, L->top - (ctx->field != NULL ? 1 : 2));
  if (ctx->field != NULL && idx < 0 && idx > LUA_REGISTRYINDEX)
    idx = (int)(L->top - L->base) + idx + 1;
  if (need != 0 &&
      (mref(L->maxstack, char) - (char *)L->top) <=
      (ptrdiff_t)need*(ptrdiff_t)sizeof(TValue))
    lj_state_growstack(L, need);
  if (ctx->field != NULL) {
    api_test_field_key_alloc(L);
    setstrV(L, L->top, lj_str_newz(L, ctx->field));
    lj_state_stack_pubtv(L, L, L->top);
    L->top++;
  }
  if (ctx->receiver_root) {
    t = api_stackroot_push_index(L, idx);
  } else {
    t = index2adr_check(L, idx);
  }
  /* setfield appends its key above the original value. settable already
  ** has a key below the value. Neither operand needs to move. */
  key = restorestack(L, ctx->resulttopofs);
  if (ctx->field != NULL) {
    val = key;
    key++;
  } else {
    val = key+1;
  }
  ctx->valofs = savestack(L, val);
  if (lj_meta_tsettv_pair(L, t, key, val)) {
    L->top = restorestack(L, ctx->resulttopofs);
    return NULL;
  }
  {
    TValue *base = L->top;
    copyTV(L, base+2, restorestack(L, ctx->valofs));
    L->top = base+3;
    ctx->callbaseofs = savestack(L, base);
    ctx->call = 1;
  }
  return NULL;
}

LUA_API void lua_settable(lua_State *L, int idx)
{
  LJStateClaim claim;
  ApiResumeError error;
  ApiSetPrepare ctx;
  lua_State *errL = api_errstate(L);
  ptrdiff_t entrytopofs;
  int status;
  memset(&ctx, 0, sizeof(ctx));
  ctx.idx = idx;
  ctx.receiver_root = (uint8_t)api_index_is_envroot(idx);
  api_resumeclaim_prepare(L, errL, &claim, &error);
  entrytopofs = savestack(L, L->top);
  status = api_vm_prepare_entry_claimed(
    L, errL, &claim, &error, entrytopofs, &ctx, api_set_prepare_cp);
  if (status)
    lj_err_propagate(errL, status);
  if (ctx.call) {
    TValue *base = restorestack(L, ctx.callbaseofs);
    status = api_vm_call_prepared_claimed(
      L, base, 0+1, &claim, &error, errL, entrytopofs);
    if (status)
      lj_err_propagate(errL, status);
    L->top = restorestack(L, ctx.resulttopofs);
  }
  api_resume_error_discard(&error);
  lj_state_dropresumeclaim(&claim);
}

LUA_API void lua_setfield(lua_State *L, int idx, const char *k)
{
  LJStateClaim claim;
  ApiResumeError error;
  ApiSetPrepare ctx;
  lua_State *errL = api_errstate(L);
  ptrdiff_t entrytopofs;
  int status;
  memset(&ctx, 0, sizeof(ctx));
  ctx.idx = idx;
  ctx.field = k;
  ctx.receiver_root = (uint8_t)api_index_is_envroot(idx);
  api_resumeclaim_prepare(L, errL, &claim, &error);
  entrytopofs = savestack(L, L->top);
  status = api_vm_prepare_entry_claimed(
    L, errL, &claim, &error, entrytopofs, &ctx, api_set_prepare_cp);
  if (status)
    lj_err_propagate(errL, status);
  if (ctx.call) {
    TValue *base = restorestack(L, ctx.callbaseofs);
    status = api_vm_call_prepared_claimed(
      L, base, 0+1, &claim, &error, errL, entrytopofs);
    if (status)
      lj_err_propagate(errL, status);
    L->top = restorestack(L, ctx.resulttopofs);
  }
  api_resume_error_discard(&error);
  lj_state_dropresumeclaim(&claim);
}

LUA_API void lua_rawset(lua_State *L, int idx)
{
  LJStateClaim claim;
  lua_State *errL = api_errstate(L);
  TValue *troot;
  GCtab *t;
  TValue *dst, *key, *val;
  ptrdiff_t trootofs, keyofs, valofs;
  if (!lj_state_resumeclaim(L, lj_thr_api_id(G(L)), &claim))
    lj_err_callermsg(errL, "thread busy");
  lj_checkapi_slot(2);
  api_checkstack1_claimed(L, errL, &claim);
  troot = api_stackroot_push_index(L, idx);
  lj_checkapi(tvistab(troot), "stack slot %d is not a table", idx);
  key = L->top-3;
  val = key+1;
  trootofs = savestack(L, troot);
  keyofs = savestack(L, key);
  valofs = savestack(L, val);
  for (;;) {
    int rc;
    troot = restorestack(L, trootofs);
    key = restorestack(L, keyofs);
    val = restorestack(L, valofs);
    t = tabV(troot);
    dst = lj_tab_set(L, t, key);
    /* lj_tab_set() may resize, wait or relocate L's stack. Rebind every
    ** stack-backed operand before the keyed CAS. */
    troot = restorestack(L, trootofs);
    key = restorestack(L, keyofs);
    val = restorestack(L, valofs);
    t = tabV(troot);
    rc = lj_tab_trystoretv_cas_keyed(L, t, dst, key, val);
    if (rc == LJ_TAB_STORE_CAS_OK)
      break;
    lj_tab_store_wait_l(L);  /* C API rawset saw stale/FORWARD slot. */
  }
  troot = restorestack(L, trootofs);
  key = restorestack(L, keyofs);
  val = restorestack(L, valofs);
  t = tabV(troot);
  lj_gc2_barrier_weak_write(L, t, key, val);
  troot = restorestack(L, trootofs);
  key = restorestack(L, keyofs);
  t = tabV(troot);
  lj_gc_pubtabkey(L, t, key);
  troot = restorestack(L, trootofs);
  val = restorestack(L, valofs);
  t = tabV(troot);
  lj_gc_pubtabtv(L, t, val);
  L->top = restorestack(L, keyofs);
  lj_state_dropresumeclaim(&claim);
}

LUA_API void lua_rawseti(lua_State *L, int idx, int n)
{
  LJStateClaim claim;
  lua_State *errL = api_errstate(L);
  TValue *troot;
  GCtab *t;
  TValue *dst, *src;
  TValue key;
  ptrdiff_t trootofs, srcofs;
  if (!lj_state_resumeclaim(L, lj_thr_api_id(G(L)), &claim))
    lj_err_callermsg(errL, "thread busy");
  lj_checkapi_slot(1);
  api_checkstack1_claimed(L, errL, &claim);
  troot = api_stackroot_push_index(L, idx);
  lj_checkapi(tvistab(troot), "stack slot %d is not a table", idx);
  src = L->top-2;
  trootofs = savestack(L, troot);
  srcofs = savestack(L, src);
  setintV(&key, n);
  for (;;) {
    int rc;
    troot = restorestack(L, trootofs);
    src = restorestack(L, srcofs);
    t = tabV(troot);
    dst = lj_tab_setint(L, t, n);
    /* Rebind the receiver and source after a resize/wait-capable lookup. */
    troot = restorestack(L, trootofs);
    src = restorestack(L, srcofs);
    t = tabV(troot);
    rc = lj_tab_trystoretv_cas_keyed(L, t, dst, &key, src);
    if (rc == LJ_TAB_STORE_CAS_OK)
      break;
    lj_tab_store_wait_l(L);  /* C API rawseti saw stale/FORWARD slot. */
  }
  troot = restorestack(L, trootofs);
  src = restorestack(L, srcofs);
  t = tabV(troot);
  lj_gc2_barrier_weak_write(L, t, &key, src);
  troot = restorestack(L, trootofs);
  src = restorestack(L, srcofs);
  t = tabV(troot);
  lj_gc_pubtabtv(L, t, src);
  L->top = restorestack(L, srcofs);
  lj_state_dropresumeclaim(&claim);
}

LUA_API int lua_setmetatable(lua_State *L, int idx)
{
  LJStateClaim claim;
  lua_State *errL = api_errstate(L);
  global_State *g;
  GCtab *mt;
  TValue snap;
  cTValue *o;
  if (!lj_state_resumeclaim(L, lj_thr_api_id(G(L)), &claim))
    lj_err_callermsg(errL, "thread busy");
  o = index2adr_check_read(L, idx, &snap);
  lj_checkapi_slot(1);
  if (tvisnil(L->top-1)) {
    mt = NULL;
  } else {
    lj_checkapi(tvistab(L->top-1), "top stack slot is not a table");
    mt = tabV(L->top-1);
  }
  g = G(L);
  if (mt)
    lj_tab_nomm_rel(mt, 0);  /* Do not trust stale metamethod miss caches. */
  if (tvistab(o)) {
    lj_tab_metatable_rel(tabV(o), mt);
    if (mt)
      lj_gc_pubtabobj(L, tabV(o), mt);
  } else if (tvisudata(o)) {
    GCudata *ud = udataV(o);
    GCtab *oldmt = lj_udata_metatable_acq(ud);
    TValue oldv, newv;
    int oldfin = lj_meta_fasttv(g, oldmt, MM_gc, &oldv) != NULL;
    int newfin = lj_meta_fasttv(g, mt, MM_gc, &newv) != NULL;
    if (mt)
      lj_gc2_finreg_udata_register(L, g, obj2gco(ud));
    lj_udata_metatable_rel(ud, mt);
    if (mt)
      lj_gc_pubobjobj(L, ud, mt);
    if (newfin) {
      (void)lj_gc2_finreg_udata_set(g, obj2gco(ud), 1);
    } else if (oldfin) {
      if (lj_gc2_finreg_udata_set(g, obj2gco(ud), 0) < 0)
	lj_gc2_finreg_udata_forget(g, obj2gco(ud));
    }
  } else {
    /* Flush cache, since traces specialize to basemt. But not during __gc. */
    api_trace_flush_mutation_claimed(L, errL, &claim);
    o = index_iscupvalue(idx) ? &snap :
	index2adr(L, idx);  /* Stack may have been reallocated. */
    if (tvisbool(o)) {
      /* NOBARRIER: basemt is a GC root. */
      lj_basemt_it_rel(g, LJ_TTRUE, mt);
      lj_basemt_it_rel(g, LJ_TFALSE, mt);
    } else {
      /* NOBARRIER: basemt is a GC root. */
      lj_basemt_obj_rel(g, o, mt);
    }
  }
  L->top--;
  lj_state_dropresumeclaim(&claim);
  return 1;
}

LUALIB_API void luaL_setmetatable(lua_State *L, const char *tname)
{
  lua_getfield(L, LUA_REGISTRYINDEX, tname);
  lua_setmetatable(L, -2);
}

LUA_API int lua_setfenv(lua_State *L, int idx)
{
  LJStateClaim claim;
  lua_State *errL = api_errstate(L);
  TValue snap;
  cTValue *o;
  GCtab *t;
  if (!lj_state_resumeclaim(L, lj_thr_api_id(G(L)), &claim))
    lj_err_callermsg(errL, "thread busy");
  o = index2adr_check_read(L, idx, &snap);
  lj_checkapi_slot(1);
  lj_checkapi(tvistab(L->top-1), "top stack slot is not a table");
  t = tabV(L->top-1);
  if (tvisfunc(o)) {
    GCfunc *fn = funcV(o);
    api_trace_flush_mutation_claimed(L, errL, &claim);
    lj_func_env_rel(fn, t);
    lj_gc_pubobjobj(L, fn, t);
  } else if (tvisudata(o)) {
    GCudata *ud = udataV(o);
    lj_udata_env_rel(ud, t);
    lj_gc_pubobjobj(L, ud, t);
  } else if (tvisthread(o)) {
    lua_State *L1 = threadV(o);
    LJStateClaim thclaim;
    api_trace_flush_mutation_claimed(L, errL, &claim);
    if (!lj_state_tryclaim(L1, lj_thr_api_id(G(L)), &thclaim)) {
      lj_state_dropresumeclaim(&claim);
      lj_err_callermsg(errL, "thread busy");
    }
    lj_state_env_rel(L1, t);
    lj_state_dropclaim(&thclaim);
    lj_gc_pubobjobj(L, obj2gco(L1), t);
  } else {
    L->top--;
    lj_state_dropresumeclaim(&claim);
    return 0;
  }
  L->top--;
  lj_state_dropresumeclaim(&claim);
  return 1;
}

LUA_API const char *lua_setupvalue(lua_State *L, int idx, int n)
{
  return api_accessupvalue(L, idx, n, 1);
}

/* -- Calls --------------------------------------------------------------- */

static TValue *api_call_base(lua_State *L, int nargs)
{
  TValue *o = L->top, *base = o - nargs;
  TValue *p;
  L->top = o+1;
  for (; o > base; o--) copyTV(L, o, o-1);
  setnilV(o);
  for (p = o; p < L->top; p++)
    lj_state_stack_pubtv(L, L, p);
  return o+1;
}

LUA_API void lua_call(lua_State *L, int nargs, int nresults)
{
  LJStateClaim claim;
  if (!lj_state_resumeclaim(L, lj_thr_api_id(G(L)), &claim))
    lj_err_callermsg(api_errstate(L), "thread busy");
  lj_checkapi(L->status == LUA_OK || L->status == LUA_ERRERR,
	      "thread called in wrong state %d", L->status);
  lj_checkapi_slot(nargs+1);
  if (claim.release) {
    global_State *g = G(L);
    uint8_t oldh = hook_save(g);
    int status = lj_vm_pcall_unwind(L, api_call_base(L, nargs), nresults+1, 0);
    if (status)
      hook_restore(g, oldh);
    lj_state_dropresumeclaim(&claim);
    if (status)
      lj_err_throw(L, status);
  } else {
    lj_vm_call(L, api_call_base(L, nargs), nresults+1);
    lj_state_dropresumeclaim(&claim);
  }
}

LUA_API int lua_pcall(lua_State *L, int nargs, int nresults, int errfunc)
{
  global_State *g = G(L);
  uint8_t oldh;
  LJStateClaim claim;
  TValue *base;
  ptrdiff_t ef;
  int status, certify_main;
  if (!lj_state_resumeclaim(L, lj_thr_api_id(g), &claim))
    lj_err_callermsg(api_errstate(L), "thread busy");
  oldh = hook_save(g);
  lj_checkapi(L->status == LUA_OK || L->status == LUA_ERRERR,
	      "thread called in wrong state %d", L->status);
  lj_checkapi_slot(nargs+1);
  if (errfunc == 0) {
    ef = 0;
  } else {
    cTValue *o = index2adr_stack(L, errfunc);
    ef = savestack(L, o);
  }
  base = api_call_base(L, nargs);
  /* Only a direct embedding entry or an entry from the audited standalone
  ** frontend can certify the main frame. Nested host calls cannot. */
  certify_main = L == mainthread_acq(g) && L2TG(L) == g->main_tg &&
		 cframe_raw(L->cframe) == g->main_tg->str_vm_outer_cframe;
  if (certify_main)
    la_store32_rel(&g->main_tg->str_vm_main_pcall, 1);
  status = lj_vm_pcall_unwind(L, base, nresults+1, ef);
  if (certify_main)
    la_store32_rel(&g->main_tg->str_vm_main_pcall, 0);
  if (status) hook_restore(g, oldh);
  lj_state_dropresumeclaim(&claim);
  return status;
}

static TValue *cpcall(lua_State *L, lua_CFunction func, void *ud)
{
  uint32_t anchoridx;
  GCfunc *fn;
  TValue fnv, *top;
#if LJ_64
  ud = lj_lightud_intern(L, ud);
#endif
  fn = lj_func_newC(L, 0, getcurrenv(L), &anchoridx);
  top = L->top;
  fn->c.f = func;
  setfuncV(L, &fnv, fn);
  copyTVrel(L, top++, &fnv);
  if (LJ_FR2) setnilV(top++);
  setrawlightudV(top++, ud);
  cframe_nres(L->cframe) = 1+0;  /* Zero results. */
  L->top = top;
  lj_state_stack_pubrange(L, L);
  lj_tg_root_anchor_pop(L2TG(L), anchoridx);
  return top-1;  /* Now call the newly allocated C function. */
}

LUA_API int lua_cpcall(lua_State *L, lua_CFunction func, void *ud)
{
  global_State *g = G(L);
  uint8_t oldh;
  LJStateClaim claim;
  int status;
  if (!lj_state_resumeclaim(L, lj_thr_api_id(g), &claim))
    lj_err_callermsg(api_errstate(L), "thread busy");
  oldh = hook_save(g);
  lj_checkapi(L->status == LUA_OK || L->status == LUA_ERRERR,
	      "thread called in wrong state %d", L->status);
  status = lj_vm_cpcall(L, func, ud, cpcall);
  if (status) hook_restore(g, oldh);
  lj_state_dropresumeclaim(&claim);
  return status;
}

LUALIB_API int luaL_callmeta(lua_State *L, int idx, const char *field)
{
  LJStateClaim preclaim, claim;
  ApiGCRoot root = { NULL, 0 };
  ApiResumeError error;
  ApiGetmetafieldPrepare ctx;
  lua_State *errL;
  cTValue *keyroot;
  int status;
  api_checkclaim(L, &preclaim);
  lj_state_dropclaim(&preclaim);
  errL = api_errstate(L);
  (void)api_str_newz_rooted(errL, field, &root);
  api_resume_error_reserve(L, errL, &error);
  if (!lj_state_resumeclaim(L, lj_thr_api_id(G(L)), &claim)) {
    api_gcroot_release(&root);
    lj_err_callermsg(errL, "thread busy");
  }
  if (claim.release)
    api_resume_error_activate(&error);
  keyroot = lj_tg_root_anchor_slot_acq(root.tg, root.idx);
  lj_assertL(keyroot != NULL && tvisstr(keyroot),
	     "lost API callmeta key root");
  memset(&ctx, 0, sizeof(ctx));
  ctx.idx = idx;
  ctx.fieldroot = keyroot;
  ctx.keep_receiver = 1;
  status = api_vm_prepare_claimed(L, errL, &claim, &error, &ctx,
				  api_getmetafield_prepare_cp);
  if (status) {
    api_gcroot_release(&root);
    lj_err_propagate(errL, status);
  }
  api_gcroot_release(&root);
  if (ctx.ok) {
    TValue *base = restorestack(L, ctx.callbaseofs);
    status = api_vm_call_prepared_claimed(L, base, 1+1, &claim, &error,
					  errL, ctx.topofs);
    if (status)
      lj_err_propagate(errL, status);
  }
  api_resume_error_discard(&error);
  lj_state_dropresumeclaim(&claim);
  return ctx.ok;
}

/* -- Coroutine yield and resume ------------------------------------------ */

LUA_API int lua_isyieldable(lua_State *L)
{
  LJStateClaim claim;
  int ok;
  if (!lj_state_tryclaim(L, lj_thr_api_id(G(L)), &claim))
    lj_err_callermsg(api_errstate(L), "thread busy");
  ok = cframe_canyield(L->cframe);
  lj_state_dropclaim(&claim);
  return ok;
}

LUA_API int lua_yield(lua_State *L, int nresults)
{
  void *cf = L->cframe;
  global_State *g = G(L);
  if (cframe_canyield(cf)) {
    cf = cframe_raw(cf);
    if (!hook_active(g)) {  /* Regular yield: move results down if needed. */
      cTValue *f = L->top - nresults;
      if (f > L->base) {
	TValue *t = L->base;
	while (--nresults >= 0) copyTV(L, t++, f++);
	L->top = t;
      }
      L->cframe = NULL;
      L->status = LUA_YIELD;
      return -1;
    } else {  /* Yield from hook: add a pseudo-frame. */
      TValue *top = L->top;
      hook_leave(g);
      (top++)->u64 = cframe_multres(cf);
      setcont(top, lj_cont_hook);
      if (LJ_FR2) top++;
      setframe_pc(top, cframe_pc(cf)-1);
      top++;
      setframe_gc(top, obj2gco(L), LJ_TTHREAD);
      if (LJ_FR2) top++;
      setframe_ftsz(top, ((char *)(top+1)-(char *)L->base)+FRAME_CONT);
      L->top = L->base = top+1;
#if ((defined(__GNUC__) || defined(__clang__)) && (LJ_TARGET_X64 || defined(LUAJIT_UNWIND_EXTERNAL)) && !LJ_NO_UNWIND) || LJ_TARGET_WINDOWS
      lj_err_throw(L, LUA_YIELD);
#else
      L->cframe = NULL;
      L->status = LUA_YIELD;
      lj_vm_unwind_c(cf, LUA_YIELD);
#endif
    }
  }
  lj_err_msg(L, LJ_ERR_CYIELD);
  return 0;  /* unreachable */
}

static TValue *api_resume_invalid_cp(lua_State *L, lua_CFunction dummy,
				     void *ud)
{
  UNUSED(dummy); UNUSED(ud);
  L->top = L->base;
  setstrV(L, L->top, lj_err_str(L, LJ_ERR_COSUSP));
  incr_top(L);
  return NULL;
}

LUA_API int lua_resume(lua_State *L, int nargs)
{
  LJStateClaim claim;
  int status;
  if (!lj_state_resumeclaim(L, lj_thr_api_id(G(L)), &claim))
    lj_err_callermsg(api_errstate(L), "thread busy");
  if (L->cframe == NULL && L->status <= LUA_YIELD) {
    status = lj_vm_resume_unwind(L,
      L->status == LUA_OK ? api_call_base(L, nargs) : L->top - nargs,
      0, 0);
  } else if (!claim.release) {
    /* An already-running target has its own caller and error handler. */
    (void)api_resume_invalid_cp(L, NULL, NULL);
    status = LUA_ERRRUN;
  } else {
    /* This caller temporarily owns a failed coroutine. Return construction
    ** errors on that coroutine, with the error value supplied by the VM. */
    LJStateResumeBoundary boundary;
    uint8_t oldstatus = L->status;
    lj_state_resumeboundary_begin(&claim, &boundary);
    status = lj_vm_cpcall(L, NULL, NULL, api_resume_invalid_cp);
    L->status = oldstatus;
    lj_state_resumeboundary_restore(&claim, &boundary, status);
    if (status == LUA_OK) status = LUA_ERRRUN;
  }
  lj_state_dropresumeclaim(&claim);
  return status;
}

/* -- GC and memory management -------------------------------------------- */

static GCSize api_gc_restart_threshold(global_State *g)
{
  GCSize total = lj_gc_total_load(g);
  return (total/100) * lj_gc_pause_load(g);
}

static TValue *api_gc_collect_cp(lua_State *L, lua_CFunction dummy, void *ud)
{
  int *result = (int *)ud;
  UNUSED(dummy);
  *result = lj_gc2_collect_active(L);
  /* Another Lua owner can complete the terminal epoch even without a pool.
  ** The explicit requester still owes its owner-local string checkpoint. */
  if (*result)
    (void)lj_str_gc2_reclaim_checkpoint(G(L), 1u + 2u * LJ_GC2_GRACE_EPOCHS);
  return NULL;
}

typedef struct ApiGCStep {
  uint32_t budget;
  int done;
} ApiGCStep;

static TValue *api_gc_step_cp(lua_State *L, lua_CFunction dummy, void *ud)
{
  ApiGCStep *step = (ApiGCStep *)ud;
  UNUSED(dummy);
  /* An IDLE checkpoint that advances retirement uses one unit. A pin or
  ** refused admission cannot monopolize future public steps. */
  if (lj_str_gc2_reclaim_checkpoint(G(L), LJ_GC2_GRACE_EPOCHS) && --step->budget == 0)
    return NULL;
  step->done = lj_gc2_step_explicit(L, step->budget);
  /* A bounded call can lose every quantum to a pool worker on the same CPU.
  ** Offer that actor a turn without waiting for its token or entering a
  ** native-to-VM safepoint, which could block behind its handshake. */
  if (!step->done && gc2_n_workers_acq(G(L)) != 0 &&
      gc2_worker_active_acq(G(L)) != 0 && lj_str_gc2_sweep_pending(G(L)))
    lj_thr_sched_yield();
  return NULL;
}

LUA_API int lua_gc(lua_State *L, int what, int data)
{
  global_State *g = G(L);
  int res = 0;
  if (what == LUA_GCCOLLECT || what == LUA_GCSTEP) {
    (void)lj_thr_api_tg(g);
    lj_gc2_clear_unused_call_slots(L);
  }
  switch (what) {
  case LUA_GCSTOP:
    lj_gc_auto_stop(g);
    la_store32_rel(&g->str.auto_stage_tid, 0);
    break;
  case LUA_GCRESTART:
    {
      lj_gc_auto_restart(g, data == -1 ? api_gc_restart_threshold(g) :
			       lj_gc_total_load(g));
    }
    break;
  case LUA_GCCOLLECT:
    /* String reclamation is requested at this explicit major boundary.
    ** Active Lua workers must complete owner-local root scans before a
    ** quarantined body can commit; unsupported cohorts defer reclamation. */
    {
      int collected = 0;
      int owns_request = lj_str_gc2_reclaim_request(g, LJ_STR_RECLAIM_FULL);
      int errcode;
      /* Preserve full-GC scheduling for peers and reentrant callers without
      ** letting either cancel the initiating collector's string request. */
      (void)la_add32_acqrel(&g->gc2.explicit_collectors, 1);
      errcode = lj_vm_cpcall(L, NULL, &collected, api_gc_collect_cp);
      if (owns_request > 0)
	lj_str_gc2_reclaim_cancel(g);
      (void)la_sub32_acqrel(&g->gc2.explicit_collectors, 1);
      if (LJ_UNLIKELY(errcode != LUA_OK))
	lj_err_throw(L, errcode);
      UNUSED(collected);
    }
    lj_gc_auto_restart(g, api_gc_restart_threshold(g));
    break;
  case LUA_GCCOUNT:
    res = (int)(lj_gc_total_load(g) >> 10);
    break;
  case LUA_GCCOUNTB:
    res = (int)(lj_gc_total_load(g) & 0x3ff);
    break;
  case LUA_GCSTEP:
    /* An explicit step after STOP resumes automatic collection as well as
    ** driving this bounded turn. Preserve any active finalizer's pause. */
    if (!lj_gc_auto_enabled(g))
      lj_gc_auto_restart(g, api_gc_restart_threshold(g));
    {
      uint32_t budget = data > 0 ? (uint32_t)data : 1u;
      int scope;
      if (LJ_UNLIKELY(gc2_finalizer_active_acq(g))) {
        res = lj_gc2_step_reentrant(L, budget);
        break;
      }
      scope = lj_str_gc2_reclaim_request(g, LJ_STR_RECLAIM_STEP);
      if (scope > 0) {
	ApiGCStep step = { budget, 0 };
	int errcode = lj_vm_cpcall(L, NULL, &step, api_gc_step_cp);
	lj_str_gc2_reclaim_cancel(g);
	if (LJ_UNLIKELY(errcode != LUA_OK))
	  lj_err_throw(L, errcode);
	res = step.done;
      } else if (scope == 0) {
	res = lj_gc2_step_explicit(L, budget);
      }
      /* An enclosing main collector already owns the request and phase. */
    }
    break;
  case LUA_GCSETPAUSE:
    res = (int)lj_gc2_set_pause(g, (MSize)data);
    lj_gc2_publish_idle_threshold(g);
    break;
  case LUA_GCSETSTEPMUL:
    res = (int)lj_gc_stepmul_xchg(g, (MSize)data);
    break;
  case LUA_GCISRUNNING:
    res = lj_gc_auto_enabled(g);
    break;
  default:
    res = -1;  /* Invalid option. */
  }
  return res;
}

LUA_API lua_Alloc lua_getallocf(lua_State *L, void **ud)
{
#if LJ_HAS_ARENA_HOST_ALLOC
  return lj_arena_host_get(&L2GG(L)->arena_host_alloc, ud);
#else
  global_State *g = G(L);
  if (ud) *ud = g->allocd;
  return g->allocf;
#endif
}

LUA_API void lua_setallocf(lua_State *L, lua_Alloc f, void *ud)
{
#if LJ_HAS_ARENA_HOST_ALLOC
  lj_arena_host_set(&L2GG(L)->arena_host_alloc, f, ud);
#elif LJ_GC2_INTERNAL_ALLOCATOR_ONLY
  /* Temporary GC2 policy: preserve the arena ownership domain. */
  UNUSED(L); UNUSED(f); UNUSED(ud);
#else
  global_State *g = G(L);
  uint32_t arena = (f == lj_arena_allocf);
  if (!arena)
    la_store32_rel(&g->allocf_arena, 0);
  g->allocd = ud;
  g->allocf = f;
  if (arena)
    la_store32_rel(&g->allocf_arena, 1);
#endif
}
