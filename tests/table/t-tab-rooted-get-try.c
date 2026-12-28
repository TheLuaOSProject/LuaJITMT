/*
** Focused bounded tri-state authoritative-root table-get tests.
*/

#include <assert.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"

#include "lj_gc.h"
#include "lj_gc2.h"
#include "lj_obj.h"
#include "lj_state.h"
#include "lj_tab.h"
#include "lj_tg.h"

#include "../lib/tab_forward_helpers.h"

#ifndef LJ_TAB_TEST_HELPERS
#error "t-tab-rooted-get-try requires LJ_TAB_TEST_HELPERS"
#endif
#ifndef LJ_GC2_TEST_HELPERS
#error "t-tab-rooted-get-try requires LJ_GC2_TEST_HELPERS"
#endif

static uint32_t close_finalizer_hits;

typedef struct CleanState {
  uint32_t readers;
  uint32_t anchors;
} CleanState;

typedef struct WaitState {
  uint32_t no_l;
  uint32_t l;
  uint32_t store_l;
} WaitState;

static uint32_t smr_readers(lua_State *L)
{
  return gc2_smr_readers_acq(G(L));
}

static CleanState clean_state(lua_State *L)
{
  CleanState state;
  state.readers = smr_readers(L);
  state.anchors = lj_tg_root_anchor_top_acq(L2TG(L));
  assert(lj_gc2_rootdesc_snapshot(&L2TG(L)->root_desc, NULL) ==
	 LJ_GC2_ROOTDESC_SNAPSHOT_IDLE);
  return state;
}

static void assert_clean(lua_State *L, CleanState state)
{
  assert(smr_readers(L) == state.readers);
  assert(lj_tg_root_anchor_top_acq(L2TG(L)) == state.anchors);
  assert(lj_gc2_rootdesc_snapshot(&L2TG(L)->root_desc, NULL) ==
	 LJ_GC2_ROOTDESC_SNAPSHOT_IDLE);
}

static WaitState wait_state(void)
{
  WaitState state;
  state.no_l = lj_tab_test_wait_no_l_calls();
  state.l = lj_tab_test_wait_l_calls();
  state.store_l = lj_tab_test_store_wait_l_calls();
  return state;
}

static void assert_wait_state(WaitState state)
{
  assert(lj_tab_test_wait_no_l_calls() == state.no_l);
  assert(lj_tab_test_wait_l_calls() == state.l);
  assert(lj_tab_test_store_wait_l_calls() == state.store_l);
}

static int bounded_gettv(lua_State *L, cTValue *tabroot,
			 cTValue *keyroot, TValue *outroot)
{
  WaitState state = wait_state();
  int status = lj_tab_gettv_rooted_try(L, tabroot, keyroot, outroot);
  assert_wait_state(state);
  return status;
}

static int bounded_getint(lua_State *L, cTValue *tabroot, int32_t key,
			  TValue *outroot)
{
  WaitState state = wait_state();
  int status = lj_tab_getinttv_rooted_try(L, tabroot, key, outroot);
  assert_wait_state(state);
  return status;
}

static int bounded_hit(lua_State *L, cTValue *tabroot,
		       cTValue *keyroot, TValue *outroot)
{
  WaitState state = wait_state();
  uint64_t tabword = tv_rawload_acq(tabroot);
  uint64_t keyword = tv_rawload_acq(keyroot);
  uint64_t outword = tv_rawload_acq(outroot);
  int hit = lj_tab_gettv_rooted_hit_try(L, tabroot, keyroot, outroot);
  assert_wait_state(state);
  if (!hit) {
    assert(tv_rawload_acq(tabroot) == tabword);
    assert(tv_rawload_acq(keyroot) == keyword);
    assert(tv_rawload_acq(outroot) == outword);
  }
  return hit;
}

static int result_function(lua_State *L)
{
  lua_pushinteger(L, 12345);
  return 1;
}

static void populate(lua_State *L)
{
  lua_createtable(L, 16, 8);
  lua_pushinteger(L, 33);
  lua_rawseti(L, -2, 3);
  lua_pushliteral(L, "handler");
  lua_pushcfunction(L, result_function);
  lua_rawset(L, -3);
}

