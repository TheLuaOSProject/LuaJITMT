/* Stop an actual timer transition while another embedding heap uses its API. */
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#include "luajit.h"
#include "lj_bc.h"
#include "lj_tg.h"
#include "lj_vm.h"

enum Transition { START = 1, STOP };
enum Operation { TRY_START, TRY_STOP, CLOSE };
static atomic_int armed, paused, release_timer;
static atomic_int disarming;
static atomic_int at_profile_instruction;
static _Thread_local int stop_at_profile_instruction;

int LJ_FASTCALL __real_lj_profile_interpreter(lua_State *L);
int LJ_FASTCALL __wrap_lj_profile_interpreter(lua_State *L)
{
  TGState *tg;
  int status;
  if (!stop_at_profile_instruction)
    return __real_lj_profile_interpreter(L);
  stop_at_profile_instruction = 0;
  tg = L2TG(L);
  assert(lj_tg_hookmask_load(tg) & HOOK_PROFILE);
  atomic_store(&at_profile_instruction, 1);
  while (lj_tg_hookmask_load(tg) & HOOK_PROFILE) sched_yield();
  status = __real_lj_profile_interpreter(L);
  assert(tg->dispatch[BC_MOV] != lj_vm_profhook);
  return status;
}

int __real_setitimer(int which, const struct itimerval *value,
		     struct itimerval *oldvalue);

int __wrap_setitimer(int which, const struct itimerval *value,
		     struct itimerval *oldvalue)
{
  if (which == ITIMER_PROF && value) {
    int transition = value->it_value.tv_usec || value->it_value.tv_sec ?
		     START : STOP;
    if (transition == STOP) atomic_store(&disarming, 1);
    if (atomic_compare_exchange_strong(&armed, &transition, 0)) {
      atomic_store(&paused, 1);
      while (!atomic_load(&release_timer)) sched_yield();
    }
  }
  return __real_setitimer(which, value, oldvalue);
}

static int poke(lua_State *L)
{
  (void)L;
  assert(raise(SIGPROF) == 0);
  return 0;
}

static void sample(void *data, lua_State *L, int count, int vmstate)
{
  (void)L; (void)vmstate;
  *(int *)data += count;
}

static lua_State *new_vm(void)
{
  lua_State *L = luaL_newstate();
  assert(L);
  luaL_openlibs(L);
  lua_register(L, "poke", poke);
  return L;
}

static void check_samples(lua_State *L, int *samples)
{
  int before = *samples;
  assert(luaL_dostring(L, "for i=1,8 do poke() end") == 0);
  assert(*samples > before);
}

static void *own_timer(void *arg)
{
  enum Transition transition = *(enum Transition *)arg;
  lua_State *L = new_vm();
  int samples = 0;
  if (transition == START) atomic_store(&armed, START);
  luaJIT_profile_start(L, "i1000000", sample, &samples);
  check_samples(L, &samples);
  if (transition == STOP) atomic_store(&armed, STOP);
  luaJIT_profile_stop(L);
  lua_close(L);
  return NULL;
}

static int finalize(lua_State *L)
{
  int **count = (int **)lua_touserdata(L, 1);
  ++**count;
  return 0;
}

static void run(enum Transition transition, enum Operation operation)
{
  lua_State *L = new_vm();
  int finalized = 0, samples = 0;
  pthread_t owner;
  *(int **)lua_newuserdata(L, sizeof(int *)) = &finalized;
  lua_newtable(L);
  lua_pushcfunction(L, finalize);
  lua_setfield(L, -2, "__gc");
  lua_setmetatable(L, -2);  /* Keep it reachable until this heap closes. */
  atomic_store(&paused, 0);
  atomic_store(&release_timer, 0);
  assert(pthread_create(&owner, NULL, own_timer, &transition) == 0);
  while (!atomic_load(&paused)) sched_yield();
  if (operation == TRY_START) {
    luaJIT_profile_start(L, "i1000000", sample, &samples);
  } else if (operation == TRY_STOP) {
    luaJIT_profile_stop(L);
  } else {
    lua_close(L);
    assert(finalized == 1);
  }
  assert(samples == 0);
  atomic_store(&release_timer, 1);
  assert(pthread_join(owner, NULL) == 0);
  if (operation != CLOSE) {
    luaJIT_profile_start(L, "i1000000", sample, &samples);
    check_samples(L, &samples);
    lua_close(L);
    assert(finalized == 1);
  }
}

