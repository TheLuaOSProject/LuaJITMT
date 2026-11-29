/* Exercise the same worker-storage fixtures with different embedding owners. */
#ifndef TESTS_LIB_WORKER_STORAGE_HOST_H
#define TESTS_LIB_WORKER_STORAGE_HOST_H

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "lua_fixture_helpers.h"

static void *ljt_create_worker_host(void *arg)
{
  *(lua_State **)arg = ljt_lua_newstate_openlibs();
  return NULL;
}

static lua_State *ljt_worker_storage_host(lua_State **outer)
{
  const char *host = getenv("LJ_TEST_STORAGE_HOST");
  *outer = NULL;
  if (host && strcmp(host, "joined") == 0) {
    lua_State *L;
    pthread_t creator;
    assert(pthread_create(&creator, NULL, ljt_create_worker_host, &L) == 0);
    assert(pthread_join(creator, NULL) == 0);
    return L;
  }
  if (host) {
    assert(strcmp(host, "independent") == 0);
    *outer = ljt_lua_newstate_openlibs();
    lua_pushliteral(*outer, "outer heap");
  }
  return ljt_lua_newstate_openlibs();
}

static void ljt_close_worker_storage_host(lua_State *L, lua_State *outer)
{
  lua_close(L);
  if (outer) {
    assert(lua_gettop(outer) == 1 &&
	   strcmp(lua_tostring(outer, 1), "outer heap") == 0);
    lua_close(outer);
  }
}

#endif
