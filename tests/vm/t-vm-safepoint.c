/*
** Focused test for generated VM safepoint polling.
*/

#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#include "luajit.h"

#include "../lib/test_sleep.h"

#include "lj_obj.h"
#include "lj_atomic.h"
#include "lj_bc.h"
#include "lj_gc2.h"
#include "lj_profile.h"
#include "lj_tg.h"
#if LJ_HASJIT
#include "lj_dispatch.h"
#include "lj_jit.h"
#endif

static void publish_manual(global_State *g, TGState *tg, uint32_t actions)
{
  uint64_t epoch = la_load64_rlx(&g->gc2.hs_epoch) + 1u;
  la_store32_rel(&g->gc2.hs_actions, actions);
  la_store32_rel(&g->gc2.hs_pending, 1);  /* 05 section 5.4.2. */
  la_store64_rel(&g->gc2.hs_epoch, epoch);  /* 05 section 5.4.2. */
  la_store32_rel(&tg->reqmask, actions);  /* 05 section 5.4.2. */
  la_store32_rel(&tg->poll, 1);  /* 05 section 5.4.2 signal word. */
}

typedef struct VMPollPublisher {
  global_State *g;
  TGState *tg;
  uint32_t start;
} VMPollPublisher;

static void *stopreq_poll_publisher(void *arg)
{
  VMPollPublisher *p = (VMPollPublisher *)arg;
  while (la_load32_acq(&p->start) == 0)
    la_cpu_pause();
  /* Let the owner enter the deliberately non-terminating numeric loop. */
  sleep_ns(1000000);
  publish_manual(p->g, p->tg, LJ_GC2_HS_STOPREQ);
  return NULL;
}

static int proto_has_op(const GCproto *pt, BCOp wanted)
{
  BCPos pc;
  for (pc = 0; pc < pt->sizebc; pc++) {
    if (bc_op(proto_bc(pt)[pc]) == wanted)
      return 1;
  }
  return 0;
}

static void assert_top_lua_header(lua_State *L, BCOp wanted)
{
  GCfunc *fn;
  GCproto *pt;
  assert(tvisfunc(L->top - 1));
  fn = funcV(L->top - 1);
  assert(isluafunc(fn));
  pt = funcproto(fn);
  assert(pt->sizebc != 0);
  assert(bc_op(proto_bc(pt)[0]) == wanted);
}

static void load_loop(lua_State *L)
{
  int status = luaL_loadstring(L,
    "local i = 0\n"
    "while i < 64 do\n"
    "  i = i + 1\n"
    "end\n"
    "return i\n");
  if (status != LUA_OK) {
    fprintf(stderr, "load_loop failed: %s\n", lua_tostring(L, -1));
    assert(status == LUA_OK);
  }
}

static void load_return(lua_State *L)
{
  int status = luaL_loadstring(L, "return 7\n");
  if (status != LUA_OK) {
    fprintf(stderr, "load_return failed: %s\n", lua_tostring(L, -1));
    assert(status == LUA_OK);
  }
}

static void load_return_after_publish(lua_State *L)
{
  int status = luaL_loadstring(L,
    "publish_poll()\n"
    "assert_pending()\n"
    "assert_pending()\n"
    "return 19\n");
  if (status != LUA_OK) {
    fprintf(stderr, "load_return_after_publish failed: %s\n",
	    lua_tostring(L, -1));
    assert(status == LUA_OK);
  }
}

static void load_fixed_entry(lua_State *L)
{
  int status = luaL_loadstring(L,
    "return function(a, b, c)\n"
    "  if b ~= nil or c ~= nil then return -1 end\n"
    "  return a + 31\n"
    "end\n");
  if (status == LUA_OK)
    status = lua_pcall(L, 0, 1, 0);
  if (status != LUA_OK) {
    fprintf(stderr, "load_fixed_entry failed: %s\n", lua_tostring(L, -1));
    assert(status == LUA_OK);
  }
  assert_top_lua_header(L, BC_FUNCF);
}

static void load_vararg_entry(lua_State *L)
{
  int status = luaL_loadstring(L,
    "return function(a, b, ...)\n"
    "  return a + b + select('#', ...)\n"
    "end\n");
  if (status == LUA_OK)
    status = lua_pcall(L, 0, 1, 0);
  if (status != LUA_OK) {
    fprintf(stderr, "load_vararg_entry failed: %s\n", lua_tostring(L, -1));
    assert(status == LUA_OK);
  }
  assert_top_lua_header(L, BC_FUNCV);
}

static void load_numeric_for_stopreq(lua_State *L)
{
  int status = luaL_loadstring(L,
    "return function()\n"
    "  local n = 0\n"
    "  for _ = 1, 1e100 do n = n + 1 end\n"
    "  return n\n"
    "end\n");
  GCproto *pt;
  if (status == LUA_OK)
    status = lua_pcall(L, 0, 1, 0);
  if (status != LUA_OK) {
    fprintf(stderr, "load_numeric_for_stopreq failed: %s\n",
	    lua_tostring(L, -1));
    assert(status == LUA_OK);
  }
  assert(tvisfunc(L->top - 1) && isluafunc(funcV(L->top - 1)));
  pt = funcproto(funcV(L->top - 1));
  assert(proto_has_op(pt, BC_FORL));
#if LJ_HASJIT
  /* Exercise the ordinary interpreter handlers in a JIT-capable build too. */
  assert(luaJIT_setmode(L, -1, LUAJIT_MODE_FUNC|LUAJIT_MODE_OFF));
#endif
}