static void exercise_found_and_absent(lua_State *L)
{
  int top = lua_gettop(L);
  GCtab *t;
  TValue *nilslot;
  CleanState clean = clean_state(L);
  GCSize total0;

  populate(L);
  t = tabV(L->top - 1);
  total0 = lj_gc_total_load(G(L));

  lua_pushnil(L);
  assert(bounded_getint(L, L->top - 2, 3, L->top - 1) ==
	 LJ_TAB_ROOTED_GET_FOUND);
  assert(tvisnumber(L->top - 1) && lua_tointeger(L, -1) == 33);
  assert(lj_gc_total_load(G(L)) == total0);
  lua_pop(L, 1);

  /* An in-range array cell exists structurally, but nil is semantic absence. */
  lua_pushinteger(L, 999);
  assert(bounded_getint(L, L->top - 2, 7, L->top - 1) ==
	 LJ_TAB_ROOTED_GET_ABSENT);
  assert(tvisnil(L->top - 1));
  lua_pop(L, 1);

  /* The same classification applies to an existing hash node with nil value. */
  nilslot = lj_tab_setint(L, t, -700001);
  assert(lj_tv_isnil_acq(nilslot));
  lua_pushinteger(L, -700001);
  lua_pushinteger(L, 999);
  assert(bounded_gettv(L, L->top - 3, L->top - 2, L->top - 1) ==
	 LJ_TAB_ROOTED_GET_ABSENT);
  assert(tvisnil(L->top - 1));
  lua_pop(L, 2);

  lua_pushliteral(L, "handler");
  lua_pushnil(L);
  assert(bounded_gettv(L, L->top - 3, L->top - 2, L->top - 1) ==
	 LJ_TAB_ROOTED_GET_FOUND);
  assert(tvisfunc(L->top - 1) && iscfunc(funcV(L->top - 1)) &&
	 funcV(L->top - 1)->c.f == result_function);
  /* Remove the only table edge before collection.  The returned stack cell is
  ** now the sole semantic function root after every lease/source-vector scope
  ** has closed. */
  lua_pushnil(L);
  lua_setfield(L, top + 1, "handler");
  lua_getfield(L, top + 1, "handler");
  assert(lua_isnil(L, -1));
  lua_pop(L, 1);
  (void)lua_gc(L, LUA_GCCOLLECT, 0);
  lua_call(L, 0, 1);
  assert(lua_tointeger(L, -1) == 12345);
  lua_pop(L, 2);  /* Result and key. */

  lua_pushliteral(L, "missing");
  lua_pushboolean(L, 1);
  assert(bounded_gettv(L, L->top - 3, L->top - 2, L->top - 1) ==
	 LJ_TAB_ROOTED_GET_ABSENT);
  assert(tvisnil(L->top - 1));
  lua_pop(L, 2);

  /* Ordinary nil and NaN keys are misses, not permanent structural retries. */
  lua_pushnil(L);
  lua_pushinteger(L, 1);
  assert(bounded_gettv(L, L->top - 3, L->top - 2, L->top - 1) ==
	 LJ_TAB_ROOTED_GET_ABSENT);
  assert(tvisnil(L->top - 1));
  lua_pop(L, 2);
  lua_pushnumber(L, (lua_Number)NAN);
  lua_pushinteger(L, 1);
  assert(bounded_gettv(L, L->top - 3, L->top - 2, L->top - 1) ==
	 LJ_TAB_ROOTED_GET_ABSENT);
  assert(tvisnil(L->top - 1));
  lua_pop(L, 2);

  /* A valid non-table intermediate is definitive absence. */
  lua_pushliteral(L, "not-a-table");
  lua_pushliteral(L, "handler");
  lua_pushinteger(L, 1);
  assert(bounded_gettv(L, L->top - 3, L->top - 2, L->top - 1) ==
	 LJ_TAB_ROOTED_GET_ABSENT);
  assert(tvisnil(L->top - 1));
  lua_pop(L, 3);

  assert_clean(L, clean);
  lua_settop(L, top);
}

