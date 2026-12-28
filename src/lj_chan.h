/*
** Lockless channel substrate for LuaJIT-MT.
** Copyright (C) 2005-2026 Mike Pall. See Copyright Notice in luajit.h
*/

#ifndef _LJ_CHAN_H
#define _LJ_CHAN_H

#include "lj_obj.h"

#define LJ_CHAN_OK		0
#define LJ_CHAN_CLOSED		1
#define LJ_CHAN_FULL		2
#define LJ_CHAN_EMPTY		3
#define LJ_CHAN_TIMEOUT		4

typedef union LJChanSlot {
  la_u128 pair;
  struct {
    uint64_t seq;
    TValue tv;
  };
} LJChanSlot;

typedef struct LJChan {
  uint32_t cap;
  uint32_t mask;
  uint32_t rendezvous;
  uint32_t closed;
  uint64_t enq;
  uint64_t deq;
  union {
    uint64_t signal;  /* High half: event sequence. Low half: parked waiters. */
    struct {
#if LJ_LE
      uint32_t waiters, futex;
#else
      uint32_t futex, waiters;
#endif
    };
  };
  LJChanSlot slot[1];
} LJChan;

LJ_STATIC_ASSERT(sizeof(LJChanSlot) == 16);
LJ_STATIC_ASSERT(offsetof(LJChanSlot, tv) == 8);
LJ_STATIC_ASSERT(offsetof(LJChan, slot) % 16 == 0);
LJ_STATIC_ASSERT(sizeof(GCudata) % 16 == 0);

LJ_FUNC uint32_t lj_chan_round_capacity(uint32_t capacity);
LJ_FUNC MSize lj_chan_memsize(uint32_t capacity);
LJ_FUNC void lj_chan_init(LJChan *ch, uint32_t capacity);
LJ_FUNC int lj_chan_try_send(LJChan *ch, cTValue *tv);
LJ_FUNC int lj_chan_try_recv(LJChan *ch, TValue *out);
/* Collectable outputs need an enumerated destination, or a separately held
** strong root, across subsequent collector work. A stack destination remains
** valid across a blocking receive or a peek admission retry. */
LJ_FUNC int lj_chan_try_recv_gc(lua_State *L, LJChan *ch, TValue *out);
LJ_FUNC int lj_chan_send(lua_State *L, LJChan *ch, cTValue *tv);
LJ_FUNC int lj_chan_recv(lua_State *L, LJChan *ch, TValue *out);
LJ_FUNC int lj_chan_recv_gc(lua_State *L, LJChan *ch, TValue *out);
LJ_FUNC int lj_chan_send_timeout(lua_State *L, LJChan *ch, cTValue *tv,
				 int64_t ns);
LJ_FUNC int lj_chan_recv_timeout(lua_State *L, LJChan *ch, TValue *out,
				 int64_t ns);
LJ_FUNC int lj_chan_recv_timeout_gc(lua_State *L, LJChan *ch, TValue *out,
				    int64_t ns);
LJ_FUNC int lj_chan_peek_gc(lua_State *L, LJChan *ch, TValue *out);
LJ_FUNC void lj_chan_close(LJChan *ch);
LJ_FUNC int lj_chan_closed(LJChan *ch);

#endif