static void load_iter_after_publish(lua_State *L)
{
  int status = luaL_loadstring(L,
    "local t = {1, 2, 3}\n"
    "publish_poll()\n"
    "assert_pending()\n"
    "local n = 0\n"
    "for _ in pairs(t) do\n"
    "  n = n + 1\n"
    "  if n == 2 then assert_acked_now() end\n"
    "end\n"
    "return n\n");
  if (status != LUA_OK) {
    fprintf(stderr, "load_iter_after_publish failed: %s\n",
	    lua_tostring(L, -1));
    assert(status == LUA_OK);
  }
}

static void load_error_after_publish(lua_State *L)
{
  int status = luaL_loadstring(L, "publish_error()\n");
  if (status != LUA_OK) {
    fprintf(stderr, "load_error_after_publish failed: %s\n",
	    lua_tostring(L, -1));
    assert(status == LUA_OK);
  }
}

#if LJ_HASJIT && !LJ_ARM64_JIT_ROOT_RECORDER_FAIL_CLOSED && \
    !LJ_ARM64_JIT_LOOP_NATIVE_ENTRY_FAIL_CLOSED
static void load_jloop_flush_after_publish(lua_State *L)
{
  int status = luaL_loadstring(L,
    "jit.flush()\n"
    "jit.opt.start('hotloop=1', 'hotexit=1')\n"
    "local function f(n)\n"
    "  local i, s = 0, 0\n"
    "  while i < n do i = i + 1; s = s + i end\n"
    "  return s\n"
    "end\n"
    "assert(f(100) == 5050)\n"
    "jit.opt.start('hotloop=1000000', 'hotexit=1000000')\n"
    "return function(n, flush)\n"
    "  if flush then publish_flushj(); assert_pending_flushj() end\n"
    "  return f(n)\n"
    "end\n");
  if (status != LUA_OK) {
    fprintf(stderr, "load_jloop_flush_after_publish failed: %s\n",
	    lua_tostring(L, -1));
    assert(status == LUA_OK);
  }
}

static void load_trace_stopreq_loop(lua_State *L)
{
  int status = luaL_loadstring(L,
    "-- Activate threading before recording so the root LOOP carries XPOLL.\n"
    "local threading = require('threading')\n"
    "assert(({ threading.spawn(function() return true end):join(5) })[1] == true)\n"
    "jit.flush()\n"
    "jit.opt.start('hotloop=1', 'hotexit=1')\n"
    "local function f(n)\n"
    "  local i = 0\n"
    "  while i < n do i = i + 1 end\n"
    "  return i\n"
    "end\n"
    "assert(f(128) == 128)\n"
    "jit.opt.start('hotloop=1000000', 'hotexit=1000000')\n"
    "return f\n");
  if (status != LUA_OK) {
    fprintf(stderr, "load_trace_stopreq_loop failed: %s\n",
	    lua_tostring(L, -1));
    assert(status == LUA_OK);
  }
}

static void load_scoped_flush_root(lua_State *L)
{
  int status = luaL_loadstring(L,
    "jit.flush()\n"
    "jit.opt.start('hotloop=1', 'hotexit=1')\n"
    "local function f(n)\n"
    "  local i, s = 0, 0\n"
    "  while i < n do i = i + 1; s = s + i end\n"
    "  return s\n"
    "end\n"
    "assert(f(80) == 3240)\n"
    "assert(f(80) == 3240)\n"
    "jit.opt.start('hotloop=1000000', 'hotexit=1000000')\n"
    "return f\n");
  if (status != LUA_OK) {
    fprintf(stderr, "load_scoped_flush_root failed: %s\n",
	    lua_tostring(L, -1));
    assert(status == LUA_OK);
  }
}

#if !LJ_ARM64_JIT_SIDE_RECORDER_FAIL_CLOSED
static void load_scoped_flush_side(lua_State *L)
{
  int status = luaL_loadstring(L,
    "jit.flush()\n"
    "jit.opt.start('hotloop=1', 'hotexit=1')\n"
    "local function f(n, flag)\n"
    "  local i, s = 0, 0\n"
    "  while i < n do\n"
    "    i = i + 1\n"
    "    if flag and i == 10 then s = s + 1000 else s = s + i end\n"
    "  end\n"
    "  return s\n"
    "end\n"
    "collectgarbage('collect')\n"
    "for _ = 1, 20 do assert(f(80, false) == 3240) end\n"
    "for _ = 1, 80 do assert(f(80, true) == 4230) end\n"
    "jit.opt.start('hotloop=1000000', 'hotexit=1000000')\n"
    "return f\n");
  if (status != LUA_OK) {
    fprintf(stderr, "load_scoped_flush_side failed: %s\n",
	    lua_tostring(L, -1));
    assert(status == LUA_OK);
  }
}
#endif

#if !LJ_ARM64_JIT_JFUNCF_NATIVE_ENTRY_FAIL_CLOSED
static void load_funcf_hotcall_after_publish(lua_State *L)
{
  int status = luaL_loadstring(L,
    "jit.opt.start('hotloop=1', 'hotexit=1000000', "
    "'callunroll=0', 'recunroll=0')\n"
    "local function f(n)\n"
    "  if n <= 0 then assert_acked_now(); return 0 end\n"
    "  return f(n - 1) + 1\n"
    "end\n"
    "publish_poll()\n"
    "assert_pending()\n"
    "return f(64)\n");
  if (status != LUA_OK) {
    fprintf(stderr, "load_funcf_hotcall_after_publish failed: %s\n",
	    lua_tostring(L, -1));
    assert(status == LUA_OK);
  }
}
#endif