static void exercise_aliasing(lua_State *L)
{
  int top = lua_gettop(L);
  TValue *alias;
  CleanState clean = clean_state(L);

  populate(L);

  /* Key and output are the same stack root.  Confirmation must precede the
  ** function publication which consumes the key. */
  lua_pushliteral(L, "handler");
  alias = L->top - 1;
  assert(bounded_gettv(L, L->top - 2, alias, alias) ==
	 LJ_TAB_ROOTED_GET_FOUND);
  assert(tvisfunc(alias) && funcV(alias)->c.f == result_function);
  lua_pop(L, 1);

  /* Table and output may alias in the fixed-integer form. */
  lua_pushvalue(L, -1);
  alias = L->top - 1;
  assert(bounded_getint(L, alias, 3, alias) ==
	 LJ_TAB_ROOTED_GET_FOUND);
  assert(tvisnumber(alias) && lua_tointeger(L, -1) == 33);
  lua_pop(L, 1);

  /* The maximal generic alias uses one table TValue as parent, key and result.
  ** Keep the original table below it as the independent semantic root. */
  lua_newtable(L);
  lua_pushvalue(L, -1);
  lua_pushliteral(L, "self-value");
  lua_rawset(L, -3);
  lua_pushvalue(L, -1);
  alias = L->top - 1;
  assert(bounded_gettv(L, alias, alias, alias) ==
	 LJ_TAB_ROOTED_GET_FOUND);
  assert(tvisstr(alias) && strcmp(strVdata(alias), "self-value") == 0);
  lua_pop(L, 2);

  assert_clean(L, clean);
  lua_settop(L, top);
}

static void exercise_admission_retries(lua_State *L)
{
  int top = lua_gettop(L);
  global_State *g = G(L);
  GCtab *t;
  GCstr *key;
  GCfunc *fn;
  CleanState clean = clean_state(L);
  uint32_t expect;

  populate(L);
  t = tabV(L->top - 1);

  lua_pushinteger(L, 88);
  expect = LJ_GC2_SMR_OPEN;
  assert(gc2_smr_reclaiming_cas(g, &expect, LJ_GC2_SMR_META_EXCLUSIVE));
  assert(bounded_getint(L, L->top - 2, 3, L->top - 1) ==
	 LJ_TAB_ROOTED_GET_FOUND);
  assert(lua_tointeger(L, -1) == 33);
  gc2_smr_reclaiming_rel(g, LJ_GC2_SMR_OPEN);
  lua_pop(L, 1);
  assert_clean(L, clean);

  lj_gc2_test_stack_admission_retry_once(obj2gco(t));
  lua_pushinteger(L, 88);
  assert(bounded_getint(L, L->top - 2, 3, L->top - 1) ==
	 LJ_TAB_ROOTED_GET_RETRY);
  assert(tvisnil(L->top - 1));
  assert(lj_gc2_test_stack_admission_retry_hits() == 1u);
  lua_pop(L, 1);

  lua_pushliteral(L, "handler");
  key = strV(L->top - 1);
  lj_gc2_test_stack_admission_retry_once(obj2gco(key));
  lua_pushinteger(L, 88);
  assert(bounded_gettv(L, L->top - 3, L->top - 2, L->top - 1) ==
	 LJ_TAB_ROOTED_GET_RETRY);
  assert(tvisnil(L->top - 1));
  assert(lj_gc2_test_stack_admission_retry_hits() == 1u);
  lua_pop(L, 2);

  lua_pushliteral(L, "handler");
  lua_getfield(L, -2, "handler");
  fn = funcV(L->top - 1);
  lua_pop(L, 1);
  lj_gc2_test_stack_admission_retry_once(obj2gco(fn));
  lua_pushinteger(L, 88);
  assert(bounded_gettv(L, L->top - 3, L->top - 2, L->top - 1) ==
	 LJ_TAB_ROOTED_GET_RETRY);
  assert(tvisnil(L->top - 1));
  assert(lj_gc2_test_stack_admission_retry_hits() == 1u);
  lua_pop(L, 2);

  assert_clean(L, clean);
  lua_settop(L, top);
}

