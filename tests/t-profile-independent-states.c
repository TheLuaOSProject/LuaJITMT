#include <assert.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#include "luajit.h"

typedef struct Samples {
  lua_State *expected;
  int count;
} Samples;

static int poke(lua_State *L)
{
  (void)L;
  assert(raise(SIGPROF) == 0);
  return 0;
}

static void sample(void *data, lua_State *L, int count, int vmstate)
{
  Samples *s = (Samples *)data;
  assert(L == s->expected && count > 0 && strchr("NICGJ", vmstate));
  s->count += count;
}

static lua_State *new_main(void)
{
  lua_State *L = luaL_newstate();
  assert(L);
  luaL_openlibs(L);
  if (getenv("LJ_PROFILE_TEST_JOFF"))
    assert(luaJIT_setmode(L, 0, LUAJIT_MODE_ENGINE | LUAJIT_MODE_OFF));
  lua_register(L, "poke", poke);
  return L;
}

static void drive(lua_State *L, int resume)
{
  static const char script[] =
    "for i = 1, 100 do\n"
    "  poke()\n"
    "  local sum = 0; for j = 1, 120 do sum = sum + j end\n"
    "  assert(sum == 7260)\n"
    "end";
  assert(luaL_loadstring(L, script) == 0);
  assert((resume ? lua_resume(L, 0) : lua_pcall(L, 0, 0, 0)) == 0);
}

static void start(lua_State *L, Samples *s)
{
  s->expected = L;
  s->count = 0;
  luaJIT_profile_start(L, "i1000000", sample, s);
}

static void check(lua_State *L, int resume)
{
  Samples s;
  start(L, &s);
  drive(L, resume);
  luaJIT_profile_stop(L);
  assert(s.count == 100);
}

static void *unrelated_thread(void *unused)
{
  lua_State *L;
  (void)unused;
  assert(raise(SIGPROF) == 0);
  L = new_main();
  drive(L, 0);
  lua_close(L);
  assert(raise(SIGPROF) == 0);
  return NULL;
}

/* The host keeps each callback context addressable after stop, so a sample
** delivered to a retired session becomes a checked lifecycle error. */
typedef struct Session {
  int index;
  atomic_int samples, retired;
} Session;

static Session sessions[32];
static atomic_int finished;

static void visit(Session *s, int odd, int samples)
{
  assert((s->index & 1) == odd && !atomic_load(&s->retired));
  assert(samples > 0);
  atomic_fetch_add(&s->samples, samples);
}

static void even_sample(void *ud, lua_State *L, int n, int state)
{
  (void)L; (void)state;
  visit((Session *)ud, 0, n);
}

static void odd_sample(void *ud, lua_State *L, int n, int state)
{
  (void)L; (void)state;
  visit((Session *)ud, 1, n);
}

static int begin_session(lua_State *L)
{
  int i = luaL_checkint(L, 1);
  Session *s;
  assert(i >= 0 && (unsigned)i < sizeof(sessions)/sizeof(sessions[0]));
  s = &sessions[i];
  s->index = i;
  luaJIT_profile_start(L, "i1000000", i & 1 ? odd_sample : even_sample, s);
  return 0;
}

static int sampled(lua_State *L)
{
  int i = luaL_checkint(L, 1);
  lua_pushboolean(L, atomic_load(&sessions[i].samples) != 0);
  return 1;
}

static int end_session(lua_State *L)
{
  int i = luaL_checkint(L, 1);
  luaJIT_profile_stop(L);
  atomic_store(&sessions[i].retired, 1);
  return 0;
}

static int receiver_done(lua_State *L)
{
  if (lua_toboolean(L, 1)) atomic_store(&finished, 1);
  lua_pushboolean(L, atomic_load(&finished));
  return 1;
}

static void check_session_replacement(void)
{
  lua_State *L = new_main();
  lua_register(L, "begin_session", begin_session);
  lua_register(L, "end_session", end_session);
  lua_register(L, "sampled", sampled);
  lua_register(L, "receiver_done", receiver_done);
  assert(luaL_dostring(L,
    "local th = require('threading')\n"
    "local w = assert(th.spawn(function()\n"
    "  while not receiver_done() do poke() end\n"
    "  return true\n"
    "end))\n"
    "for i=0,31 do\n"
    "  begin_session(i)\n"
    "  while not sampled(i) do end\n"
    "  end_session(i)\n"
    "end\n"
    "receiver_done(true)\n"
    "local ok, v = w:join(10); assert(ok and v)") == 0);
  lua_close(L);
}

#ifdef __linux__
static void *profile_creator(void *ud)
{
  Samples *samples = (Samples *)ud;
  lua_State *L = new_main();
  start(L, samples);
  return L;
}

static void check_joined_active_profile(void)
{
  pthread_t creator;
  Samples samples;
  void *state;
  lua_State *L;
  assert(pthread_create(&creator, NULL, profile_creator, &samples) == 0);
  assert(pthread_join(creator, &state) == 0);
  L = (lua_State *)state;
  drive(L, 0);
  luaJIT_profile_stop(L);
  assert(samples.count == 100);
  lua_close(L);
}

#endif

int main(int argc, char **argv)
{
  struct sigaction ignore = {0}, old;
  lua_State *outer, *inner, *co, *survivor;
  Samples s;
  int isolate = argc == 1 || strcmp(argv[1], "stock") != 0;
  ignore.sa_handler = SIG_IGN;
  sigemptyset(&ignore.sa_mask);
  assert(sigaction(SIGPROF, &ignore, &old) == 0);
#ifdef __linux__
  if (isolate) check_joined_active_profile();
#endif
  outer = new_main();
  inner = new_main();
  check(outer, 0);
  check(inner, 0);
  co = lua_newthread(inner);
  check(co, 1);
  check(outer, 0);
  start(inner, &s);
  if (isolate) {
    pthread_t thread;
    /* While the selected VM is idle, run a different VM on its pthread and
    ** send signals before, during and after a foreign pthread's attachment. */
    drive(outer, 0);
    assert(pthread_create(&thread, NULL, unrelated_thread, NULL) == 0);
    assert(pthread_join(thread, NULL) == 0);
  }
  lua_close(outer);
  drive(inner, 0);
  luaJIT_profile_stop(inner);
  assert(s.count == 100);
  check(inner, 0);  /* Cold start after the initial TLS binding was closed. */
  survivor = new_main();
  start(inner, &s);
  drive(inner, 0);
  assert(s.count == 100);
  lua_close(inner);  /* Close stops this still-active profile. */
  check(survivor, 0);
  lua_close(survivor);
  if (isolate) check_session_replacement();
  assert(sigaction(SIGPROF, &old, NULL) == 0);
  puts("t-profile-independent-states OK");
  return 0;
}