#if !LJ_ARM64_JIT_JFUNCF_NATIVE_ENTRY_FAIL_CLOSED && \
    !LJ_ARM64_JIT_STITCH_RECORDER_FAIL_CLOSED && \
    !LJ_ARM64_JIT_STITCH_NATIVE_ENTRY_FAIL_CLOSED
static void load_recorder_call_unroll_flush(lua_State *L)
{
  int status = luaL_loadstring(L,
    "jit.off()\n"
    "local function f(n)\n"
    "  if n <= 0 then return 0 end\n"
    "  return f(n - 1) + 1\n"
    "end\n"
    "local warm_src = {'return function(f) '}\n"
    "for i = 1, 80 do warm_src[#warm_src+1] = 'f(0)\\n' end\n"
    "warm_src[#warm_src+1] = 'return true end'\n"
    "local warm = assert(loadstring(table.concat(warm_src)))()\n"
    "local drive_src = {'return function(f) '}\n"
    "for i = 1, 120 do\n"
    "  drive_src[#drive_src+1] = 'assert(f(3) == 3)\\n'\n"
    "end\n"
    "drive_src[#drive_src+1] = 'return true end'\n"
    "local drive = assert(loadstring(table.concat(drive_src)))()\n"
    "jit.on()\n"
    "jit.opt.start('hotloop=1', 'hotexit=1', 'callunroll=0', 'recunroll=32')\n"
    "assert(warm(f) == true)\n"
    "assert(drive(f) == true)\n"
    "jit.opt.start('hotloop=1000000', 'hotexit=1000000')\n"
    "return true\n");
  if (status != LUA_OK) {
    fprintf(stderr, "load_recorder_call_unroll_flush failed: %s\n",
	    lua_tostring(L, -1));
    assert(status == LUA_OK);
  }
}
#endif

#if !LJ_ARM64_JIT_SIDE_RECORDER_FAIL_CLOSED
static uint32_t count_traces_with_root(jit_State *J, TraceNo root)
{
  TraceNo i;
  uint32_t n = 0;
  for (i = 1; i < J->sizetrace; i++) {
    GCtrace *T = traceref(J, i);
    if (T && T->traceno == i && T->root == root)
      n++;
  }
  return n;
}

static TraceNo first_trace_with_root(jit_State *J, TraceNo root)
{
  TraceNo i;
  for (i = 1; i < J->sizetrace; i++) {
    GCtrace *T = traceref(J, i);
    if (T && T->traceno == i && T->root == root)
      return i;
  }
  return 0;
}
#endif

static uint32_t count_scope_flushing_traces(jit_State *J)
{
  TraceNo i;
  uint32_t n = 0;
  for (i = 1; i < J->sizetrace; i++) {
    GCtrace *T = traceref(J, i);
    if (T && T->traceno == i &&
	la_load64_acq(&T->retire_epoch) == ~(uint64_t)0)
      n++;
  }
  return n;
}
#endif

static void call_expect_args(lua_State *L, int nargs, int expected,
			     const char *name)
{
  int status = lua_pcall(L, nargs, 1, 0);
  if (status != LUA_OK) {
    fprintf(stderr, "%s failed: %s\n", name, lua_tostring(L, -1));
    assert(status == LUA_OK);
  }
  assert(lua_tointeger(L, -1) == expected);
  lua_pop(L, 1);
}

static void call_expect(lua_State *L, int expected, const char *name)
{
  call_expect_args(L, 0, expected, name);
}

static void call_expect_error(lua_State *L, const char *name)
{
  int status = lua_pcall(L, 0, 1, 0);
  if (status != LUA_ERRRUN) {
    fprintf(stderr, "%s unexpected status %d: %s\n", name, status,
	    lua_tostring(L, -1));
    assert(status == LUA_ERRRUN);
  }
  assert(lua_isstring(L, -1));
  assert(strstr(lua_tostring(L, -1), "published error") != NULL);
  lua_pop(L, 1);
}

static void assert_acked(global_State *g, TGState *tg, uint64_t epoch0)
{
  assert(g->gc2.hs_epoch == epoch0 + 1u);
  assert(g->gc2.hs_pending == 0);
  assert(tg->hs_epoch_ack == g->gc2.hs_epoch);
  assert(tg->poll == 0);
  assert(tg->reqmask == 0);
}

#if LJ_TARGET_X64 && LJ_TARGET_LINUX
static int stop_on_return(lua_State *L)
{
  lua_pushinteger(L, 31);
  lua_pushinteger(L, 47);
  publish_manual(G(L), L2TG(L), LJ_GC2_HS_STOPREQ);
  return 2;
}

static int call_without_handler(lua_State *L)
{
  int wanted = (int)lua_tointeger(L, 1);
  lua_pushcfunction(L, stop_on_return);
  lua_call(L, 0, wanted);
  assert(0 && "interrupted lua_call returned");
  return 0;
}

static int primary_error(lua_State *L)
{
  lua_pushliteral(L, "primary error");
  publish_manual(G(L), L2TG(L), LJ_GC2_HS_STOPREQ);
  return lua_error(L);
}

static int primary_yield(lua_State *L)
{
  lua_pushinteger(L, 53);
  publish_manual(G(L), L2TG(L), LJ_GC2_HS_STOPREQ);
  return lua_yield(L, 1);
}