static void exercise_structural_retries(lua_State *L)
{
  int top = lua_gettop(L);
  GCtab *t;
  TValue saved, cursor, *slot;
  TValue *oldarray, *newarray;
  MSize oldasize;
  CleanState clean = clean_state(L);

  populate(L);
  t = tabV(L->top - 1);
  slot = &lj_tab_array_acq(t)[3];
  lj_tv_load_acq(&saved, slot);
  tabfwd_store_forward(slot);
  lua_pushinteger(L, 88);
  assert(bounded_getint(L, L->top - 2, 3, L->top - 1) ==
	 LJ_TAB_ROOTED_GET_ABSENT);
  assert(tvisnil(L->top - 1));
  tv_rawstore_rel(slot, tv_rawload(&saved));
  lua_pop(L, 1);

  oldarray = lj_tab_array_acq(t);
  oldasize = lj_tab_asize_acq(t);
  assert(oldarray && !lj_tab_array_is_colocated(t, oldarray));
  lj_tab_resize(L, t, (uint32_t)oldasize + 32u,
		lj_tab_node_hmask_acq(lj_tab_node_acq(t)) ?
		  lj_fls(lj_tab_node_hmask_acq(lj_tab_node_acq(t))) + 1u : 0u);
  newarray = lj_tab_array_acq(t);
  assert(newarray != oldarray && lj_tab_array_is_retiring(t, oldarray));
  lj_tab_array_rel(t, oldarray);
  lua_pushinteger(L, 88);
  assert(bounded_getint(L, L->top - 2, 3, L->top - 1) ==
	 LJ_TAB_ROOTED_GET_RETRY);
  assert(tvisnil(L->top - 1));
  lj_tab_array_rel(t, newarray);
  lua_pop(L, 1);

  cursor.u32.lo = 1;
  cursor.u32.hi = LJ_KEYINDEX;
  tv_rawstore_rel(L->top, tv_rawload(&cursor));
  L->top++;
  lua_pushinteger(L, 88);
  assert(bounded_gettv(L, L->top - 3, L->top - 2, L->top - 1) ==
	 LJ_TAB_ROOTED_GET_RETRY);
  assert(tvisnil(L->top - 1));
  lua_pop(L, 2);

  assert_clean(L, clean);
  lua_settop(L, top);
}

static void exercise_owner_contract(lua_State *L, lua_State *wrong)
{
  int top = lua_gettop(L);
  TValue untouched;
  global_State *g = G(L);
  TGState *tg = g->main_tg;
  TGState *oldhint = L->tg_hint;
  CleanState clean = clean_state(L);
  uint64_t untouched_raw;

  populate(L);
  setintV(&untouched, 991);
  untouched_raw = tv_rawload(&untouched);
  assert(bounded_getint(wrong, L->top - 1, 3, &untouched) ==
	 LJ_TAB_ROOTED_GET_RETRY);
  assert(tv_rawload(&untouched) == untouched_raw);

  lua_pushnil(L);
  assert(lj_tg_load_cur_L(tg) == L);
  mt_shutdown_rel(g, 1);
  lj_tg_clearcur_L(g);
  L->tg_hint = NULL;
  assert(bounded_getint(L, L->top - 2, 3, L->top - 1) ==
	 LJ_TAB_ROOTED_GET_FOUND);
  assert(tvisnumber(L->top - 1) && lua_tointeger(L, -1) == 33);
  L->tg_hint = oldhint;
  mt_shutdown_rel(g, 0);
  lj_tg_setcur_L(g, L);
  lua_pop(L, 1);

  assert_clean(L, clean);
  lua_settop(L, top);
}

