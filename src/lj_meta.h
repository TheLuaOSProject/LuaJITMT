/*
** Metamethod handling.
** Copyright (C) 2005-2026 Mike Pall. See Copyright Notice in luajit.h
*/

#ifndef _LJ_META_H
#define _LJ_META_H

#include "lj_obj.h"

/* Metamethod handling */
LJ_FUNC void lj_meta_init(lua_State *L);
LJ_FUNC cTValue *lj_meta_cache(GCtab *mt, MMS mm, GCstr *name);
LJ_FUNC cTValue *lj_meta_cachetv(GCtab *mt, MMS mm, GCstr *name,
				 TValue *out);
LJ_FUNC cTValue *lj_meta_cachetv_l(lua_State *L, GCtab *mt, MMS mm,
				   GCstr *name, TValue *out);
LJ_FUNC cTValue *lj_meta_lookup(lua_State *L, cTValue *o, MMS mm);
LJ_FUNC cTValue *lj_meta_lookuptv(lua_State *L, TValue *out,
				  cTValue *o, MMS mm);
#if defined(LJ_GC2_TEST_HELPERS)
LJ_FUNC void lj_meta_test_mt_capture_pause(GCobj *target);
LJ_FUNC void lj_meta_test_mt_capture_reset(void);
LJ_FUNC void lj_meta_test_mt_capture_abort(void);
LJ_FUNC uint32_t lj_meta_test_mt_capture_calls(void);
LJ_FUNC uint32_t lj_meta_test_mt_capture_matches(void);
LJ_FUNC uint32_t lj_meta_test_mt_capture_pauses(void);
LJ_FUNC uint32_t lj_meta_test_mt_capture_paused(void);
LJ_FUNC void lj_meta_test_mt_capture_release(void);
LJ_FUNC void lj_meta_test_mt_lease_pause(GCobj *target);
LJ_FUNC uint32_t lj_meta_test_mt_lease_paused(void);
LJ_FUNC void lj_meta_test_mt_lease_release(void);
#endif
#if LJ_HASFFI
LJ_FUNC int lj_meta_tailcall(lua_State *L, cTValue *tv);
#endif

#define lj_meta_fastg(g, mt, mm) \
  ((mt) == NULL ? NULL : (lj_tab_nomm_acq(mt) & (1u<<(mm))) ? NULL : \
   lj_meta_cache(mt, mm, mmname_str(g, mm)))
#define lj_meta_fast(L, mt, mm)	lj_meta_fastg(G(L), mt, mm)
#define lj_meta_fasttv(g, mt, mm, out) \
  ((mt) == NULL ? NULL : (lj_tab_nomm_acq(mt) & (1u<<(mm))) ? NULL : \
   lj_meta_cachetv(mt, mm, mmname_str(g, mm), (out)))

/* C helpers for some instructions, called from assembler VM. */
LJ_FUNCA cTValue *lj_meta_tget(lua_State *L, cTValue *o, cTValue *k);
LJ_FUNCA cTValue *lj_meta_tgettv_rooted(lua_State *L, cTValue *o,
					cTValue *k, TValue *out);
LJ_FUNCA cTValue *lj_meta_tgetenv_rooted(lua_State *L, cTValue *fnroot,
					 cTValue *k, TValue *out);
LJ_FUNC TValue *lj_meta_getmt_raw_rooted(lua_State *L, cTValue *objroot,
                                         TValue *outroot);
LJ_FUNCA TValue *lj_meta_getmt_protected_rooted(lua_State *L,
					 cTValue *objroot,
					 TValue *outroot);
LJ_FUNCA TValue *lj_meta_tset(lua_State *L, cTValue *o, cTValue *k);
LJ_FUNCA TValue *lj_meta_tsettv_pair(lua_State *L, cTValue *o, cTValue *k,
				     cTValue *v);
LJ_FUNCA TValue *lj_meta_tsetenvtv_pair(lua_State *L, cTValue *fnroot,
					cTValue *k, cTValue *v);
LJ_FUNC TValue *lj_meta_tset_owner(lua_State *L, cTValue *o, cTValue *k,
				   GCtab **owner);
LJ_FUNCA TValue *lj_meta_arith(lua_State *L, TValue *ra, cTValue *rb,
			       cTValue *rc, BCReg op);
LJ_FUNCA TValue *lj_meta_cat(lua_State *L, TValue *top, int left);
LJ_FUNCA TValue * LJ_FASTCALL lj_meta_len(lua_State *L, cTValue *o);
LJ_FUNCA TValue *lj_meta_equal_rooted(lua_State *L, cTValue *o1,
				       cTValue *o2, int ne);
LJ_FUNCA TValue *lj_meta_equal(lua_State *L, GCobj *o1, GCobj *o2, int ne);
LJ_FUNCA TValue * LJ_FASTCALL lj_meta_equal_cd(lua_State *L, BCIns ins);
LJ_FUNCA TValue *lj_meta_comp_rooted(lua_State *L, cTValue *o1,
				      cTValue *o2, int op);
LJ_FUNCA TValue *lj_meta_comp(lua_State *L, cTValue *o1, cTValue *o2, int op);
LJ_FUNCA void lj_meta_istype(lua_State *L, BCReg ra, BCReg tp);
LJ_FUNCA void lj_meta_call(lua_State *L, TValue *func, TValue *top);
LJ_FUNCA void LJ_FASTCALL lj_meta_for(lua_State *L, TValue *o);

#endif