static void expect_return_stop(lua_State *L, int nargs, int wanted)
{
  TGState *tg = L2TG(L);
  int top = lua_gettop(L) - nargs;
  assert(lua_pcall(L, nargs, wanted, 0) == LUA_ERRRUN);
  assert(lua_gettop(L) == top);
  assert(strstr(lua_tostring(L, -1), "thread interrupted: VM shutdown"));
  lua_pop(L, 1);
  assert(lj_tg_flags_test_acq(tg, TGF_STOPREQ));
  assert(!lj_tg_flags_test_acq(tg, TGF_STOPREQ_FRESH));
  assert(lj_tg_poll_acq(tg) == 0);
  lj_tg_flags_and_rlx(tg, (uint8_t)~TGF_STOPREQ);
}

static void check_return_interrupts(lua_State *L)
{
  static const int widths[] = { 0, 1, 5, LUA_MULTRET };
  lua_State *co;
  unsigned i;
  lua_pushliteral(L, "outer guard");
  for (i = 0; i < sizeof(widths)/sizeof(widths[0]); i++) {
    uint64_t epoch;
    int got = widths[i] == LUA_MULTRET ? 2 : widths[i];
    int j;
    lua_getglobal(L, "math");
    lua_getfield(L, -1, "modf");
    lua_remove(L, -2);
    lua_pushnumber(L, 17.25);
    epoch = gc2_hs_epoch_acq(G(L));
    publish_manual(G(L), L2TG(L), LJ_GC2_HS_DISABLE_BARRIER);
    assert(lua_pcall(L, 1, widths[i], 0) == LUA_OK);
    assert_acked(G(L), L2TG(L), epoch);
    assert(lua_gettop(L) == 1 + got);
    if (got > 0) assert(lua_tonumber(L, 2) == 17);
    if (got > 1) assert(lua_tonumber(L, 3) == 0.25);
    for (j = 2; j < got; j++) assert(lua_isnil(L, 2+j));
    lua_pop(L, got);

    lua_pushcfunction(L, stop_on_return);
    expect_return_stop(L, 0, widths[i]);
    lua_pushcfunction(L, call_without_handler);
    lua_pushinteger(L, widths[i]);
    expect_return_stop(L, 1, LUA_MULTRET);
  }

  /* math.abs returns in its function slot. Deliver an interrupt on this
  ** exact fast return after the preceding error and yield keep it armed. */
  lua_getglobal(L, "math");
  lua_getfield(L, -1, "abs");
  lua_remove(L, -2);
  lua_pushinteger(L, -109);
  lua_pushcfunction(L, primary_error);
  assert(lua_pcall(L, 0, 0, 0) == LUA_ERRRUN);
  assert(strcmp(lua_tostring(L, -1), "primary error") == 0);
  lua_pop(L, 1);
  assert(lj_tg_flags_test_acq(L2TG(L), TGF_STOPREQ_FRESH));
  expect_return_stop(L, 1, 1);

  /* The fast pcall error return has already overwritten both header slots
  ** with false and the primary error. The enclosing C call owns the stop. */
  lua_getglobal(L, "pcall");
  lua_pushcfunction(L, primary_error);
  expect_return_stop(L, 1, LUA_MULTRET);

  co = lua_newthread(L);
  lua_getglobal(L, "math");
  lua_getfield(L, -1, "abs");
  lua_remove(L, -2);
  lua_pushinteger(L, -113);
  lua_pushcfunction(co, primary_yield);
  assert(lua_resume(co, 0) == LUA_YIELD);
  assert(lua_gettop(co) == 1 && lua_tointeger(co, -1) == 53);
  assert(lj_tg_flags_test_acq(L2TG(L), TGF_STOPREQ_FRESH));
  expect_return_stop(L, 1, LUA_MULTRET);
  lua_settop(co, 0);
  assert(lua_resume(co, 0) == LUA_OK);
  lua_pop(L, 1);  /* Coroutine. */
  assert(lua_gettop(L) == 1 && strcmp(lua_tostring(L, 1), "outer guard") == 0);
  lua_pop(L, 1);
}
#endif

#if LJ_HASJIT && !LJ_ARM64_JIT_ROOT_RECORDER_FAIL_CLOSED && \
    !LJ_ARM64_JIT_LOOP_NATIVE_ENTRY_FAIL_CLOSED && \
    !LJ_ARM64_JIT_JFUNCF_NATIVE_ENTRY_FAIL_CLOSED
static void assert_acked_at_least(global_State *g, TGState *tg,
				  uint64_t epoch0)
{
  assert(g->gc2.hs_epoch >= epoch0 + 1u);
  assert(g->gc2.hs_pending == 0);
  assert(tg->hs_epoch_ack == g->gc2.hs_epoch);
  assert(tg->poll == 0);
  assert(tg->reqmask == 0);
}
#endif

static void assert_pending(global_State *g, TGState *tg, uint64_t epoch0,
			   uint32_t actions)
{
  assert(g->gc2.hs_epoch == epoch0 + 1u);
  assert(g->gc2.hs_pending == 1);
  assert(tg->hs_epoch_ack == epoch0);
  assert(tg->poll == 1);
  assert(tg->reqmask == actions);
}

static int publish_poll_c(lua_State *L)
{
  global_State *g = G(L);
  TGState *tg = G2TG(g);
  assert(tg != NULL);
  publish_manual(g, tg, LJ_GC2_HS_ENABLE_BARRIER|LJ_GC2_HS_ALLOC_BLACK);
  return 0;
}

static int assert_pending_c(lua_State *L)
{
  global_State *g = G(L);
  TGState *tg = G2TG(g);
  assert(tg != NULL);
  assert_pending(g, tg, g->gc2.hs_epoch - 1u,
		 LJ_GC2_HS_ENABLE_BARRIER|LJ_GC2_HS_ALLOC_BLACK);
  return 0;
}