static void exercise_hit_only(lua_State *L, lua_State *wrong)
{
  int top = lua_gettop(L), i;
  GCtab *t;
  GCobj *denied[3];
  uint32_t expect;
  TValue *tabroot, *keyroot, *outroot, *oldarray, *newarray;
  MSize oldasize;
  CleanState clean = clean_state(L);
  GCSize total0;

  populate(L);
  t = tabV(L->top - 1);
  lua_pushliteral(L, "handler");
  lua_getfield(L, -2, "handler");
  denied[0] = obj2gco(t);
  denied[1] = gcV(L->top - 2);
  denied[2] = gcV(L->top - 1);
  lua_pop(L, 1);
  lua_pushinteger(L, 88);
  tabroot = L->top - 3;
  keyroot = L->top - 2;
  outroot = L->top - 1;
  total0 = lj_gc_total_load(G(L));

  assert(!bounded_hit(wrong, tabroot, keyroot, outroot));
  expect = LJ_GC2_SMR_OPEN;
  assert(gc2_smr_reclaiming_cas(G(L), &expect, LJ_GC2_SMR_META_EXCLUSIVE));
  assert(bounded_hit(L, tabroot, keyroot, outroot));
  assert(tvisfunc(outroot) && funcV(outroot)->c.f == result_function);
  gc2_smr_reclaiming_rel(G(L), LJ_GC2_SMR_OPEN);
  setintV(outroot, 88);
  for (i = 0; i < 3; i++) {
    lj_gc2_test_stack_admission_retry_once(denied[i]);
    assert(!bounded_hit(L, tabroot, keyroot, outroot));
    assert(lj_gc2_test_stack_admission_retry_hits() == 1u);
  }
  assert(bounded_hit(L, tabroot, keyroot, outroot));
  assert(tvisfunc(outroot) && funcV(outroot)->c.f == result_function);
  assert(lj_gc_total_load(G(L)) == total0);
  assert_clean(L, clean);

  /* The newly published output is the only function root after removing its
  ** source edge. It must survive collection after every read lease closes. */
  lua_pushnil(L);
  lua_setfield(L, top + 1, "handler");
  (void)lua_gc(L, LUA_GCCOLLECT, 0);
  lua_call(L, 0, 1);
  assert(lua_tointeger(L, -1) == 12345);
  lua_pop(L, 2);

  lua_pushvalue(L, -1);
  lua_pushliteral(L, "missing");
  assert(!bounded_hit(L, L->top - 2, L->top - 1, L->top - 2));
  assert(!bounded_hit(L, L->top - 2, L->top - 1, L->top - 1));
  lua_pop(L, 2);
  lua_pushnil(L);
  lua_pushinteger(L, 88);
  assert(!bounded_hit(L, L->top - 3, L->top - 2, L->top - 1));
  lua_pop(L, 2);

  lua_pushinteger(L, 3);
  assert(bounded_hit(L, L->top - 2, L->top - 1, L->top - 1));
  assert(lua_tointeger(L, -1) == 33);
  lua_pop(L, 1);
  lua_pushvalue(L, -1);
  lua_pushinteger(L, 3);
  assert(bounded_hit(L, L->top - 2, L->top - 1, L->top - 2));
  assert(lua_tointeger(L, -2) == 33);
  lua_pop(L, 2);

  oldarray = lj_tab_array_acq(t);
  oldasize = lj_tab_asize_acq(t);
  lj_tab_resize(L, t, oldasize + 32u,
	       lj_fls(lj_tab_node_hmask_acq(lj_tab_node_acq(t))) + 1u);
  newarray = lj_tab_array_acq(t);
  assert(newarray != oldarray && lj_tab_array_is_retiring(t, oldarray));
  lj_tab_array_rel(t, oldarray);
  lua_pushinteger(L, 3);
  lua_pushinteger(L, 88);
  assert(!bounded_hit(L, L->top - 3, L->top - 2, L->top - 1));
  lj_tab_array_rel(t, newarray);
  lua_pop(L, 2);

  /* Ordinary large vectors and GC-valued hits reach this path after scalar
  ** refusal. Keep construction outside the nonallocating read interval. */
  lua_createtable(L, 8192, 0);
  lua_pushliteral(L, "large-result");
  lua_rawseti(L, -2, 1001);
  t = tabV(L->top - 1);
  assert(lj_tab_array_bytes(lj_tab_array_hdr_acap_acq(lj_tab_array_acq(t))) >
	 LJ_HUGE_THRESHOLD);
  lua_pushinteger(L, 1001);
  lua_pushinteger(L, 88);
  total0 = lj_gc_total_load(G(L));
  assert(bounded_hit(L, L->top - 3, L->top - 2, L->top - 1));
  assert(strcmp(lua_tostring(L, -1), "large-result") == 0);
  assert(lj_gc_total_load(G(L)) == total0);
  assert_clean(L, clean);
  lua_settop(L, top);

  assert(luaL_dostring(L,
    "local calls = 0\n"
    "local leaf = setmetatable({}, {__index=function(t,k)\n"
    "  assert(type(t)=='table' and k=='missing'); calls=calls+1; return false end})\n"
    "local t = setmetatable({value=0}, {__index=leaf})\n"
    "assert(t.value==0 and calls==0)\n"
    "assert(t.missing==false and calls==1)\n"
    "assert(({value=0})[nil]==nil)\n") == 0);
  assert_clean(L, clean);
  lua_settop(L, top);
}

static int close_finalizer_get(lua_State *L)
{
  int top = lua_gettop(L);
  global_State *g = G(L);
  CleanState clean = clean_state(L);

  assert(mt_shutdown_acq(g) != 0);
  assert(L == mainthread_acq(g) && L2TG(L) == g->main_tg);
  lua_createtable(L, 4, 0);
  lua_pushinteger(L, 77);
  lua_rawseti(L, -2, 1);
  lua_pushnil(L);
  assert(bounded_getint(L, L->top - 2, 1, L->top - 1) ==
	 LJ_TAB_ROOTED_GET_FOUND);
  assert(tvisnumber(L->top - 1) && lua_tointeger(L, -1) == 77);
  assert_clean(L, clean);
  close_finalizer_hits++;
  lua_settop(L, top);
  return 0;
}

static void *reclaim_while_reading(void *arg)
{
  global_State *g = (global_State *)arg;
  (void)lj_gc2_reclaim_retired(g, lj_gc2_retire_epoch(g) + 1);
  return NULL;
}