static int wait_for_disarm(lua_State *L)
{
  (void)L;
  while (!atomic_load(&disarming)) sched_yield();
  return 0;
}

static int sample_and_wait(lua_State *L)
{
  stop_at_profile_instruction = 1;
  return poke(L);
}

static int wait_for_instruction(lua_State *L)
{
  (void)L;
  while (!atomic_load(&at_profile_instruction)) sched_yield();
  return 0;
}

static void stop_at_dispatch(void)
{
  lua_State *L = new_vm();
  int samples = 0;
  lua_register(L, "sample_and_wait", sample_and_wait);
  lua_register(L, "wait_for_instruction", wait_for_instruction);
  luaJIT_profile_start(L, "i1000000", sample, &samples);
  assert(luaL_dostring(L,
    "local th = require('threading')\n"
    "local w = assert(th.spawn(function()\n"
    "  sample_and_wait(); local s = 0; for j=1,20 do s=s+j end; return s\n"
    "end))\n"
    "wait_for_instruction(); require('jit.profile').stop()\n"
    "local ok, sum = w:join(10); assert(ok and sum == 210)") == 0);
  assert(samples == 0);
  lua_close(L);
}

static void callback_stop(const char *mode)
{
  lua_State *L = new_vm();
  int samples = 0;
  lua_register(L, "wait_for_disarm", wait_for_disarm);
  lua_pushstring(L, mode);
  lua_setglobal(L, "operation");
  atomic_store(&disarming, 0);
  assert(luaL_dostring(L,
    "local th, profile = require('threading'), require('jit.profile')\n"
    "local entered, done = th.channel(1), false\n"
    "local w = assert(th.spawn(function()\n"
    "  assert(entered:recv(10)); profile.stop(); return true\n"
    "end))\n"
    "profile.start('i1000000', function()\n"
    "  assert(entered:send(true, 10)); wait_for_disarm()\n"
    "  if operation == 'error' then done = true; error('sample callback error') end\n"
    "  if operation == 'restart' then profile.start('i1000000', "
         "function() end) else profile.stop() end\n"
    "  done = true\n"
    "end)\n"
    "poke(); local n = 0; for i=1,100 do n=n+i end\n"
    "local ok, value = w:join(10); assert(ok and value and done and n==5050)"
    ) == 0);
  luaJIT_profile_start(L, "i1000000", sample, &samples);
  check_samples(L, &samples);
  lua_close(L);
}

int main(int argc, char **argv)
{
  struct sigaction ignore = {0}, prior;
  int t, op;
  ignore.sa_handler = SIG_IGN;
  sigemptyset(&ignore.sa_mask);
  assert(sigaction(SIGPROF, &ignore, &prior) == 0);
  if (argc == 2 && strcmp(argv[1], "dispatch") == 0) {
    stop_at_dispatch();
  } else if (argc == 2 && strcmp(argv[1], "all") != 0) {
    callback_stop(argv[1]);
  } else if (argc == 3) {
    run((enum Transition)atoi(argv[1]), (enum Operation)atoi(argv[2]));
  } else {
    for (t = START; t <= STOP; t++)
      for (op = TRY_START; op <= CLOSE; op++)
	run((enum Transition)t, (enum Operation)op);
    callback_stop("stop");
    callback_stop("restart");
    callback_stop("error");
    stop_at_dispatch();
  }
  assert(sigaction(SIGPROF, &prior, NULL) == 0);
  puts("t-profile-independent-progress OK");
  return 0;
}