static int assert_acked_now_c(lua_State *L)
{
  global_State *g = G(L);
  TGState *tg = G2TG(g);
  assert(tg != NULL);
  assert(g->gc2.hs_pending == 0);
  assert(tg->poll == 0);
  assert(tg->reqmask == 0);
  assert(tg->hs_epoch_ack == g->gc2.hs_epoch);
  return 0;
}

static int publish_error_c(lua_State *L)
{
  global_State *g = G(L);
  TGState *tg = G2TG(g);
  assert(tg != NULL);
  publish_manual(g, tg, LJ_GC2_HS_DISABLE_BARRIER|LJ_GC2_HS_ALLOC_WHITE);
  return luaL_error(L, "published error");
}

#if LJ_HASJIT
static int publish_flushj_c(lua_State *L)
{
  global_State *g = G(L);
  TGState *tg = G2TG(g);
  assert(tg != NULL);
  publish_manual(g, tg, LJ_GC2_HS_FLUSHJ);
  return 0;
}

static int assert_pending_flushj_c(lua_State *L)
{
  global_State *g = G(L);
  TGState *tg = G2TG(g);
  assert(tg != NULL);
  assert_pending(g, tg, g->gc2.hs_epoch - 1u, LJ_GC2_HS_FLUSHJ);
  return 0;
}

#if !LJ_ARM64_JIT_ROOT_RECORDER_FAIL_CLOSED && \
    !LJ_ARM64_JIT_LOOP_NATIVE_ENTRY_FAIL_CLOSED && \
    !LJ_ARM64_JIT_SIDE_RECORDER_FAIL_CLOSED
static void call_jit_flush_trace(lua_State *L, TraceNo traceno)
{
  int status;
  lua_getglobal(L, "jit");
  assert(lua_istable(L, -1));
  lua_getfield(L, -1, "flush");
  lua_remove(L, -2);
  lua_pushinteger(L, (lua_Integer)traceno);
  status = lua_pcall(L, 1, 0, 0);
  if (status != LUA_OK) {
    fprintf(stderr, "jit.flush(%u) failed: %s\n", (unsigned)traceno,
	    lua_tostring(L, -1));
    assert(status == LUA_OK);
  }
}
#endif
#endif

