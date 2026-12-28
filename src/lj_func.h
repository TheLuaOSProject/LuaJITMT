/*
** Function handling (prototypes, functions and upvalues).
** Copyright (C) 2005-2026 Mike Pall. See Copyright Notice in luajit.h
*/

#ifndef _LJ_FUNC_H
#define _LJ_FUNC_H

#include "lj_obj.h"

/* Prototypes. */
LJ_FUNC void LJ_FASTCALL lj_func_freeproto(global_State *g, GCproto *pt);

/* Upvalues. */
/* The first shared admission retires code that could have constified a
** captured value. Subsequent shared traces resolve closed cells at run time
** on these targets. C upvalues and open aliases have no such guarantee. */
static LJ_AINLINE int lj_func_shared_cell_loads(global_State *g)
{
  return LJ_HAS_X64_MT_JIT_HELPERS && mt_active_acq(g);
}

struct LJGC2Lease;
LJ_FUNC int lj_func_uv_lease_try(global_State *g, GCobj *obj,
                                 struct LJGC2Lease *lease);
LJ_FUNCA GCupval *LJ_FASTCALL lj_func_newuvcell(lua_State *L);
LJ_FUNCA void LJ_FASTCALL lj_func_closeuv(lua_State *L, TValue *level);
LJ_FUNCA void lj_func_accessuv_vm(lua_State *L, BCIns ins);
LJ_FUNC void LJ_FASTCALL lj_func_freeuv(global_State *g, GCupval *uv);
/* Nonwaiting rooted closed-upvalue access for exact native certificates.
** A refusal returns zero before effect and leaves all roots unchanged. */
LJ_FUNC int lj_func_getuv_rooted_try(lua_State *L, cTValue *fnroot,
				      uint32_t uv, TValue *outroot);
LJ_FUNC int lj_func_storeuv_rooted_try(lua_State *L, cTValue *fnroot,
					uint32_t uv, cTValue *valueroot);
/* Nonwaiting access to a closed local cell named by its current frame slot.
** The explicit base must be the interpreter base or published native base. */
LJ_FUNC int lj_func_getcell_rooted_try(lua_State *L, TValue *base,
					       uint32_t slot, TValue *outroot);
LJ_FUNC int lj_func_storecell_rooted_try(lua_State *L, TValue *base,
						uint32_t slot,
						cTValue *valueroot);

/* Functions (closures). */
LJ_FUNC GCfunc *lj_func_newC(lua_State *L, MSize nelems, GCtab *env,
			      uint32_t *anchoridx);
/* Adopt a caller-published top anchor containing env, then replace that exact
** slot with the complete closure. OOM pops the adopted slot before raising. */
LJ_FUNC GCfunc *lj_func_newC_envrooted(lua_State *L, MSize nelems,
				       GCtab *env, uint32_t anchoridx);
LJ_FUNC GCfunc *lj_func_newL_empty(lua_State *L, GCproto *pt, GCtab *env,
				   uint32_t anchoridx);
LJ_FUNCA GCfunc *lj_func_newL_gc(lua_State *L, GCproto *pt, GCfuncL *parent);
LJ_FUNCA void lj_func_syncslot_forjit(lua_State *L, TValue *base,
				      int32_t slot, const TValue *tv);
LJ_FUNCA void lj_func_storeuv_pub(lua_State *L, TValue *tv,
				  const TValue *src);
LJ_FUNCA void lj_func_storeuvstr_pub(lua_State *L, TValue *tv, GCstr *str);
LJ_FUNCA void lj_func_storeuvnum_pub(lua_State *L, TValue *tv,
				     const lua_Number *np);
LJ_FUNCA void lj_func_storeuvpri_pub(lua_State *L, TValue *tv,
				     uint32_t pri);
LJ_FUNCA void lj_func_storeuv_forjit(lua_State *L, TValue *tv,
				     const TValue *src);
LJ_FUNCA GCupval *lj_func_promoteuv_forjit(lua_State *L, TValue *base,
					   int32_t slot, const TValue *tv);
LJ_FUNC GCupval *lj_func_fnewcell_forjit(TValue *base, int32_t slot,
                                         GCfunc *child);
LJ_FUNCA GCupval *lj_func_newuvcell_forjit(lua_State *L, TValue *base,
					   int32_t slot);
LJ_FUNCA GCfunc *lj_func_newL_gc_forjit(lua_State *L, TValue *base,
					GCproto *pt, GCfuncL *parent);
LJ_FUNCA GCfunc *lj_func_newL_gc1num_forjit(lua_State *L, TValue *base,
					    GCproto *pt, GCfuncL *parent,
					    int32_t slot, lua_Number n);
#if defined(LJ_GC2_TEST_HELPERS) || defined(LJ_FUNC_TEST_HELPERS)
LJ_FUNC GCupval *lj_func_test_openuv(lua_State *L, TValue *slot);
#endif
#ifdef LJ_FUNC_TEST_HELPERS
typedef void (*LJFuncCapturedHook)(lua_State *L, GCfuncL *parent, uint32_t uv);
LJ_FUNC void lj_func_test_set_captured_hook(LJFuncCapturedHook hook);
#if LJ_HASJIT
/* Read the actual eligibility predicate without allocation or publication. */
LJ_FUNC int lj_func_test_bump_alloc_ready(global_State *g, TGState *tg);
#endif
LJ_FUNC uint32_t lj_func_test_gc1num_bump_fast_calls(void);
LJ_FUNC void lj_func_test_reset_gc1num_bump_fast_calls(void);
LJ_FUNC uint32_t lj_func_test_gc1num_bump_fallback_calls(void);
LJ_FUNC void lj_func_test_reset_gc1num_bump_fallback_calls(void);
LJ_FUNC uint32_t lj_func_test_gc1num_bump_interp_calls(void);
LJ_FUNC void lj_func_test_reset_gc1num_bump_interp_calls(void);
LJ_FUNC uint32_t lj_func_test_gc1uv_chain_calls(void);
LJ_FUNC void lj_func_test_reset_gc1uv_chain_calls(void);
LJ_FUNC uint32_t lj_func_test_uv_afterfn_calls(void);
LJ_FUNC void lj_func_test_reset_uv_afterfn_calls(void);
LJ_FUNC uint32_t lj_func_test_gc0_bump_interp_calls(void);
LJ_FUNC void lj_func_test_reset_gc0_bump_interp_calls(void);
LJ_FUNC uint32_t lj_func_test_gc0_bump_trace_calls(void);
LJ_FUNC void lj_func_test_reset_gc0_bump_trace_calls(void);
LJ_FUNC uint32_t lj_func_test_uvcell_bump_calls(void);
LJ_FUNC void lj_func_test_reset_uvcell_bump_calls(void);
LJ_FUNC void lj_func_test_fail_empty_uv_after(uint32_t nth);
LJ_FUNC uint32_t lj_func_test_empty_uv_fail_remaining(void);
LJ_FUNC void lj_func_test_fail_finduv_after(uint32_t nth);
LJ_FUNC uint32_t lj_func_test_finduv_fail_remaining(void);
LJ_FUNC void lj_func_test_collect_after_finduv(uint32_t nth);
#endif
LJ_FUNC void LJ_FASTCALL lj_func_free(global_State *g, GCfunc *c);

#endif