static void exercise_parked_public_reads(lua_State *L)
{
  global_State *g = G(L);
  pthread_t worker;
  int top = lua_gettop(L);
  assert(luaL_loadstring(L,
    "local address = ...\n"
    "local ffi = require('ffi')\n"
    "local t = setmetatable({}, {__mode='kv'})\n"
    "local fn = function() return 42 end\n"
    "local keys = {false, true, 1.5, -407, address, {}, fn, newproxy(),\n"
    "              coroutine.create(fn), ffi.new('int[1]')}\n"
    "local vals = {fn, {}, 19, 's', address, newproxy(), false, keys,\n"
    "              coroutine.create(fn), ffi.new('char[20000]')}\n"
    "for i=1,4096 do t[i]=fn; t['h'..i]=i end\n"
    "for i=1,#keys do t[keys[i]]=vals[i] end\n"
    "local inline = {fn, keys}\n"
    "local raw, eq = rawget, rawequal\n"
    "return t, function()\n"
    "  for i=1,#keys do\n"
    "    if not eq(t[keys[i]],vals[i]) or not eq(raw(t,keys[i]),vals[i]) then\n"
    "      return false\n"
    "    end\n"
    "  end\n"
    "  local count = 0\n"
    "  for k,v in pairs(t) do\n"
    "    if not eq(raw(t,k),v) then return false end\n"
    "    count = count + 1\n"
    "  end\n"
    "  return count == 8202 and inline[1]() == 42 and raw(t,4096) == fn and t[4096.5] == nil\n"
    "    and raw(t,0/0) == nil and raw(t,nil) == nil\n"
    "end") == 0);
  lua_pushlightuserdata(L, &worker);
  assert(lua_pcall(L, 1, 2, 0) == 0);
  lua_gc(L, LUA_GCCOLLECT, 0);
  lua_gc(L, LUA_GCSTOP, 0);
  lj_gc2_test_idle_reclaim_pause_after_jit_quiescence();
  assert(pthread_create(&worker, NULL, reclaim_while_reading, g) == 0);
  while (!lj_gc2_test_idle_reclaim_paused())
    sched_yield();
  assert(gc2_smr_reclaiming_acq(g) == LJ_GC2_SMR_META_EXCLUSIVE);
  {
    unsigned count = 0;
    lua_pushnil(L);
    while (lua_next(L, top + 1)) {
      assert(!lua_isnil(L, -2) && !lua_isnil(L, -1));
      lua_pop(L, 1);
      count++;
    }
    assert(count == 8202);
  }
  assert(lua_objlen(L, -2) == 4096);
  lua_rawgeti(L, -2, 4096);
  assert(lua_isfunction(L, -1));
  lua_pop(L, 1);
  assert(lua_pcall(L, 0, 1, 0) == 0 && lua_toboolean(L, -1));
  assert(lj_gc2_test_idle_reclaim_paused());
  lj_gc2_test_idle_reclaim_release();
  assert(pthread_join(worker, NULL) == 0);
  lua_settop(L, top);
  lua_gc(L, LUA_GCRESTART, 0);
}

static void install_close_finalizer(lua_State *L)
{
  int status;
  lua_pushcfunction(L, close_finalizer_get);
  lua_setglobal(L, "rooted_get_close_finalizer");
  status = luaL_dostring(L,
    "local p = newproxy(true)\n"
    "getmetatable(p).__gc = function() rooted_get_close_finalizer() end\n"
    "_G.rooted_get_close_proxy = p\n");
  if (status != 0) {
    const char *msg = lua_tostring(L, -1);
    fprintf(stderr, "%s\n", msg ? msg : "close finalizer setup failed");
  }
  assert(status == 0);
}

int main(void)
{
  lua_State *L = luaL_newstate();
  lua_State *wrong;
  assert(L != NULL);
  luaL_openlibs(L);
  wrong = lua_newthread(L);  /* Rooted, but not claimed by this actor. */
  assert(wrong != NULL);

  exercise_found_and_absent(L);
  exercise_aliasing(L);
  exercise_admission_retries(L);
  exercise_structural_retries(L);
  exercise_owner_contract(L, wrong);
  exercise_hit_only(L, wrong);
  exercise_parked_public_reads(L);

  install_close_finalizer(L);
  lua_close(L);
  assert(close_finalizer_hits == 1u);
  puts("t-tab-rooted-get-try OK");
  return 0;
}