int main(void)
{
  lua_State *L = luaL_newstate();
  global_State *g;
  TGState *tg;
  uint64_t epoch0;
#if LJ_HASJIT && !LJ_ARM64_JIT_ROOT_RECORDER_FAIL_CLOSED && \
    !LJ_ARM64_JIT_LOOP_NATIVE_ENTRY_FAIL_CLOSED
  uint64_t scoped_slots0;
#endif
  uint32_t actions;

  assert(L != NULL);
  g = G(L);
  tg = G2TG(g);
  assert(tg != NULL);
  assert(g->gc2.tg_list == tg);
  assert(tg->poll == 0);
  assert(tg->reqmask == 0);

  lua_gc(L, LUA_GCSTOP, 0);
  luaL_openlibs(L);
#if LJ_TARGET_X64 && LJ_TARGET_LINUX
  check_return_interrupts(L);
#endif
  lua_pushcfunction(L, publish_poll_c);
  lua_setglobal(L, "publish_poll");
  lua_pushcfunction(L, assert_pending_c);
  lua_setglobal(L, "assert_pending");
  lua_pushcfunction(L, assert_acked_now_c);
  lua_setglobal(L, "assert_acked_now");
  lua_pushcfunction(L, publish_error_c);
  lua_setglobal(L, "publish_error");
#if LJ_HASJIT
  lua_pushcfunction(L, publish_flushj_c);
  lua_setglobal(L, "publish_flushj");
  lua_pushcfunction(L, assert_pending_flushj_c);
  lua_setglobal(L, "assert_pending_flushj");
#endif

  /* A disabled-JIT fixed-argument header must acknowledge only after it has
  ** filled all missing parameter slots and published the complete frame. */
  load_fixed_entry(L);
  lua_pushinteger(L, 11);
  epoch0 = g->gc2.hs_epoch;
  actions = LJ_GC2_HS_ENABLE_BARRIER|LJ_GC2_HS_ALLOC_BLACK;
  publish_manual(g, tg, actions);
  call_expect_args(L, 1, 42, "call_fixed_entry");
  assert_acked(g, tg, epoch0);
  assert(tg->mark_active == 1);
  assert(tg->alloc.alloc_black == 1);

  /* The vararg header publishes its relocated fixed arguments and new BASE
  ** before acknowledging the request. */
  load_vararg_entry(L);
  lua_pushinteger(L, 10);
  lua_pushinteger(L, 20);
  lua_pushinteger(L, 30);
  lua_pushinteger(L, 40);
  epoch0 = g->gc2.hs_epoch;
  actions = LJ_GC2_HS_DISABLE_BARRIER|LJ_GC2_HS_ALLOC_WHITE;
  publish_manual(g, tg, actions);
  call_expect_args(L, 4, 32, "call_vararg_entry");
  assert_acked(g, tg, epoch0);
  assert(tg->mark_active == 0);
  assert(tg->alloc.alloc_black == 0);

#if LJ_TARGET_X64
  /* A profiler interrupt and a grace request share the high half of the
  ** same trace poll. Neither producer or consumer can erase the other. */
  lj_tg_grace_request(tg);
  assert(!lj_tg_profile_request_acq(tg));
  lj_tg_profile_request_rel(tg, 1);
  assert(lj_tg_profile_request_xchg_acqrel(tg, 0) == 1);
  assert(lj_tg_vm_events_acq(tg) == LJ_TG_EVENT_GRACE);
  lj_tg_profile_request_rel(tg, 1);
  lj_tg_grace_consume(tg);
  assert(lj_tg_vm_events_acq(tg) == LJ_TG_EVENT_PROFILE);
  lj_tg_profile_request_rel(tg, 0);
  assert(!lj_tg_vm_events_acq(tg));
#endif
#if LJ_PROFILE_TGLOCAL
  /* Signal-cache targets publish profile_request without the handshake poll
  ** word. On ARM64 this fixture validates the real no-JIT interpreter poll;
  ** it makes no ARM64 JIT or XPOLL claim. */
  load_fixed_entry(L);
  lua_pushinteger(L, 11);
  epoch0 = g->gc2.hs_epoch;
  assert(tg->poll == 0);
  assert(tg->reqmask == 0);
  lj_tg_profile_request_rel(tg, 1);
  call_expect_args(L, 1, 42, "call_profile_only_entry");
  assert(g->gc2.hs_epoch == epoch0);
  assert(tg->poll == 0);
  assert(tg->reqmask == 0);
  assert(lj_tg_profile_request_acq(tg) == 0);
#endif

  load_loop(L);
  epoch0 = g->gc2.hs_epoch;
  actions = LJ_GC2_HS_ENABLE_BARRIER|LJ_GC2_HS_ALLOC_BLACK;
  publish_manual(g, tg, actions);
  call_expect(L, 64, "call_loop");
  assert_acked(g, tg, epoch0);
  assert(tg->mark_active == 1);
  assert(tg->alloc.alloc_black == 1);

  load_iter_after_publish(L);
  epoch0 = g->gc2.hs_epoch;
  call_expect(L, 3, "call_iter_after_publish");
  assert_acked(g, tg, epoch0);
  assert(tg->mark_active == 1);
  assert(tg->alloc.alloc_black == 1);

  load_return(L);
  epoch0 = g->gc2.hs_epoch;
  actions = LJ_GC2_HS_DISABLE_BARRIER|LJ_GC2_HS_ALLOC_WHITE;
  publish_manual(g, tg, actions);
  call_expect(L, 7, "call_return");
  assert_acked(g, tg, epoch0);
  assert(tg->mark_active == 0);
  assert(tg->alloc.alloc_black == 0);

  load_return_after_publish(L);
  epoch0 = g->gc2.hs_epoch;
  call_expect(L, 19, "call_return_after_publish");
  assert_acked(g, tg, epoch0);
  assert(tg->mark_active == 1);
  assert(tg->alloc.alloc_black == 1);

  load_error_after_publish(L);
  epoch0 = g->gc2.hs_epoch;
  call_expect_error(L, "call_error_after_publish");
  assert_acked(g, tg, epoch0);
  assert(tg->mark_active == 0);
  assert(tg->alloc.alloc_black == 0);

  /* Publish after entry into a deliberately non-terminating numeric FORL.
  ** This cannot be satisfied accidentally by a function-entry poll. The
  ** function itself is JIT-disabled even in an otherwise JIT-capable build. */
  load_numeric_for_stopreq(L);
  {
    VMPollPublisher pub;
    pthread_t th;
    int status;
    pub.g = g;
    pub.tg = tg;
    pub.start = 0;
    assert(pthread_create(&th, NULL, stopreq_poll_publisher, &pub) == 0);
    epoch0 = g->gc2.hs_epoch;
    la_store32_rel(&pub.start, 1);
    status = lua_pcall(L, 0, 1, 0);
    assert(pthread_join(th, NULL) == 0);
    if (status != LUA_ERRRUN) {
      fprintf(stderr, "numeric_for_stopreq unexpected status %d: %s\n",
	      status, lua_tostring(L, -1));
      assert(status == LUA_ERRRUN);
    }
    assert(strstr(lua_tostring(L, -1),
		  "thread interrupted: VM shutdown") != NULL);
    lua_pop(L, 1);
    assert_acked(g, tg, epoch0);
    assert((la_load8_acq(&tg->tg_flags) & TGF_STOPREQ) != 0);
    la_store8_rel(&tg->tg_flags,
	(uint8_t)(la_load8_acq(&tg->tg_flags) &
		  ~(TGF_STOPREQ|TGF_STOPREQ_FRESH)));
  }

#if LJ_ARM64_JIT_ROOT_RECORDER_FAIL_CLOSED
  /* A root-closed target still runs the complete interpreter safepoint half. */
  assert(G2J(g)->cur.traceno == 0);
  assert(G2J(g)->freetrace == 0);
  lua_close(L);
  puts("t-vm-safepoint: root-recorder-closed interpreter path OK");
  return 0;
#elif LJ_ARM64_JIT_LOOP_NATIVE_ENTRY_FAIL_CLOSED
  /* Root recording may be open independently. Do not enter the native LOOP
  ** trace/exit half until its own topology gate is open. */
  lua_close(L);
  puts("t-vm-safepoint: LOOP-native-entry-closed interpreter path OK");
  return 0;
#endif

#if LJ_HASJIT && !LJ_ARM64_JIT_ROOT_RECORDER_FAIL_CLOSED && \
    !LJ_ARM64_JIT_LOOP_NATIVE_ENTRY_FAIL_CLOSED
  load_jloop_flush_after_publish(L);
  assert(lua_pcall(L, 0, 1, 0) == LUA_OK);
  assert(lua_isfunction(L, -1));
  assert(traceref(G2J(g), 1) != NULL || G2J(g)->freetrace > 0);
  epoch0 = g->gc2.hs_epoch;
  lua_pushinteger(L, 20);
  lua_pushboolean(L, 1);
  assert(lua_pcall(L, 2, 1, 0) == LUA_OK);
  assert(lua_tointeger(L, -1) == 210);
  lua_pop(L, 1);
  assert_acked(g, tg, epoch0);
  assert(G2J(g)->cur.traceno == 0);
  epoch0 = g->gc2.hs_epoch;
  assert(lj_gc2_handshake(g, LJ_GC2_HS_FLUSHJ) == 1);
  assert(g->gc2.hs_epoch == epoch0 + 1u);
  assert(G2J(g)->freetrace == 0);
  epoch0 = g->gc2.hs_epoch;
  assert(luaL_dostring(L, "jit.flush()") == LUA_OK);
  assert(g->gc2.hs_epoch == epoch0);
  assert(tg->hs_epoch_ack == g->gc2.hs_epoch);
  epoch0 = g->gc2.hs_epoch;
  assert(luaL_dostring(L, "jit.flush(function() end)") == LUA_OK);
  assert(g->gc2.hs_epoch == epoch0);
  assert(tg->hs_epoch_ack == g->gc2.hs_epoch);
  epoch0 = g->gc2.hs_epoch;
  /* A disabled prototype with no compiled roots needs no peer exit.
  ** Check both the semantic flag and the absence of a retirement pass. */
  scoped_slots0 = gc2_jit_scoped_slots_retired_acq(g);
  assert(luaL_dostring(L,
    "local f = function() end; jit.off(f); return f") == LUA_OK);
  assert(lua_isfunction(L, -1));
  assert(proto_flags_acq(funcproto(funcV(L->top-1))) & PROTO_NOJIT);
  assert(gc2_jit_scoped_slots_retired_acq(g) == scoped_slots0);
  lua_pop(L, 1);
  assert(g->gc2.hs_epoch == epoch0);
  assert(tg->hs_epoch_ack == g->gc2.hs_epoch);
  epoch0 = g->gc2.hs_epoch;
  assert(luaL_dostring(L, "jit.flush(1)") == LUA_OK);
  assert(g->gc2.hs_epoch == epoch0);
  assert(tg->hs_epoch_ack == g->gc2.hs_epoch);

  load_scoped_flush_root(L);
  assert(lua_pcall(L, 0, 1, 0) == LUA_OK);
  assert(lua_isfunction(L, -1));
  assert(traceref(G2J(g), 1) != NULL);
  epoch0 = g->gc2.hs_epoch;
  scoped_slots0 = gc2_jit_scoped_slots_retired_acq(g);
  assert(luaL_dostring(L, "jit.flush(1)") == LUA_OK);
  assert(g->gc2.hs_epoch == epoch0 + 1u);
  assert(tg->hs_epoch_ack == g->gc2.hs_epoch);
  assert(traceref(G2J(g), 1) == NULL);
  assert(gc2_jit_scoped_slots_retired_acq(g) > scoped_slots0);
  epoch0 = g->gc2.hs_epoch;
  scoped_slots0 = gc2_jit_scoped_slots_retired_acq(g);
  assert(luaL_dostring(L, "jit.flush(1)") == LUA_OK);
  assert(g->gc2.hs_epoch == epoch0);
  assert(tg->hs_epoch_ack == g->gc2.hs_epoch);
  assert(gc2_jit_scoped_slots_retired_acq(g) == scoped_slots0);
  assert(count_scope_flushing_traces(G2J(g)) == 0);
  lua_pop(L, 1);

#if !LJ_ARM64_JIT_SIDE_RECORDER_FAIL_CLOSED
  load_scoped_flush_side(L);
  assert(lua_pcall(L, 0, 1, 0) == LUA_OK);
  assert(lua_isfunction(L, -1));
  {
    jit_State *J = G2J(g);
    GCtrace *root = traceref(J, 1);
    TraceNo sidetrace = first_trace_with_root(J, 1);
    GCtrace *side;
    IRIns *base;
    TraceNo parentno;
    ExitNo exitno;
    MCode *sidetarget;
    GCtrace *parent;
    uint32_t side_count0;
    uint32_t side_count1;
    uint16_t nchild0;
    int status;
    assert(root != NULL);
    assert(root->traceno == 1);
    assert(sidetrace != 0);
    side = traceref(J, sidetrace);
    assert(side != NULL);
    assert(side->traceno == sidetrace);
    base = &side->ir[REF_BASE];
    parentno = (TraceNo)base->op1;
    exitno = (ExitNo)base->op2;
    sidetarget = side->mcode;
    UNUSED(exitno);
    UNUSED(sidetarget);
    side_count0 = count_traces_with_root(J, 1);
    nchild0 = (uint16_t)trace_nchild_acq(root);
    assert(side_count0 > 0);
    assert(nchild0 > 0);
    epoch0 = g->gc2.hs_epoch;
    scoped_slots0 = gc2_jit_scoped_slots_retired_acq(g);
    call_jit_flush_trace(L, sidetrace);
    assert(g->gc2.hs_epoch == epoch0 + 1u);
    assert(tg->hs_epoch_ack == g->gc2.hs_epoch);
    assert(traceref(J, sidetrace) == NULL);
    root = traceref(J, 1);
    assert(root != NULL);
    assert(root->traceno == 1);
    side_count1 = count_traces_with_root(J, 1);
    assert(side_count1 < side_count0);
    assert(trace_nchild_acq(root) < nchild0);
    assert(count_scope_flushing_traces(J) == 0);
    assert(gc2_jit_scoped_slots_retired_acq(g) >
	   scoped_slots0);
    parent = traceref(J, parentno);
    assert(parent != NULL);
#if LJ_64 && defined(EXITSTUBS_PER_GROUP)
    if (parent->exittab && exitno < parent->nsnap)
      assert(trace_exittarget_acq(parent, exitno) != sidetarget);
#endif
    lua_pushvalue(L, -1);
    lua_pushinteger(L, 80);
    lua_pushboolean(L, 1);
    status = lua_pcall(L, 2, 1, 0);
    if (status != LUA_OK) {
      fprintf(stderr, "post-side-flush call failed: %s\n",
	      lua_tostring(L, -1));
      assert(status == LUA_OK);
    }
    assert(lua_tointeger(L, -1) == 4230);
    lua_pop(L, 1);
  }
  lua_pop(L, 1);

  load_scoped_flush_side(L);
  assert(lua_pcall(L, 0, 1, 0) == LUA_OK);
  assert(lua_isfunction(L, -1));
  assert(traceref(G2J(g), 1) != NULL);
  assert(count_traces_with_root(G2J(g), 1) > 0);
  epoch0 = g->gc2.hs_epoch;
  scoped_slots0 = gc2_jit_scoped_slots_retired_acq(g);
  assert(luaL_dostring(L, "jit.flush(1)") == LUA_OK);
  assert(g->gc2.hs_epoch == epoch0 + 1u);
  assert(traceref(G2J(g), 1) == NULL);
  assert(count_traces_with_root(G2J(g), 1) == 0);
  assert(gc2_jit_scoped_slots_retired_acq(g) >
	 scoped_slots0 + 1u);
  lua_pop(L, 1);
#endif

#if !LJ_ARM64_JIT_JFUNCF_NATIVE_ENTRY_FAIL_CLOSED
  /* The JFUNCF topology is open, but this recursive numeric shape is outside
  ** the literal-true native certificate. It therefore remains an interpreter
  ** hotcall-poll check, complementary to the dedicated native fixture. */
  assert(luaL_dostring(L, "jit.flush()") == LUA_OK);
  epoch0 = g->gc2.hs_epoch;
  scoped_slots0 = gc2_jit_scoped_slots_retired_acq(g);
  assert(count_scope_flushing_traces(G2J(g)) == 0);
  load_funcf_hotcall_after_publish(L);
  epoch0 = g->gc2.hs_epoch;
  call_expect(L, 64, "call_funcf_hotcall_after_publish");
  /*
  ** Recursive hotcall recording can run ordinary GC2 steps after the manual
  ** poll is acknowledged.  The invariant is that at least that epoch is
  ** consumed and no poll/request residue remains.
  */
  assert_acked_at_least(g, tg, epoch0);
#endif

#if !LJ_ARM64_JIT_JFUNCF_NATIVE_ENTRY_FAIL_CLOSED && \
    !LJ_ARM64_JIT_STITCH_RECORDER_FAIL_CLOSED && \
    !LJ_ARM64_JIT_STITCH_NATIVE_ENTRY_FAIL_CLOSED
  load_recorder_call_unroll_flush(L);
  scoped_slots0 = gc2_jit_scoped_slots_retired_acq(g);
  assert(lua_pcall(L, 0, 1, 0) == LUA_OK);
  assert(lua_toboolean(L, -1) == 1);
  lua_pop(L, 1);
  /*
  ** Recorder GC steps may cross GC2 sweep boundaries and advance the global
  ** safepoint epoch.  This case only requires the call-unroll cleanup to avoid
  ** the scoped JIT handshake path used by public trace flushes.
  */
  assert(g->gc2.hs_pending == 0);
  assert(tg->hs_epoch_ack == g->gc2.hs_epoch);
  assert(tg->poll == 0);
  assert(tg->reqmask == 0);
  assert(gc2_jit_scoped_slots_retired_acq(g) == scoped_slots0);
  assert(count_scope_flushing_traces(G2J(g)) == 0);
#endif

  load_trace_stopreq_loop(L);
  assert(lua_pcall(L, 0, 1, 0) == LUA_OK);
  assert(lua_isfunction(L, -1));
  assert(traceref(G2J(g), 1) != NULL || G2J(g)->freetrace > 0);
  {
    VMPollPublisher pub;
    pthread_t th;
    int status;
    pub.g = g;
    pub.tg = tg;
    pub.start = 0;
    assert(pthread_create(&th, NULL, stopreq_poll_publisher, &pub) == 0);
    epoch0 = g->gc2.hs_epoch;
    lua_pushinteger(L, 1000000000);
    la_store32_rel(&pub.start, 1);
    status = lua_pcall(L, 1, 1, 0);
    assert(pthread_join(th, NULL) == 0);
    if (status != LUA_ERRRUN) {
      fprintf(stderr, "trace_stopreq_loop unexpected status %d: %s\n", status,
	      lua_tostring(L, -1));
      assert(status == LUA_ERRRUN);
    }
    assert(strstr(lua_tostring(L, -1), "thread interrupted: VM shutdown") != NULL);
    lua_pop(L, 1);
    assert_acked(g, tg, epoch0);
    assert((la_load8_acq(&tg->tg_flags) & TGF_STOPREQ) != 0);
    la_store8_rel(&tg->tg_flags,
		  (uint8_t)(la_load8_acq(&tg->tg_flags) & ~(TGF_STOPREQ|TGF_STOPREQ_FRESH)));
  }
#endif

  lua_close(L);

  printf("t-vm-safepoint OK: loop, entry, return and unwind polls acked\n");
  return 0;
}
