/* Inspect a committed trace while a peer is stopped in the recorder. */
#include <assert.h>
#include <sched.h>
#include <stdio.h>
#include <unistd.h>

#include "lj_atomic.h"
#include "lj_jit.h"
#include "../lib/lua_fixture_helpers.h"

static uint32_t parked;
static _Thread_local int watch;

void __real_lj_record_ins(jit_State *J);
void __wrap_lj_record_ins(jit_State *J)
{
  if (watch) {
    watch = 0;
    la_store32_rel(&parked, 1);
    while (la_load32_acq(&parked) == 1) sched_yield();
  }
  __real_lj_record_ins(J);
}

static int watch_recorder(lua_State *L)
{
  UNUSED(L);
  watch = 1;
  return 0;
}

static int recorder_wait(lua_State *L)
{
  UNUSED(L);
  while (la_load32_acq(&parked) == 0) sched_yield();
  return 0;
}

static int recorder_release(lua_State *L)
{
  UNUSED(L);
  la_store32_rel(&parked, 2);
  return 0;
}

int main(void)
{
  lua_State *L = ljt_lua_newstate_openlibs();
  alarm(30);
  lua_register(L, "watch_recorder", watch_recorder);
  lua_register(L, "recorder_wait", recorder_wait);
  lua_register(L, "recorder_release", recorder_release);
  ljt_lua_assert_ok(L, luaL_dostring(L,
    "local th, u = require('threading'), require('jit.util')\n"
    "local ready, go = th.channel(1), th.channel(1)\n"
    "local peer = th.spawn(function()\n"
    "  ready:send(true); go:recv(); watch_recorder()\n"
    "  local s=0; for i=1,10000 do s=s+i end; return s\n"
    "end)\n"
    "assert(ready:recv()); jit.flush(); jit.opt.start('hotloop=2')\n"
    "local function heat(n) local s=0; for i=1,n do s=s+i end; return s end\n"
    "assert(heat(1000) == 500500)\n"
    "local function check()\n"
    "  local tr=1; local info=assert(u.traceinfo(tr)); local snap=assert(u.tracesnap(tr,0))\n"
    "  local ir=assert(u.traceir(tr,1)); local k,kt=u.tracek(tr,-1)\n"
    "  assert(kt and info.nins>0)\n"
    "  go:send(true); recorder_wait()\n"
    "  local other=u.traceinfo(tr); local s=u.tracesnap(tr,0); local ins=u.traceir(tr,1)\n"
    "  local key,ty=u.tracek(tr,-1); recorder_release()\n"
    "  assert(other and other.nins==info.nins and other.nexit==info.nexit)\n"
    "  assert(s and s[0]==snap[0] and s[1]==snap[1] and ins==ir and key==k and ty==kt)\n"
    "end\n"
    "jit.off(check); check(); local ok,sum=peer:join(); assert(ok and sum==50005000)"),
    "trace metadata during recording");
  lua_close(L);
  puts("t-jit-util-recorder OK");
  return 0;
}
