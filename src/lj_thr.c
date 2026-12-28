/*
** OS-thread substrate for LuaJIT-MT.
** Copyright (C) 2005-2026 Mike Pall. See Copyright Notice in luajit.h
*/

#define lj_thr_c
#define LUA_CORE

#include "lj_obj.h"
#include "lj_atomic.h"
#include "lj_dispatch.h"
#include "lj_gc2.h"
#include "lj_safepoint.h"
#include "lj_state.h"
#include "lj_tg.h"
#include "lj_thr.h"
#include "lj_trace.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#if LJ_TARGET_WINDOWS
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <malloc.h>
#else
#include <sched.h>
#include <time.h>
#include <unistd.h>
#if LJ_TARGET_LINUX
#include <fcntl.h>
#include <linux/magic.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/vfs.h>
#include <sys/syscall.h>
#ifndef MADV_WIPEONFORK
#define MADV_WIPEONFORK 18
#endif
#endif
#endif

#define LJ_THR_TG_EXACT_TAG ((uintptr_t)1u)
#define LJ_THR_TG_TAG_MASK LJ_THR_TG_EXACT_TAG
#define LJ_THR_TG_SIGNAL_RAW_TAG ((uintptr_t)2u)
#define LJ_THR_TG_SIGNAL_TAG_MASK \
  (LJ_THR_TG_EXACT_TAG|LJ_THR_TG_SIGNAL_RAW_TAG)
#define LJ_THR_TG_SIGNAL_ACTOR_TAG LJ_THR_TG_SIGNAL_TAG_MASK
typedef char lj_thr_tg_tag_requires_alignment[
  __alignof__(TGState) >= 4 ? 1 : -1];
typedef char lj_thr_tg_tag_requires_pointer_width[
  sizeof(uintptr_t) == sizeof(void *) ? 1 : -1];

#if LJ_TARGET_WINDOWS
/* The process TLS slot holds a stable per-thread cell. The cell's tagged word
** is the complete hot binding: low bit zero is a raw compatibility TG pointer;
** low bit one means TLS owns one exact registry lease for the masked body.
** This indirection makes every mutation after first admission an atomic cell
** store instead of another fallible TlsSetValue call. */
#define LJ_THR_TG_CELL_SIZE 64u
typedef struct LJThrTGCell {
  uintptr_t tagged_word;
  LJThrGC2TLS gc2;
  uint32_t actor_id;
  uint8_t pad[LJ_THR_TG_CELL_SIZE - sizeof(uintptr_t) -
	      sizeof(LJThrGC2TLS) - sizeof(uint32_t)];
} LJThrTGCell;
typedef char lj_thr_tg_cell_is_one_cacheline[
  sizeof(LJThrTGCell) == LJ_THR_TG_CELL_SIZE ? 1 : -1];

static uint32_t lj_tls_tg_key = TLS_OUT_OF_INDEXES;
static INIT_ONCE lj_tls_tg_once = INIT_ONCE_STATIC_INIT;
#if defined(LJ_THR_TLS_TEST_HELPERS)
static uint32_t lj_tls_test_fail_index_alloc_after;
static uint32_t lj_tls_test_fail_cell_alloc_after;
static uint32_t lj_tls_test_fail_cell_publish_after;

void lj_thr_tls_test_fail_index_alloc(uint32_t nth)
{
  la_store32_rel(&lj_tls_test_fail_index_alloc_after, nth);
}

void lj_thr_tls_test_fail_cell_alloc(uint32_t nth)
{
  la_store32_rel(&lj_tls_test_fail_cell_alloc_after, nth);
}

void lj_thr_tls_test_fail_cell_publish(uint32_t nth)
{
  la_store32_rel(&lj_tls_test_fail_cell_publish_after, nth);
}

static int lj_thr_tls_test_fail_now(uint32_t *count)
{
  uint32_t current = la_load32_acq(count);
  while (current != 0) {
    uint32_t next = current - 1u;
    if (la_cas32(count, &current, next, LA_ACQ_REL, LA_ACQ))
      return next == 0;
  }
  return 0;
}
#endif

static DWORD lj_thr_tls_alloc_index(void)
{
#if defined(LJ_THR_TLS_TEST_HELPERS)
  if (lj_thr_tls_test_fail_now(&lj_tls_test_fail_index_alloc_after)) {
    SetLastError(ERROR_NOT_ENOUGH_MEMORY);
    return TLS_OUT_OF_INDEXES;
  }
#endif
  return TlsAlloc();
}

static LJThrTGCell *lj_thr_tls_alloc_cell(void)
{
#if defined(LJ_THR_TLS_TEST_HELPERS)
  if (lj_thr_tls_test_fail_now(&lj_tls_test_fail_cell_alloc_after)) {
    SetLastError(ERROR_NOT_ENOUGH_MEMORY);
    return NULL;
  }
#endif
  return (LJThrTGCell *)_aligned_malloc(sizeof(LJThrTGCell),
					       LJ_THR_TG_CELL_SIZE);
}

static BOOL lj_thr_tls_publish_cell(DWORD key, LJThrTGCell *cell)
{
#if defined(LJ_THR_TLS_TEST_HELPERS)
  if (lj_thr_tls_test_fail_now(&lj_tls_test_fail_cell_publish_after)) {
    SetLastError(ERROR_NOT_ENOUGH_MEMORY);
    return FALSE;
  }
#endif
  return TlsSetValue(key, cell);
}
#else
static LJ_TLS uintptr_t lj_tls_tg_word;
static LJ_TLS uint32_t lj_tls_actor_id;
#endif
static uint32_t lj_thr_next_tid;
static uint32_t lj_thr_next_actor;

#if LJ_THR_TG_SIGNAL_CACHE
/* Each node stays in its original bucket. The process incarnation and next
** link are immutable after publication. An owner of zero admits another
** pthread from that bucket after the previous destructor cleared its mirror.
** Tags 1 and 2 mirror exact and raw TG pointers. Tag 3 carries only a
** physical actor id when raw TLS is empty; id zero marks an exact clear. */
#define LJ_THR_TG_SIGNAL_BUCKETS 256u
typedef struct LJThrTGSignalCell {
  struct LJThrTGSignalCell *next;
  uint64_t generation;
  uintptr_t process;
  uintptr_t owner;
  uintptr_t tagged_word;
} LJThrTGSignalCell;

static LJThrTGSignalCell *lj_tg_signal_buckets[LJ_THR_TG_SIGNAL_BUCKETS];
/* Zero is uninitialized, UINTPTR_MAX is sealed, other values encode key + 1. */
static uintptr_t lj_tg_signal_key_word;
static uint32_t lj_tg_signal_atfork_state;
static uint32_t lj_tg_signal_process_poisoned;
static uint64_t lj_tg_signal_generation = 1u;
static uintptr_t lj_tg_signal_process_cached;
#if LJ_TARGET_LINUX
/* Linux applies MADV_WIPEONFORK in the kernel for libc and raw fork/clone
** paths alike. The page is dedicated so zeroing cannot corrupt unrelated
** state. A handler accepts only READY; owner context advances the generation
** before publishing READY again. */
#define LJ_THR_SIGNAL_FORK_PAGE_SIZE 4096u
#define LJ_THR_SIGNAL_FORK_DIRTY 0u
#define LJ_THR_SIGNAL_FORK_BUILDING 1u
#define LJ_THR_SIGNAL_FORK_READY 2u
typedef struct LJThrSignalForkPage {
  uint32_t state;
} LJThrSignalForkPage;
static LJThrSignalForkPage *lj_tg_signal_fork_page;
#endif
#if defined(LJ_THR_SIGNAL_TEST_HELPERS)
static uint32_t lj_tg_signal_test_fail_key_create_after;
static uint32_t lj_tg_signal_test_fail_cell_alloc_after;
static uint32_t lj_tg_signal_test_fail_cell_publish_after;
#if LJ_TARGET_LINUX
static uint32_t lj_tg_signal_test_fail_fork_page_after;
#endif
static uint32_t lj_tg_signal_test_destructor_count;
static uintptr_t lj_tg_signal_test_destructor_last_word;
static int lj_thr_signal_test_fail_now(uint32_t *count);
#endif

typedef char lj_thr_signal_pthread_id_must_fit[
  sizeof(pthread_t) == sizeof(uintptr_t) ? 1 : -1];

#define LJ_THR_ATFORK_EMPTY 0u
#define LJ_THR_ATFORK_BUILDING 1u
#define LJ_THR_ATFORK_READY 2u
typedef char lj_thr_signal_key_must_fit[
  sizeof(pthread_key_t) <= sizeof(uintptr_t) ? 1 : -1];

/* Function-address relocations are resolved when the image is loaded, unlike
** a lazy PLT/TLV call first reached from a signal. Artifact gates check that
** the handler getter calls only these eagerly-bound POSIX functions. */
static pthread_t (*volatile lj_thr_signal_pthread_self_fn)(void) =
  pthread_self;
static pid_t (*volatile lj_thr_signal_getpid_fn)(void) = getpid;

static LJ_AINLINE uintptr_t lj_thr_signal_process(void)
{
  return (uintptr_t)lj_thr_signal_getpid_fn();
}

static LJ_AINLINE uintptr_t lj_thr_signal_owner(void)
{
  /* Linux x64 and the current Apple x86-64/ARM64 ABIs represent pthread_t in
  ** one pointer-sized scalar; no compiler TLS address is taken here. Apple
  ** does not make this a portable POSIX guarantee: calling pthread_self() from
  ** a signal handler is an implementation-specific Darwin ABI dependency,
  ** covered by native-host runtime and Mach-O artifact checks. */
  return (uintptr_t)lj_thr_signal_pthread_self_fn();
}

static LJ_AINLINE uint32_t lj_thr_signal_bucket(uint64_t generation,
                                                uintptr_t process,
                                                uintptr_t owner)
{
  uint64_t x = (uint64_t)owner ^ ((uint64_t)process << 32) ^ generation;
  x ^= x >> 33;
  x *= UINT64_C(0xff51afd7ed558ccd);
  x ^= x >> 33;
  return (uint32_t)x & (LJ_THR_TG_SIGNAL_BUCKETS - 1u);
}

#if LJ_TARGET_LINUX
static LJThrSignalForkPage *lj_thr_signal_fork_page_ensure(void)
{
  LJThrSignalForkPage *page = (LJThrSignalForkPage *)
    la_loadptr_acq((void *const *)&lj_tg_signal_fork_page);
  if (!page) {
#if defined(LJ_THR_SIGNAL_TEST_HELPERS)
    if (lj_thr_signal_test_fail_now(
          &lj_tg_signal_test_fail_fork_page_after))
      return NULL;
#endif
    LJThrSignalForkPage *candidate = (LJThrSignalForkPage *)mmap(
      NULL, LJ_THR_SIGNAL_FORK_PAGE_SIZE, PROT_READ | PROT_WRITE,
      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    void *expected = NULL;
    if (candidate == MAP_FAILED)
      return NULL;
    if (madvise(candidate, LJ_THR_SIGNAL_FORK_PAGE_SIZE,
                MADV_WIPEONFORK) != 0) {
      (void)munmap(candidate, LJ_THR_SIGNAL_FORK_PAGE_SIZE);
      return NULL;
    }
    la_store32_rlx(&candidate->state, LJ_THR_SIGNAL_FORK_READY);
    if (la_casptr((void **)&lj_tg_signal_fork_page, &expected, candidate,
                  LA_REL, LA_ACQ)) {
      page = candidate;
    } else {
      (void)munmap(candidate, LJ_THR_SIGNAL_FORK_PAGE_SIZE);
      page = (LJThrSignalForkPage *)expected;
    }
  }
  return page;
}

static LJ_AINLINE int lj_thr_signal_fork_ready(void)
{
  LJThrSignalForkPage *page = (LJThrSignalForkPage *)
    la_loadptr_acq((void *const *)&lj_tg_signal_fork_page);
  return page && la_load32_acq(&page->state) == LJ_THR_SIGNAL_FORK_READY;
}

static LJ_AINLINE void lj_thr_signal_fork_publish_ready(void)
{
  LJThrSignalForkPage *page = (LJThrSignalForkPage *)
    la_loadptr_acq((void *const *)&lj_tg_signal_fork_page);
  if (page)
    la_store32_rel(&page->state, LJ_THR_SIGNAL_FORK_READY);
}
#else
static LJ_AINLINE int lj_thr_signal_fork_ready(void)
{
  return 1;
}

static LJ_AINLINE void lj_thr_signal_fork_publish_ready(void)
{
}
#endif

/* Advance the process incarnation without ever wrapping. The cached PID is
** zero throughout the transition, so the asynchronous reader fails closed.
** A saturated generation permanently poisons this process copy. */
static void lj_thr_signal_process_advance(uintptr_t process)
{
  uint64_t generation = la_load64_acq(&lj_tg_signal_generation);
  la_storeuptr_rel(&lj_tg_signal_process_cached, 0);
  if (generation == UINT64_MAX) {
    la_store32_rel(&lj_tg_signal_process_poisoned, 1);
  } else {
    la_store64_rel(&lj_tg_signal_generation, generation + 1u);
  }
  if (la_load32_acq(&lj_tg_signal_atfork_state) ==
      LJ_THR_ATFORK_BUILDING)
    la_store32_rel(&lj_tg_signal_atfork_state, LJ_THR_ATFORK_EMPTY);
  la_storeuptr_rel(&lj_tg_signal_process_cached, process);
}

/* pthread_atfork child hook. Only async-signal-safe, lock-free target atomics
** and the eagerly relocated getpid entry are reachable from here. Resetting a
** copied BUILDING state prevents a child from waiting for a vanished builder. */
static void lj_thr_signal_atfork_child(void)
{
  lj_thr_signal_process_advance(lj_thr_signal_process());
  lj_thr_signal_fork_publish_ready();
}

/* Repair a fork which bypassed pthread_atfork (raw syscall/foreign runtime),
** and initialize the first process identity. Every cold cache admission calls
** this even when the pthread key already exists. */
static int lj_thr_signal_process_repair(uint32_t *advanced)
{
  int saved_errno = errno;
  uintptr_t process = lj_thr_signal_process();
  uintptr_t cached;
#if LJ_TARGET_LINUX
  LJThrSignalForkPage *page;
#endif
  if (advanced)
    *advanced = 0;
  if (process == 0) {
    errno = saved_errno;
    return 0;
  }
#if LJ_TARGET_LINUX
  page = lj_thr_signal_fork_page_ensure();
  if (!page) {
    errno = saved_errno;
    return 0;
  }
  for (;;) {
    uint32_t fork_state = la_load32_acq(&page->state);
    if (fork_state == LJ_THR_SIGNAL_FORK_READY)
      break;
    if (fork_state == LJ_THR_SIGNAL_FORK_DIRTY) {
      uint32_t expected = LJ_THR_SIGNAL_FORK_DIRTY;
      if (la_cas32(&page->state, &expected, LJ_THR_SIGNAL_FORK_BUILDING,
                   LA_ACQ_REL, LA_ACQ)) {
        /* The kernel witness, unlike a numeric PID, cannot be resurrected by
        ** an uninterrupted chain of raw forks and ancestor PID reuse. */
        lj_thr_signal_process_advance(process);
        if (advanced)
          *advanced = 1;
        la_store32_rel(&page->state, LJ_THR_SIGNAL_FORK_READY);
        errno = saved_errno;
        return !la_load32_acq(&lj_tg_signal_process_poisoned);
      }
      continue;
    }
    if (fork_state != LJ_THR_SIGNAL_FORK_BUILDING) {
      errno = saved_errno;
      return 0;
    }
    (void)sched_yield();
  }
#endif
  cached = la_loaduptr_acq(&lj_tg_signal_process_cached);
  if (cached == 0) {
    uintptr_t expected = 0;
    if (!la_casuptr(&lj_tg_signal_process_cached, &expected, process,
                    LA_REL, LA_ACQ))
      cached = expected;
    else
      cached = process;
  }
  if (cached != process) {
    uintptr_t expected = cached;
    if (la_casuptr(&lj_tg_signal_process_cached, &expected, 0,
                   LA_ACQ_REL, LA_ACQ)) {
      lj_thr_signal_process_advance(process);
      if (advanced)
        *advanced = 1;
    } else {
      do {
        cached = la_loaduptr_acq(&lj_tg_signal_process_cached);
        if (cached == process)
          break;
        (void)sched_yield();
      } while (cached == 0);
      if (cached != process) {
        errno = saved_errno;
        return 0;
      }
    }
  }
  errno = saved_errno;
  return !la_load32_acq(&lj_tg_signal_process_poisoned);
}

int lj_thr_tg_signal_process_snapshot(uint64_t *generation,
                                      uint32_t *advanced)
{
  int usable = lj_thr_signal_process_repair(advanced);
  if (generation)
    *generation = la_load64_acq(&lj_tg_signal_generation);
  return usable;
}

static int lj_thr_signal_atfork_ensure(void)
{
  int saved_errno = errno;
  for (;;) {
    uint32_t state = la_load32_acq(&lj_tg_signal_atfork_state);
    if (state == LJ_THR_ATFORK_READY) {
      errno = saved_errno;
      return 1;
    }
    if (state == LJ_THR_ATFORK_EMPTY) {
      uint32_t expected = LJ_THR_ATFORK_EMPTY;
      if (la_cas32(&lj_tg_signal_atfork_state, &expected,
                   LJ_THR_ATFORK_BUILDING, LA_ACQ_REL, LA_ACQ)) {
        int rc = pthread_atfork(NULL, NULL, lj_thr_signal_atfork_child);
        la_store32_rel(&lj_tg_signal_atfork_state,
                       rc == 0 ? LJ_THR_ATFORK_READY :
                                 LJ_THR_ATFORK_EMPTY);
        errno = saved_errno;
        return rc == 0;
      }
      continue;
    }
    (void)sched_yield();
    if (!lj_thr_signal_process_repair(NULL)) {
      errno = saved_errno;
      return 0;
    }
  }
}

#if defined(LJ_THR_SIGNAL_TEST_HELPERS)
static int lj_thr_signal_test_fail_now(uint32_t *count)
{
  uint32_t current = la_load32_acq(count);
  while (current != 0) {
    uint32_t next = current - 1u;
    if (la_cas32(count, &current, next, LA_ACQ_REL, LA_ACQ))
      return next == 0;
  }
  return 0;
}

void lj_thr_tg_signal_test_fail_key_create(uint32_t nth)
{
  la_store32_rel(&lj_tg_signal_test_fail_key_create_after, nth);
}

void lj_thr_tg_signal_test_fail_cell_alloc(uint32_t nth)
{
  la_store32_rel(&lj_tg_signal_test_fail_cell_alloc_after, nth);
}

void lj_thr_tg_signal_test_fail_cell_publish(uint32_t nth)
{
  la_store32_rel(&lj_tg_signal_test_fail_cell_publish_after, nth);
}

#if LJ_TARGET_LINUX
void lj_thr_tg_signal_test_fail_fork_page(uint32_t nth)
{
  la_store32_rel(&lj_tg_signal_test_fail_fork_page_after, nth);
}
#endif

uint64_t lj_thr_tg_signal_test_generation(void)
{
  return la_load64_acq(&lj_tg_signal_generation);
}

uintptr_t lj_thr_tg_signal_test_process(void)
{
  return la_loaduptr_acq(&lj_tg_signal_process_cached);
}

uint32_t lj_thr_tg_signal_test_poisoned(void)
{
  return la_load32_acq(&lj_tg_signal_process_poisoned);
}

void lj_thr_tg_signal_test_force_generation(uint64_t generation)
{
  la_store64_rel(&lj_tg_signal_generation, generation);
  la_store32_rel(&lj_tg_signal_process_poisoned, 0);
}

void lj_thr_tg_signal_test_force_process(uintptr_t process)
{
  la_storeuptr_rel(&lj_tg_signal_process_cached, process);
}

void lj_thr_tg_signal_test_advance_same_process(void)
{
  lj_thr_signal_process_advance(lj_thr_signal_process());
}

void lj_thr_tg_signal_test_force_atfork_building(void)
{
  la_store32_rel(&lj_tg_signal_atfork_state, LJ_THR_ATFORK_BUILDING);
}

uint32_t lj_thr_tg_signal_test_atfork_state(void)
{
  return la_load32_acq(&lj_tg_signal_atfork_state);
}
#endif

static void lj_thr_signal_cell_destructor(void *ptr)
{
  LJThrTGSignalCell *cell = (LJThrTGSignalCell *)ptr;
  uintptr_t word;
  if (!cell)
    return;
  /* Clear handler visibility first. For an exact tag, the lease remains
  ** represented by compiler TLS and is intentionally leaked by an unclean
  ** lifecycle exit until the production detach handoff owns its release. A
  ** raw compatibility tag owns no lease and simply dies with the thread. */
  word = la_loaduptr_acq(&cell->tagged_word);
  la_storeuptr_rel(&cell->tagged_word, 0);
#if defined(LJ_THR_SIGNAL_TEST_HELPERS)
  la_storeuptr_rel(&lj_tg_signal_test_destructor_last_word, word);
  (void)la_add32_acqrel(&lj_tg_signal_test_destructor_count, 1);
#else
  UNUSED(word);
#endif
  la_storeuptr_rel(&cell->owner, 0);
}

static int lj_thr_signal_key_decode(uintptr_t word, pthread_key_t *key)
{
  if (word == 0 || word == UINTPTR_MAX)
    return 0;
  *key = (pthread_key_t)(word - 1u);
  return 1;
}

static int lj_thr_signal_key_ensure(pthread_key_t *key)
{
  int saved_errno = errno;
  uintptr_t word;
  if (!lj_thr_signal_process_repair(NULL))
    return 0;
  word = la_loaduptr_acq(&lj_tg_signal_key_word);
  if (word == 0) {
    pthread_key_t candidate;
    int rc;
    /* No admission owns initialization. A suspended caller can retain its
    ** private key, but another caller can still publish a completed key. */
#if defined(LJ_THR_SIGNAL_TEST_HELPERS)
    if (lj_thr_signal_test_fail_now(&lj_tg_signal_test_fail_key_create_after))
      rc = EAGAIN;
    else
#endif
      rc = pthread_key_create(&candidate, lj_thr_signal_cell_destructor);
    if (rc == 0) {
      uintptr_t encoded = (uintptr_t)candidate + 1u;
      if (encoded != 0 && encoded != UINTPTR_MAX &&
          la_casuptr(&lj_tg_signal_key_word, &word, encoded,
                     LA_ACQ_REL, LA_ACQ))
        word = encoded;
      else
        (void)pthread_key_delete(candidate);  /* No value was installed. */
    }
    if (word == 0)
      word = la_loaduptr_acq(&lj_tg_signal_key_word);
  }
  errno = saved_errno;
  return lj_thr_signal_key_decode(word, key);
}

int lj_thr_tg_signal_activate(void)
{
  /* The caller must make this image process-stable before registration:
  ** pthread_atfork has no unregister operation. profile_timer_start pins its
  ** containing image first; the standalone fixture runs in the main image. */
  return lj_thr_signal_process_repair(NULL) && lj_thr_signal_atfork_ensure();
}

static LJThrTGSignalCell *lj_thr_signal_cell_specific(void)
{
  pthread_key_t key;
  if (!lj_thr_signal_key_decode(la_loaduptr_acq(&lj_tg_signal_key_word), &key))
    return NULL;
  return (LJThrTGSignalCell *)pthread_getspecific(key);
}

static LJThrTGSignalCell *lj_thr_signal_cell_prepare(void)
{
  LJThrTGSignalCell *cell, *head;
  pthread_key_t key;
  uint64_t generation;
  uintptr_t process, owner;
  uint32_t bucket;
  int fresh;
  int saved_errno = errno;
  if (!lj_thr_signal_key_ensure(&key))
    return NULL;
  cell = (LJThrTGSignalCell *)pthread_getspecific(key);
  process = la_loaduptr_acq(&lj_tg_signal_process_cached);
  generation = la_load64_acq(&lj_tg_signal_generation);
  owner = lj_thr_signal_owner();
  if (cell && cell->generation == generation && cell->process == process &&
      la_loaduptr_acq(&cell->owner) == owner) {
    errno = saved_errno;
    return cell;
  }
  if (process == 0 || owner == 0) {
    errno = saved_errno;
    return NULL;
  }
  bucket = lj_thr_signal_bucket(generation, process, owner);
  head = (LJThrTGSignalCell *)
    la_loadptr_acq((void *const *)&lj_tg_signal_buckets[bucket]);
  for (cell = head; cell; cell = cell->next) {
    uintptr_t idle = 0;
    if (cell->generation == generation && cell->process == process &&
        la_loaduptr_rlx(&cell->owner) == 0 &&
        la_casuptr(&cell->owner, &idle, owner, LA_ACQ_REL, LA_RLX))
      break;
  }
  fresh = cell == NULL;
  if (fresh) {
#if defined(LJ_THR_SIGNAL_TEST_HELPERS)
    if (!lj_thr_signal_test_fail_now(&lj_tg_signal_test_fail_cell_alloc_after))
#endif
      cell = (LJThrTGSignalCell *)malloc(sizeof(*cell));
    if (!cell) {
      errno = saved_errno;
      return NULL;
    }
    cell->generation = generation;
    cell->process = process;
    la_storeuptr_rlx(&cell->owner, owner);
    la_storeuptr_rlx(&cell->tagged_word, 0);
  }
  {
    int publish_error;
#if defined(LJ_THR_SIGNAL_TEST_HELPERS)
    if (lj_thr_signal_test_fail_now(&lj_tg_signal_test_fail_cell_publish_after))
      publish_error = ENOMEM;
    else
#endif
      publish_error = pthread_setspecific(key, cell);
    if (publish_error != 0) {
      if (fresh)
        free(cell);
      else
        la_storeuptr_rel(&cell->owner, 0);
      errno = saved_errno;
      return NULL;
    }
  }
  if (fresh) {
    do {
      cell->next = head;
    } while (!la_casptr((void **)&lj_tg_signal_buckets[bucket],
                        (void **)&head, cell, LA_REL, LA_ACQ));
  }
  errno = saved_errno;
  return cell;
}

static void lj_thr_signal_word_set(uintptr_t word)
{
  LJThrTGSignalCell *cell = lj_thr_signal_cell_specific();
  if (!cell)
    abort();  /* Exact admission prepared the process-stable signal cell. */
  la_storeuptr_rel(&cell->tagged_word, word);
}

static LJ_AINLINE uintptr_t lj_thr_signal_actor_word(uint32_t actor)
{
  return ((uintptr_t)actor << 2) | LJ_THR_TG_SIGNAL_ACTOR_TAG;
}

static void lj_thr_signal_word_clear_if_registered(void)
{
  LJThrTGSignalCell *cell = lj_thr_signal_cell_specific();
  if (cell)
    la_storeuptr_rel(&cell->tagged_word,
                     lj_thr_signal_actor_word(lj_thr_actor_current()));
}

static LJ_AINLINE uintptr_t lj_thr_signal_word_get(void)
{
  uintptr_t process = lj_thr_signal_process();
  uintptr_t cached = la_loaduptr_acq(&lj_tg_signal_process_cached);
  uint64_t generation;
  uintptr_t owner = lj_thr_signal_owner();
  LJThrTGSignalCell *cell;
  uintptr_t word;
  uint32_t bucket;
  /* getpid is a mandatory eager backstop on every lookup. It rejects a raw or
  ** missed fork before any inherited bucket node or TG body can be consumed. */
  if (process == 0 || process != cached || owner == 0 ||
      !lj_thr_signal_fork_ready() ||
      la_load32_acq(&lj_tg_signal_process_poisoned))
    return 0;
  generation = la_load64_acq(&lj_tg_signal_generation);
  bucket = lj_thr_signal_bucket(generation, process, owner);
  cell = (LJThrTGSignalCell *)
    la_loadptr_acq((void *const *)&lj_tg_signal_buckets[bucket]);
  while (cell) {
    if (cell->generation == generation && cell->process == process &&
        la_loaduptr_acq(&cell->owner) == owner) {
      word = la_loaduptr_acq(&cell->tagged_word);
      /* A word published by a successor orders that successor's owner claim
      ** before this check. Only the interrupted pthread can publish for its
      ** own live identity. */
      if (la_loaduptr_acq(&cell->owner) == owner)
        return word;
    }
    cell = cell->next;
  }
  return 0;
}

static LJ_AINLINE TGState *lj_thr_signal_word_decode(int accept_raw,
                                                     uint32_t *unbound_actor)
{
  uintptr_t word = lj_thr_signal_word_get();
  uintptr_t tag = word & LJ_THR_TG_SIGNAL_TAG_MASK;
  if (unbound_actor)
    *unbound_actor = tag == LJ_THR_TG_SIGNAL_ACTOR_TAG ?
                     (uint32_t)(word >> 2) : 0;
  if (tag != LJ_THR_TG_EXACT_TAG &&
      !(accept_raw && tag == LJ_THR_TG_SIGNAL_RAW_TAG))
    return NULL;
  word &= ~LJ_THR_TG_SIGNAL_TAG_MASK;
  return word != 0 && word % (uintptr_t)__alignof__(TGState) == 0 ?
         (TGState *)word : NULL;
}

TGState *lj_thr_get_tg_signal(void)
{
  return lj_thr_signal_word_decode(0, NULL);
}

TGState *lj_thr_get_tg_profile_signal(uint32_t *unbound_actor)
{
  return lj_thr_signal_word_decode(1, unbound_actor);
}

#if defined(LJ_THR_SIGNAL_TEST_HELPERS)
#if LJ_TARGET_OSX
LUA_API TGState *luaJIT_thr_tg_signal_test_get(void)
{
  return lj_thr_signal_word_decode(0, NULL);
}

LUA_API TGState *luaJIT_thr_tg_profile_signal_test_get(uint32_t *unbound_actor)
{
  return lj_thr_signal_word_decode(1, unbound_actor);
}
#else
LUA_API TGState *luaJIT_thr_tg_signal_test_get(void)
  __attribute__((alias("lj_thr_get_tg_signal")));
LUA_API TGState *luaJIT_thr_tg_profile_signal_test_get(uint32_t *unbound_actor)
  __attribute__((alias("lj_thr_get_tg_profile_signal")));
#endif
/* Mach-O nlist entries carry no symbol size. Keep an exported helper boundary
** after the two full-body getters so llvm-objdump does not include later
** stripped local functions in the final-image artifact check. */
LUA_API void luaJIT_thr_tg_signal_test_end(void)
{
}
#endif

/* pthread_key_delete prevents a later live-thread exit from calling back into
** an unloaded shared object. Concurrent dlclose/use remains outside the C ABI
** contract, but merely unloading after users stopped is safe. */
static void __attribute__((destructor)) lj_thr_signal_cache_fini(void)
{
  uintptr_t word = la_loaduptr_acq(&lj_tg_signal_key_word);
  pthread_key_t key;
  uint32_t bucket;
  la_storeuptr_rel(&lj_tg_signal_key_word, UINTPTR_MAX);
  if (lj_thr_signal_key_decode(word, &key)) {
    for (bucket = 0; bucket < LJ_THR_TG_SIGNAL_BUCKETS; bucket++) {
      LJThrTGSignalCell *cell = (LJThrTGSignalCell *)
        la_loadptr_acq((void *const *)&lj_tg_signal_buckets[bucket]);
      while (cell) {
        la_storeuptr_rel(&cell->tagged_word, 0);
        cell = cell->next;
      }
    }
    (void)pthread_key_delete(key);
  }
#if LJ_TARGET_LINUX
  /* Once atfork is READY the caller's image is process-stable and a handler
  ** may have selected this page, so leave it mapped for kernel reclamation.
  ** Before activation (notably a failed profile pin), no callback/handler was
  ** installed and an ordinary stopped-user dlclose may reclaim it. */
  if (la_load32_acq(&lj_tg_signal_atfork_state) ==
      LJ_THR_ATFORK_EMPTY) {
    LJThrSignalForkPage *page = (LJThrSignalForkPage *)
      la_loadptr_acq((void *const *)&lj_tg_signal_fork_page);
    la_storeptr_rel((void **)&lj_tg_signal_fork_page, NULL);
    if (page)
      (void)munmap(page, LJ_THR_SIGNAL_FORK_PAGE_SIZE);
  }
#endif
}

#if defined(LJ_THR_SIGNAL_TEST_HELPERS)
void lj_thr_tg_signal_test_reset_destructors(void)
{
  la_store32_rel(&lj_tg_signal_test_destructor_count, 0);
  la_storeuptr_rel(&lj_tg_signal_test_destructor_last_word, 0);
}

uint32_t lj_thr_tg_signal_test_destructors(void)
{
  return la_load32_acq(&lj_tg_signal_test_destructor_count);
}

uintptr_t lj_thr_tg_signal_test_last_destructor_word(void)
{
  return la_loaduptr_acq(&lj_tg_signal_test_destructor_last_word);
}
#endif
#else
static LJ_AINLINE void *lj_thr_signal_cell_prepare(void)
{
  return (void *)1;
}

static LJ_AINLINE void lj_thr_signal_word_set(uintptr_t word)
{
  UNUSED(word);
}

static LJ_AINLINE void lj_thr_signal_word_clear_if_registered(void)
{
}

TGState *lj_thr_get_tg_signal(void)
{
  return NULL;
}

TGState *lj_thr_get_tg_profile_signal(uint32_t *unbound_actor)
{
  if (unbound_actor) *unbound_actor = 0;
  return NULL;
}

int lj_thr_tg_signal_activate(void)
{
  return 1;
}

int lj_thr_tg_signal_prepare_current(TGState *expected_tg)
{
  UNUSED(expected_tg);
  return 1;
}

int lj_thr_tg_signal_process_snapshot(uint64_t *generation,
                                      uint32_t *advanced)
{
  if (generation)
    *generation = 1u;
  if (advanced)
    *advanced = 0;
  return 1;
}
#endif

uint32_t lj_thr_newid(void)
{
  return lj_thr_id_alloc(&lj_thr_next_tid);  /* 09 section 9.2. */
}

static uint32_t lj_thr_actor_newid(void)
{
  /* Actor ids occupy a separate non-wrapping namespace from logical TG ids. */
  return lj_thr_id_alloc(&lj_thr_next_actor);
}

#if LJ_TARGET_LINUX
/* Linux wakes CLONE_CHILD_CLEARTID joiners before removing the native TID.
** PF_EXITING is set in do_exit() before that wake, after the last opportunity
** to execute a userspace destructor. A signal-zero probe can still succeed
** throughout this interval. */
static int thr_proc_read(int dir, const char *name, char *buf, size_t size)
{
  int fd = openat(dir, name, O_RDONLY | O_CLOEXEC);
  ssize_t n;
  if (fd < 0) return 0;
  do { n = read(fd, buf, size-1); } while (n < 0 && errno == EINTR);
  close(fd);
  if (n <= 0) return 0;
  buf[n] = '\0';
  return 1;
}

static int thr_linux_task_exiting(uint32_t tid)
{
  char path[64], buf[4096], *field, *end;
  struct statfs fs;
  unsigned long flags;
  int dir, i, exiting = 0;
  snprintf(path, sizeof(path), "/proc/self/task/%u", tid);
  dir = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (dir < 0) return 0;
  if (fstatfs(dir, &fs) || fs.f_type != PROC_SUPER_MAGIC ||
      !thr_proc_read(dir, "status", buf, sizeof(buf)))
    goto done;
  /* A procfs mounted from an outer PID namespace can present a different
  ** thread under this number. The last NSpid names the thread in its own
  ** namespace. Both reads use the same retained task directory. */
  field = strstr(buf, "\nNSpid:");
  if (!field || !(end = strchr(field+7, '\n'))) goto done;
  *end = '\0';
  field = strrchr(field, '\t');
  if (!field || strtoul(field+1, &field, 10) != tid || field != end)
    goto done;
  if (!thr_proc_read(dir, "stat", buf, sizeof(buf))) goto done;
  /* The comm field can contain spaces, newlines and closing parentheses.
  ** Skip the state plus the five fields through tpgid to reach the flags. */
  field = strrchr(buf, ')');
  for (i = 0; field && i < 7; i++)
    field = strchr(field+1, ' ');
  if (!field || field[1] < '0' || field[1] > '9') goto done;
  flags = strtoul(field+1, &end, 10);
  exiting = *end == ' ' && (flags & 0x00000004u);  /* Linux PF_EXITING. */
done:
  close(dir);
  return exiting;
}

static int thr_linux_tid_gone(pid_t process, pid_t tid)
{
  return syscall(SYS_tgkill, process, tid, 0) == -1 && errno == ESRCH;
}

/* A main-state owner records its own native task while holding the paired TG
** and Lua state. Readers can compare a single snapshot with the actor whose
** ownership they intend to transfer. A reused native TID can veto a transfer.
** It cannot make the original task disappear while it still executes. */
void lj_thr_main_task_bind(global_State *g)
{
  int saved_errno = errno;
  pid_t process = getpid();
  long tid = syscall(SYS_gettid);
  la_u128 expect = { 0, 0 }, task = { 0, 0 };
  if (process > 0 && tid > 0 && (uint64_t)tid <= INT32_MAX) {
    task.hi = lj_thr_actor_current();
    task.lo = ((uint64_t)(uint32_t)process << 32) | (uint32_t)tid;
  }
  while (!la_cas128(&G2GG(g)->main_actor_task, &expect, task))
    ;
  errno = saved_errno;
}

static int thr_main_actor_exited(global_State *g, uint32_t actor)
{
  la_u128 task = la_load128_acq(&G2GG(g)->main_actor_task);
  pid_t process = (pid_t)(task.lo >> 32), tid = (pid_t)(uint32_t)task.lo;
  int saved_errno = errno, dead = 0;
  if (task.hi == actor && tid > 0 && process == getpid()) {
    dead = thr_linux_tid_gone(process, tid) ||
      thr_linux_task_exiting((uint32_t)tid) || thr_linux_tid_gone(process, tid);
  }
  errno = saved_errno;
  return dead;
}
#else
static int thr_main_actor_exited(global_State *g, uint32_t actor)
{
  UNUSED(g); UNUSED(actor);
  return 0;
}
#endif

#if LJ_TARGET_WINDOWS
static BOOL CALLBACK lj_thr_tls_init(PINIT_ONCE once, PVOID param,
				     PVOID *ctx)
{
  DWORD key;
  UNUSED(once);
  UNUSED(param);
  UNUSED(ctx);
  key = lj_thr_tls_alloc_index();
  if (key == TLS_OUT_OF_INDEXES) {
    la_store32_rel(&lj_tls_tg_key, TLS_OUT_OF_INDEXES);
    return FALSE;
  }
  la_store32_rel(&lj_tls_tg_key, (uint32_t)key);
  return TRUE;
}

int lj_thr_tg_tls_init(void)
{
  LJThrTGCell *cell;
  uint32_t actor;
  DWORD key;
  DWORD saved_error = GetLastError();
  int ok = 0;
  if (!InitOnceExecuteOnce(&lj_tls_tg_once, lj_thr_tls_init, NULL, NULL))
    goto out;
  key = (DWORD)la_load32_acq(&lj_tls_tg_key);
  if (key == TLS_OUT_OF_INDEXES)
    goto out;
  cell = (LJThrTGCell *)TlsGetValue(key);
  if (cell) {
    ok = la_load32_acq(&cell->actor_id) != 0;
    goto out;
  }
  cell = lj_thr_tls_alloc_cell();
  if (!cell)
    goto out;
  memset(cell, 0, sizeof(*cell));
  actor = lj_thr_actor_newid();
  if (actor == 0) {
    _aligned_free(cell);
    goto out;
  }
  la_store32_rel(&cell->actor_id, actor);
  if (!lj_thr_tls_publish_cell(key, cell)) {
    _aligned_free(cell);
    goto out;
  }
  ok = 1;
out:
  /* Admission is internal bookkeeping and must not overwrite the foreign
  ** call's thread-local Win32 error value, on either the hot or cold path. */
  SetLastError(saved_error);
  return ok;
}

static DWORD lj_thr_tls_key(void)
{
  return (DWORD)la_load32_acq(&lj_tls_tg_key);
}

LJThrGC2TLS *lj_thr_gc2_tls_current(void)
{
  DWORD key = lj_thr_tls_key();
  LJThrTGCell *cell;
  DWORD saved_error;
  if (key == TLS_OUT_OF_INDEXES)
    return NULL;
  /* TlsGetValue clears LastError on a successful NULL or non-NULL lookup.
  ** GC/SMR can run between a foreign call/callback body and the exact error
  ** snapshot, so the lookup must be invisible to that API contract. */
  saved_error = GetLastError();
  cell = (LJThrTGCell *)TlsGetValue(key);
  SetLastError(saved_error);
  return cell ? &cell->gc2 : NULL;
}

static uintptr_t lj_thr_tls_word_get(void)
{
  DWORD key = lj_thr_tls_key();
  LJThrTGCell *cell = key != TLS_OUT_OF_INDEXES ?
    (LJThrTGCell *)TlsGetValue(key) : NULL;
  return cell ? la_loaduptr_acq(&cell->tagged_word) : 0;
}

static uint32_t lj_thr_tls_actor_get(void)
{
  DWORD key = lj_thr_tls_key();
  LJThrTGCell *cell = NULL;
  DWORD saved_error = GetLastError();
  if (key != TLS_OUT_OF_INDEXES)
    cell = (LJThrTGCell *)TlsGetValue(key);
  /* Actor checks sit on FFI/API authorization paths. They must be invisible
  ** to the Win32 last-error contract just like the GC2 TLS accessor above. */
  SetLastError(saved_error);
  return cell ? la_load32_acq(&cell->actor_id) : 0;
}

static void lj_thr_tls_word_set(uintptr_t word)
{
  DWORD key = lj_thr_tls_key();
  LJThrTGCell *cell = key != TLS_OUT_OF_INDEXES ?
    (LJThrTGCell *)TlsGetValue(key) : NULL;
  if (!cell)
    abort();  /* Install admitted this thread, or an exact view proved it. */
  la_storeuptr_rel(&cell->tagged_word, word);
}

static DWORD WINAPI lj_thr_windows_main(void *arg)
{
  LJThr *thr = (LJThr *)arg;
  thr->ret = thr->func(thr->arg);
  return 0;
}
#else
int lj_thr_tg_tls_init(void)
{
  uint32_t actor = la_load32_acq(&lj_tls_actor_id);
  if (actor == 0) {
    actor = lj_thr_actor_newid();
    if (actor == 0)
      return 0;
    la_store32_rel(&lj_tls_actor_id, actor);
  }
  return 1;
}

static uintptr_t lj_thr_tls_word_get(void)
{
  return la_loaduptr_acq(&lj_tls_tg_word);
}

static void lj_thr_tls_word_set(uintptr_t word)
{
  la_storeuptr_rel(&lj_tls_tg_word, word);
}

static uint32_t lj_thr_tls_actor_get(void)
{
  return la_load32_acq(&lj_tls_actor_id);
}
#endif

uint32_t lj_thr_actor_current(void)
{
  return lj_thr_tls_actor_get();
}

uint32_t lj_thr_actor_ensure(void)
{
  return lj_thr_tg_tls_init() ? lj_thr_tls_actor_get() : 0;
}

#if defined(LJ_THR_TLS_TEST_HELPERS)
void lj_thr_tls_test_set_word(uintptr_t word)
{
  if (!lj_thr_tg_tls_init())
    abort();
  lj_thr_tls_word_set(word);
}
#endif

static TGState *lj_thr_tls_get(void)
{
  return (TGState *)(lj_thr_tls_word_get() & ~LJ_THR_TG_TAG_MASK);
}

#if LJ_THR_TG_SIGNAL_CACHE
int lj_thr_tg_signal_prepare_current(TGState *expected_tg)
{
  LJThrTGSignalCell *cell;
  uintptr_t word = lj_thr_tls_word_get();
  uintptr_t tag = word & LJ_THR_TG_SIGNAL_TAG_MASK;
  TGState *bound = (TGState *)(word & ~LJ_THR_TG_SIGNAL_TAG_MASK);
  uint32_t actor = lj_thr_actor_current();
  int saved_errno = errno;
  if (!expected_tg || !actor || lj_tg_actor_acq(expected_tg) != actor ||
      (tag != 0 && (tag != LJ_THR_TG_EXACT_TAG || !bound)) ||
      (bound && lj_tg_actor_acq(bound) != actor) ||
      (bound != expected_tg &&
       (!expected_tg->gl || expected_tg->gl->main_tg != expected_tg ||
        (bound && bound->gl == expected_tg->gl)))) {
    errno = saved_errno;
    return 0;
  }
  cell = lj_thr_signal_cell_prepare();
  if (!cell || (!word && la_loaduptr_acq(&cell->tagged_word) ==
                         LJ_THR_TG_SIGNAL_ACTOR_TAG)) {
    errno = saved_errno;
    return 0;
  }
  /* Persist no pointer to an independent main state. Its lifetime is
  ** protected by the active profiler only while a counted handler runs. */
  if (!bound)
    word = lj_thr_signal_actor_word(actor);
  else if (!tag)
    word |= LJ_THR_TG_SIGNAL_RAW_TAG;
  la_storeuptr_rel(&cell->tagged_word, word);
  errno = saved_errno;
  return 1;
}
#endif

int lj_thr_create(LJThr *thr, LJThrFunc func, void *arg)
{
  if (!thr || !func)
    return EINVAL;
  if (thr->tid == 0)
    thr->tid = lj_thr_newid();
  if (!lj_thr_id_is_owner(thr->tid)) {
    thr->tid = 0;
    return EAGAIN;
  }
#if LJ_TARGET_WINDOWS
  thr->func = func;
  thr->arg = arg;
  thr->ret = NULL;
  thr->handle = CreateThread(NULL, 0, lj_thr_windows_main, thr, 0,
			     &thr->sysid);  /* 09 section 9.3. */
  if (thr->handle == NULL) {
    thr->tid = 0;
    return EAGAIN;
  }
  return 0;
#else
  {
    int rc;
    rc = pthread_create(&thr->handle, NULL, func, arg);  /* 09 section 9.3. */
    if (rc != 0)
      thr->tid = 0;
    return rc;
  }
#endif
}

int lj_thr_join(LJThr *thr, void **ret)
{
  if (!thr)
    return EINVAL;
#if LJ_TARGET_WINDOWS
  if (WaitForSingleObject(thr->handle, INFINITE) != WAIT_OBJECT_0)
    return EINVAL;
  if (ret)
    *ret = thr->ret;
  CloseHandle(thr->handle);
  thr->handle = NULL;
  return 0;
#else
  return pthread_join(thr->handle, ret);  /* 09 section 9.4 substrate. */
#endif
}

uint32_t lj_thr_id(const LJThr *thr)
{
  return thr ? thr->tid : 0;
}

uint32_t lj_thr_current_id(global_State *g)
{
  TGState *tg = lj_thr_get_tg_fallback(g);
  return tg ? lj_tg_tid_acq(tg) : 0;
}

uint64_t lj_thr_now_ns(void)
{
#if LJ_TARGET_WINDOWS
  LARGE_INTEGER freq, ctr;
  if (!QueryPerformanceFrequency(&freq) || !QueryPerformanceCounter(&ctr) ||
      freq.QuadPart <= 0)
    return 0;
  return (uint64_t)ctr.QuadPart / (uint64_t)freq.QuadPart * 1000000000ull +
    (uint64_t)ctr.QuadPart % (uint64_t)freq.QuadPart * 1000000000ull /
    (uint64_t)freq.QuadPart;
#else
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
    return 0;
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}

typedef enum LJThrTGMode {
  LJ_THR_TG_MODE_EMPTY,
  LJ_THR_TG_MODE_RAW,
  LJ_THR_TG_MODE_KEYED,
  LJ_THR_TG_MODE_CORRUPT
} LJThrTGMode;

typedef struct LJThrTGView {
  TGState *body;
  LJTGRegistryKey key;
} LJThrTGView;

static int lj_thr_tg_borrow_empty(const LJTGRegistryBorrow *hold)
{
  return hold && !hold->active && hold->body == NULL &&
    hold->key.slot == NULL &&
    hold->key.incarnation == LJ_TGSLOT_INCARNATION_NONE;
}

static LJThrTGMode lj_thr_tg_view(LJThrTGView *view)
{
  uintptr_t word = lj_thr_tls_word_get();
  if (!view)
    return LJ_THR_TG_MODE_CORRUPT;
  view->body = NULL;
  view->key.slot = NULL;
  view->key.incarnation = LJ_TGSLOT_INCARNATION_NONE;
  if (word == 0)
    return LJ_THR_TG_MODE_EMPTY;
  view->body = (TGState *)(word & ~LJ_THR_TG_TAG_MASK);
  if ((word & LJ_THR_TG_EXACT_TAG) == 0)
    return LJ_THR_TG_MODE_RAW;
  if (!view->body ||
      (uintptr_t)view->body % (uintptr_t)__alignof__(TGState) != 0)
    return LJ_THR_TG_MODE_CORRUPT;
  /* The tag is ownership evidence for one ordinary lease. That lease keeps
  ** this body and its immutable embedded key alive while we reconstruct it. */
  view->key = view->body->registry_key;
  return lj_tgregistry_key_valid(&view->key) ? LJ_THR_TG_MODE_KEYED :
                                               LJ_THR_TG_MODE_CORRUPT;
}

static LJThrTGResult
lj_thr_tg_validate_view(const LJThrTGView *view, int new_target)
{
  LJTGRegistryBodySnap body;
  LJTGRegistrySlot *slot, *slow, *fast;
  LJTGSlotSnap snap;
  LJTGSlotResult status;
  TGState *tg;
  global_State *g;
  if (!view || !view->body ||
      (uintptr_t)view->body % (uintptr_t)__alignof__(TGState) != 0 ||
      !lj_tgregistry_key_valid(&view->key))
    return LJ_THR_TG_INVALID;
  snap.incarnation = LJ_TGSLOT_INCARNATION_NONE;
  snap.lease_count = 0;
  snap.state = LJ_TGSLOT_EMPTY;
  status = lj_tgregistry_key_snapshot(&view->key, &snap);
  if (!((status == LJ_TGSLOT_OK &&
         (snap.state == LJ_TGSLOT_ATTACHING ||
          snap.state == LJ_TGSLOT_LIVE ||
          snap.state == LJ_TGSLOT_DETACHING ||
          snap.state == LJ_TGSLOT_RETIRED)) ||
        (!new_target && status == LJ_TGSLOT_PINNED_RESULT &&
         snap.state == LJ_TGSLOT_PINNED)) ||
      snap.lease_count < 2u)
    return LJ_THR_TG_CORRUPT;
  if (new_target && snap.state != LJ_TGSLOT_ATTACHING &&
      snap.state != LJ_TGSLOT_LIVE)
    return LJ_THR_TG_CORRUPT;
  body = lj_tgregistry_slot_body_snapshot(view->key.slot);
  if (!lj_tgregistry_body_snap_is(&body, view->body,
                                  view->key.incarnation))
    return LJ_THR_TG_CORRUPT;
  tg = view->body;
  if (!lj_tgregistry_key_equal(&tg->registry_key, &view->key) || !tg->gl)
    return LJ_THR_TG_CORRUPT;
  /* The caller retains the universe lifetime while this dereferences tg->gl.
  ** Floyd detection rejects a corrupt cycle without imposing a size limit. */
  g = tg->gl;
  slot = gc2_tg_registry_head_acq(g);
  slow = fast = slot;
  while (slot) {
    if (slot == view->key.slot)
      return LJ_THR_TG_OK;
    slot = lj_tgregistry_slot_next_all(slot);
    slow = lj_tgregistry_slot_next_all(slow);
    fast = lj_tgregistry_slot_next_all(fast);
    if (fast)
      fast = lj_tgregistry_slot_next_all(fast);
    if (slow && slow == fast)
      return LJ_THR_TG_CORRUPT;
  }
  return LJ_THR_TG_CORRUPT;
}

static void lj_thr_tg_move_out(LJTGRegistryBorrow *hold,
                               const LJThrTGView *view)
{
  hold->key = view->key;
  hold->body = view->body;
  hold->active = 1;
}

static int lj_thr_tg_unowned_bind_admissible(TGState *tg)
{
  LJTGRegistryKey key = tg->registry_key;
  LJTGRegistryBodySnap body;
  LJTGSlotSnap snap;
  /* Actor zero on a LIVE TG is an explicit quiescent handoff. Generic TLS or
  ** lifecycle binding must not consume it: only the paired main-state
  ** transaction may migrate both TG and lua_State authority. The generic CAS
  ** remains available while the body is still private, or while its stable
  ** registry incarnation is visibly ATTACHING. A shadow-publication failure
  ** makes an invalid key ambiguous with an already-live TG, so it fails closed.
  **
  ** ATTACHING -> LIVE is an owner-only lifecycle transition. Publishing actor
  ** zero is itself quiescent, hence a lawful ATTACHING adoption cannot race a
  ** LIVE publication by the old actor. */
  if (!lj_tgregistry_key_valid(&key))
    return !lj_tg_registry_shadow_missed_acq(tg);
  if (lj_tgregistry_key_snapshot(&key, &snap) != LJ_TGSLOT_OK ||
      snap.state != LJ_TGSLOT_ATTACHING)
    return 0;
  body = lj_tgregistry_slot_body_snapshot(key.slot);
  return lj_tgregistry_body_snap_is(&body, tg, key.incarnation);
}

int lj_thr_tg_bind_current(TGState *tg)
{
  uint32_t actor, owner;
  if (!tg || lj_tg_flags_test_acq(tg, TGF_DEAD) ||
      !(actor = lj_thr_actor_ensure()))
    return 0;
  owner = lj_tg_actor_acq(tg);
  if (owner == actor)
    return 1;
  if (owner != 0)
    return 0;
  if (!lj_thr_tg_unowned_bind_admissible(tg))
    return 0;
  return lj_tg_actor_cas(tg, &owner, actor) || owner == actor;
}

/* Raw actor-zero publication is intentionally private. Callers must use the
** quiescent handoff below, which first closes any TLS/signal alias. */
static int lj_thr_tg_release_current_raw(TGState *tg)
{
  uint32_t actor = lj_thr_actor_current();
  uint32_t owner = actor;
  return tg && actor != 0 && lj_tg_actor_cas(tg, &owner, 0);
}

int lj_thr_tg_retire_current(TGState *tg)
{
  uint32_t actor = lj_thr_actor_current();
  uint32_t owner = actor;
  return tg && actor != 0 && actor != LJ_THR_ACTOR_RETIRED &&
    lj_tg_actor_cas(tg, &owner, LJ_THR_ACTOR_RETIRED);
}

LJThrTGResult lj_thr_tg_install(LJTGRegistryBorrow *new_hold)
{
  LJThrTGView current, incoming;
  LJThrTGMode mode;
  LJThrTGResult result;
  uintptr_t word;
  if (!new_hold || !new_hold->active || !new_hold->body ||
      !lj_tgregistry_key_valid(&new_hold->key) ||
      ((uintptr_t)new_hold->body & LJ_THR_TG_TAG_MASK) != 0)
    return LJ_THR_TG_INVALID;
  if (!lj_thr_tg_tls_init())
    return LJ_THR_TG_TLS_FAILURE;
  mode = lj_thr_tg_view(&current);
  if (mode == LJ_THR_TG_MODE_CORRUPT)
    return LJ_THR_TG_CORRUPT;
  if (mode != LJ_THR_TG_MODE_EMPTY)
    return LJ_THR_TG_EXPECT_MISMATCH;
  incoming.body = (TGState *)new_hold->body;
  incoming.key = new_hold->key;
  result = lj_thr_tg_validate_view(&incoming, 1);
  if (result != LJ_THR_TG_OK)
    return result;
  if (!lj_thr_signal_cell_prepare())
    return LJ_THR_TG_TLS_FAILURE;
  if (!lj_thr_tg_bind_current(incoming.body))
    return LJ_THR_TG_EXPECT_MISMATCH;
  word = (uintptr_t)incoming.body | LJ_THR_TG_EXACT_TAG;
  /* TLS acquires ownership before the signal-visible mirror. A handler in the
  ** gap merely drops a sample; once it sees the mirror, the lease is live. */
  lj_thr_tls_word_set(word);
  lj_thr_signal_word_set(word);
  lj_tgregistry_borrow_init(new_hold);
  return LJ_THR_TG_OK;
}

LJThrTGResult lj_thr_tg_swap(const LJTGRegistryKey *expected_old,
                             LJTGRegistryBorrow *new_hold,
                             LJTGRegistryBorrow *old_hold)
{
  LJThrTGView current, incoming;
  LJThrTGMode mode;
  LJThrTGResult result;
  uintptr_t word;
  if (!lj_tgregistry_key_valid(expected_old) || !new_hold ||
      !new_hold->active || !new_hold->body || old_hold == new_hold ||
      !lj_thr_tg_borrow_empty(old_hold) ||
      ((uintptr_t)new_hold->body & LJ_THR_TG_TAG_MASK) != 0)
    return LJ_THR_TG_INVALID;
  mode = lj_thr_tg_view(&current);
  if (mode == LJ_THR_TG_MODE_CORRUPT)
    return LJ_THR_TG_CORRUPT;
  if (mode != LJ_THR_TG_MODE_KEYED ||
      !lj_tgregistry_key_equal(&current.key, expected_old))
    return LJ_THR_TG_EXPECT_MISMATCH;
  result = lj_thr_tg_validate_view(&current, 0);
  if (result != LJ_THR_TG_OK)
    return result;
  incoming.body = (TGState *)new_hold->body;
  incoming.key = new_hold->key;
  result = lj_thr_tg_validate_view(&incoming, 1);
  if (result != LJ_THR_TG_OK)
    return result;
  /* fork(2) changes the process identity represented by a signal cell. The
  ** inherited exact TLS lease stays valid in the child copy, but a swap must
  ** first admit a child-local mirror before either binding is changed. */
  if (!lj_thr_signal_cell_prepare())
    return LJ_THR_TG_TLS_FAILURE;
  if (lj_tg_actor_acq(current.body) != lj_thr_actor_current() ||
      !lj_thr_tg_bind_current(incoming.body))
    return LJ_THR_TG_EXPECT_MISMATCH;
  word = (uintptr_t)incoming.body | LJ_THR_TG_EXACT_TAG;
  /* The old lease remains operation-owned until old_hold is materialized.
  ** Publish the new TLS owner before changing the signal mirror. */
  lj_thr_tls_word_set(word);
  lj_thr_signal_word_set(word);
  /* Both fungible token counts protect their exact bodies at this LP. */
  lj_thr_tg_move_out(old_hold, &current);
  lj_tgregistry_borrow_init(new_hold);
  return LJ_THR_TG_OK;
}

LJThrTGResult lj_thr_tg_clear(const LJTGRegistryKey *expected_old,
                              LJTGRegistryBorrow *old_hold)
{
  LJThrTGView current;
  LJThrTGMode mode;
  LJThrTGResult result;
  if (!lj_tgregistry_key_valid(expected_old) ||
      !lj_thr_tg_borrow_empty(old_hold))
    return LJ_THR_TG_INVALID;
  mode = lj_thr_tg_view(&current);
  if (mode == LJ_THR_TG_MODE_CORRUPT)
    return LJ_THR_TG_CORRUPT;
  if (mode != LJ_THR_TG_MODE_KEYED ||
      !lj_tgregistry_key_equal(&current.key, expected_old))
    return LJ_THR_TG_EXPECT_MISMATCH;
  result = lj_thr_tg_validate_view(&current, 0);
  if (result != LJ_THR_TG_OK)
    return result;
  if (lj_tg_actor_acq(current.body) != lj_thr_actor_current())
    return LJ_THR_TG_EXPECT_MISMATCH;
  /* A handler must stop seeing the body before TLS relinquishes ownership and
  ** before the caller can receive and release the reconstructed lease. */
  lj_thr_signal_word_set(LJ_THR_TG_SIGNAL_ACTOR_TAG);
  lj_thr_tls_word_set(0);
  /* The lease count remains owned by this operation until materialized. */
  lj_thr_tg_move_out(old_hold, &current);
  return LJ_THR_TG_OK;
}

int lj_thr_tg_current_key(LJTGRegistryKey *key)
{
  LJThrTGView current;
  LJThrTGMode mode;
  LJThrTGResult result;
  if (!key)
    return LJ_THR_TG_INVALID;
  key->slot = NULL;
  key->incarnation = LJ_TGSLOT_INCARNATION_NONE;
  mode = lj_thr_tg_view(&current);
  if (mode == LJ_THR_TG_MODE_EMPTY || mode == LJ_THR_TG_MODE_RAW)
    return LJ_THR_TG_EXPECT_MISMATCH;
  if (mode == LJ_THR_TG_MODE_CORRUPT)
    return LJ_THR_TG_CORRUPT;
  result = lj_thr_tg_validate_view(&current, 0);
  if (result != LJ_THR_TG_OK)
    return result;
  *key = current.key;
  return LJ_THR_TG_OK;
}

static void lj_thr_tls_set_raw(TGState *tg)
{
  uintptr_t word;
#if LJ_THR_TG_SIGNAL_CACHE
  LJThrTGSignalCell *signal_cell = NULL;
#endif
  if (tg && ((uintptr_t)tg & LJ_THR_TG_SIGNAL_TAG_MASK) != 0)
    abort();
  if (!lj_thr_tg_tls_init())
    abort();  /* Void raw callers cannot safely report per-thread admission. */
  word = lj_thr_tls_word_get();
  if ((word & LJ_THR_TG_EXACT_TAG) != 0)
    abort();  /* A void raw call cannot move the exact lease represented here. */
  /* Clear the old mirror before changing a raw binding. The transitional raw
  ** profile tag is same-thread-only and rejected by the exact signal getter.
  ** Admission failure merely drops profiler samples. */
  lj_thr_signal_word_clear_if_registered();
#if LJ_THR_TG_SIGNAL_CACHE
  if (tg)
    signal_cell = lj_thr_signal_cell_prepare();
#endif
  lj_thr_tls_word_set((uintptr_t)tg);
#if LJ_THR_TG_SIGNAL_CACHE
  if (signal_cell)
    la_storeuptr_rel(&signal_cell->tagged_word,
                     (uintptr_t)tg | LJ_THR_TG_SIGNAL_RAW_TAG);
#endif
}

void lj_thr_set_tg(TGState *tg)
{
  if (tg && !lj_thr_tg_bind_current(tg))
    abort();
  lj_thr_tls_set_raw(tg);  /* Raw compatibility until lifecycle migration. */
}

TGState *lj_thr_get_tg(void)
{
  return lj_thr_tls_get();
}

int lj_thr_tg_handoff_current(TGState *expected_tg)
{
  uint32_t actor = lj_thr_actor_current();
  uintptr_t word = lj_thr_tls_word_get();
  TGState *bound = (TGState *)(word & ~LJ_THR_TG_TAG_MASK);
  if (!expected_tg || actor == 0 ||
      lj_tg_actor_acq(expected_tg) != actor)
    return 0;
#if LJ_HASJIT
  {
    global_State *g = expected_tg->gl;
    uint32_t tid;
    LJJitOwnerWord owner;
    if (!g)
      return 0;
    tid = lj_tg_tid_acq(expected_tg);
    owner = jit_owner_word_acq(g);
    /* Actor zero would strand any target-owned recorder/lifecycle half without
    ** changing its event-session sequence. Synthetic fixtures may use tid 0;
    ** skip equality in that case so an empty {0,0} word is not a false owner.
    ** Handoff is stricter than logical detach: even CLOSED readers retain the
    ** old actor identity and therefore veto migration. */
    if ((tid != 0 &&
	 (jit_owner_token(owner) == tid || jit_owner_lifecycle(owner) == tid)) ||
	!lj_jit_event_sessions_quiescent(expected_tg))
      return 0;
  }
#endif
  if (bound == expected_tg) {
    if ((word & LJ_THR_TG_EXACT_TAG) != 0)
      return 0;  /* The caller must first return the exact registry lease. */
    /* Handler/TLS visibility closes before actor zero becomes transferable. */
    lj_thr_tls_set_raw(NULL);
  } else if (bound && lj_tg_actor_acq(bound) != actor) {
    return 0;  /* Do not preserve an already-corrupt unrelated binding. */
  }
  /* Nested Lua universes can share one physical actor while raw TLS continues
  ** to name the outer TG. That unrelated binding/signal mirror is preserved:
  ** it contains no alias to expected_tg and therefore needs no teardown. */
  return lj_thr_tg_release_current_raw(expected_tg);
}

TGState *lj_thr_get_tg_fallback(global_State *g)
{
  uint32_t actor = lj_thr_actor_current();
  TGState *tg = lj_thr_tls_get();
  if (actor == 0)
    return NULL;
  if (!g)
    return tg && lj_tg_actor_acq(tg) == actor ? tg : NULL;
  if (tg && tg->gl == g && lj_tg_actor_acq(tg) == actor)
    return tg;
  tg = g->main_tg;
  return tg && lj_tg_actor_acq(tg) == actor ? tg : NULL;
}

static int thr_main_claim(lua_State *L, int closing)
{
  global_State *g;
  TGState *tg;
  LJStateOwner owner, desired, expect;
  uint32_t actor, old_actor, prior_actor, tid, tg_expect;
  if (!L || !(g = G(L)) || L != mainthread_acq(g) ||
      mt_shutdown_acq(g) != 0 || !(tg = g->main_tg) ||
      !(actor = lj_thr_actor_ensure()))
    return 0;
  tid = lj_tg_tid_acq(tg);
  owner = lj_state_owner_word_acq(L);
  if (!lj_thr_id_is_owner(tid) || lj_state_owner_tid(owner) != tid)
    return 0;
  old_actor = lj_state_owner_actor(owner);
  if (old_actor == 0)
    return 0;
#if LJ_HASJIT
  /* Even the owning actor cannot close from inside a JIT event. Ordinary
  ** API calls made by the callback keep their existing actor and session. */
  if (closing && (jit_owner_word_acq(g) != jit_owner_pack(0, 0) ||
		  !lj_jit_event_sessions_detach_ready(tg)))
    return 0;
#else
  UNUSED(closing);
#endif
  desired = lj_state_owner_pack(tid, actor);
  if (lj_tg_actor_acq(tg) == actor && owner == desired &&
      lj_tg_actor_acq(tg) == actor)
    return 1;
  prior_actor = lj_tg_actor_acq(tg);
  /* Actor zero is published by an explicit quiescent handoff. A nonzero actor
  ** may be adopted only after the recorded kernel task has exited or can no
  ** longer execute userspace, and the paired state claim
  ** still names that exact actor.
  ** Raw-NULL TLS alone is never migration authority. A live-yet-quiescent
  ** creator still needs an explicit/public handoff; arbitrary close-vs-free
  ** lifetime races remain outside this carrier arbitration. */
  if (prior_actor != 0 &&
      (prior_actor != old_actor || !thr_main_actor_exited(g, prior_actor)))
    return 0;
  tg_expect = prior_actor;
  if (!lj_tg_actor_cas(tg, &tg_expect, actor))
    return 0;
  /* Reserve the physical TG before inspecting the old stack. Another
  ** successful successor can immediately enter Lua and change its cframe. */
  expect = owner;
  if (L->cframe != NULL ||
      lj_tg_in_native_acq(tg) != 0 || lj_tg_tab_read_depth_acq(tg) != 0 ||
      lj_tg_strtab_active_depth_acq(tg) != 0 ||
      lj_tg_strq_active_bucket_acq(tg) != NULL ||
      lj_tg_lexstate_acq(tg) != NULL || lj_tg_jit_active_acq(tg) ||
#if LJ_HASJIT
      !lj_jit_event_sessions_detach_ready(tg) ||
#endif
      lj_gc2_rootdesc_snapshot(&tg->root_desc, NULL) !=
	LJ_GC2_ROOTDESC_SNAPSHOT_IDLE ||
      !lj_state_owner_word_cas(L, &expect, desired)) {
    tg_expect = actor;
    if (!lj_tg_actor_cas(tg, &tg_expect, prior_actor))
      abort();
    return 0;
  }
  lj_thr_main_task_bind(g);
#if LJ_THR_TG_SIGNAL_CACHE
  /* A running profile can move with the main state. Admit this pthread's
  ** signal-side actor while the acquired TG still proves its identity. */
  (void)lj_thr_tg_signal_prepare_current(tg);
#endif
  /* A hook can change while this TG has no running owner. The new actor
  ** must dispatch its first bytecode with the published mode. */
  lj_dispatch_sync_tg(g, tg);
  /* A new physical actor also completes a wait for the old claim. */
  lj_state_owner_notify(L);
  if (lj_tg_actor_acq(tg) != actor ||
      lj_state_owner_word_acq(L) != desired ||
      lj_tg_actor_acq(tg) != actor)
    abort();
  return 1;
}

int lj_thr_main_close_claim(lua_State *L)
{
  return thr_main_claim(L, 1);
}

TGState *lj_thr_api_tg(global_State *g)
{
  TGState *tg = lj_thr_get_tg_fallback(g);
  if (LJ_UNLIKELY(!tg) && thr_main_claim(mainthread_acq(g), 0))
    tg = g->main_tg;
  return tg;
}

uint32_t lj_thr_api_id(global_State *g)
{
  TGState *tg = lj_thr_api_tg(g);
  return tg ? lj_tg_tid_acq(tg) : 0;
}

static void state_gcscan_wait_no_l(void)
{
  (void)lj_thr_retry_yield(NULL);
}

static void state_claim_init(LJStateClaim *claim)
{
  if (claim) {
    claim->L = NULL;
    claim->previous_L = NULL;
    claim->tg_hint = NULL;
    claim->owner_tg = NULL;
    claim->owner_word = 0;
    claim->tid = 0;
    claim->release = 0;
  }
}

static int state_current_normal_owner(lua_State *L, uint32_t tid,
				      TGState **tgp,
				      LJStateOwner *ownerp)
{
  uint32_t actor;
  TGState *tg;
  if (!L || !lj_thr_id_is_owner(tid) ||
      !(actor = lj_thr_actor_current()) ||
      !(tg = lj_thr_get_tg_fallback(G(L))) ||
      tg->gl != G(L) || lj_tg_actor_acq(tg) != actor ||
      lj_tg_tid_acq(tg) != tid || lj_tg_flags_test_acq(tg, TGF_DEAD) ||
      lj_tg_actor_acq(tg) != actor)
    return 0;
  if (tgp)
    *tgp = tg;
  if (ownerp)
    *ownerp = lj_state_owner_pack(tid, actor);
  return 1;
}

static int state_current_protocol_owner(lua_State *L, uint32_t sentinel,
					TGState **tgp,
					LJStateOwner *ownerp)
{
  uint32_t actor;
  if (!L || (sentinel != LJ_THREAD_GCSCAN &&
	     sentinel != LJ_THREAD_GCPREP) ||
      !(actor = lj_thr_actor_ensure()) || lj_thr_actor_current() != actor)
    return 0;
  /* Protocol claims are physical-actor capabilities, not logical TG claims.
  ** A collector admitted outside a Lua TG (including embedders and focused
  ** reclaim helpers) can therefore own GCSCAN/GCPREP without forging a TG.
  ** If this actor does have a universe TG, retain it only as a diagnostic hint. */
  if (tgp)
    *tgp = lj_thr_get_tg_fallback(G(L));
  if (ownerp)
    *ownerp = lj_state_owner_pack(sentinel, actor);
  return 1;
}

int lj_state_claim(lua_State *L, uint32_t tid)
{
  LJStateOwner current, desired;
  TGState *tg;
  uint32_t owner;
  if (!state_current_normal_owner(L, tid, &tg, &desired))
    return 0;
  UNUSED(tg);
  for (;;) {
    if (lj_state_gcprep_state_acq(L) != LJ_STATE_GCPREP_NONE)
      return 0;
    current = lj_state_owner_word_acq(L);
    owner = lj_state_owner_tid(current);
    if (owner == tid)
      return current == desired;
    if (owner == 0) {
      LJStateOwner expect = 0;
      if (current != 0)
	return 0;
      if (lj_state_owner_word_cas(L, &expect, desired)) {
	if (LJ_LIKELY(lj_state_gcprep_state_acq(L) ==
		      LJ_STATE_GCPREP_NONE))
	  return 1;
	lj_state_release(L, tid);
	return 0;
      }
      continue;
    }
    if (owner == LJ_THREAD_GCPREP)
      return 0;
    if (owner == LJ_THREAD_GCSCAN) {
      state_gcscan_wait_no_l();
      continue;
    }
    return 0;
  }
}

int lj_state_tryclaim(lua_State *L, uint32_t tid, LJStateClaim *claim)
{
  LJStateOwner current, desired;
  TGState *tg;
  uint32_t owner;
  state_claim_init(claim);
  if (!state_current_normal_owner(L, tid, &tg, &desired))
    return 0;
  for (;;) {
    if (lj_state_gcprep_state_acq(L) != LJ_STATE_GCPREP_NONE)
      return 0;
    current = lj_state_owner_word_acq(L);
    owner = lj_state_owner_tid(current);
    if (owner == tid) {
      if (current != desired)
	return 0;
      if (claim) {
	claim->L = L;
	claim->owner_tg = tg;
	claim->owner_word = desired;
	claim->tid = tid;
      }
      return 1;
    }
    if (owner == 0) {
      LJStateOwner expect = 0;
      if (current != 0)
	return 0;
      if (lj_state_owner_word_cas(L, &expect, desired)) {
	if (LJ_UNLIKELY(lj_state_gcprep_state_acq(L) !=
			LJ_STATE_GCPREP_NONE)) {
	  lj_state_release(L, tid);
	  return 0;
	}
	if (claim) {
	  claim->L = L;
	  claim->tg_hint = NULL;
	  claim->owner_tg = tg;
	  claim->owner_word = desired;
	  claim->tid = tid;
	  claim->release = 1;
	}
	return 1;
      }
      continue;
    }
    if (owner == LJ_THREAD_GCPREP)
      return 0;
    if (owner == LJ_THREAD_GCSCAN) {
      state_gcscan_wait_no_l();
      continue;
    }
    return 0;
  }
}

int lj_state_resumeclaim(lua_State *L, uint32_t tid, LJStateClaim *claim)
{
  if (!lj_state_tryclaim(L, tid, claim))
    return 0;
  /*
  ** Suspended coroutines are TG-neutral. A resume claim makes the coroutine
  ** temporarily run on the resumer's TG, then restores the previous hint
  ** before publishing the stack as unowned. The previous hint is usually NULL,
  ** but VM-event/callback states may already be attached while ownerless.
  */
  if (claim && claim->release) {
    claim->tg_hint = L->tg_hint;
    claim->previous_L = lj_tg_load_cur_L(claim->owner_tg);
    L->tg_hint = claim->owner_tg;
  }
  return 1;
}

void lj_state_resumeboundary_begin(const LJStateClaim *claim,
				    LJStateResumeBoundary *boundary)
{
  if (!claim || !boundary || !claim->release || !claim->owner_tg)
    abort();
  boundary->owner_tg = claim->owner_tg;
  boundary->cur_L = lj_tg_load_cur_L(claim->owner_tg);
  boundary->root_anchor_top =
    lj_tg_root_anchor_top_acq(claim->owner_tg);
}

void lj_state_resumeboundary_restore(const LJStateClaim *claim,
				      LJStateResumeBoundary *boundary,
				      int status)
{
  if (!claim || !boundary || !claim->release ||
      boundary->owner_tg != claim->owner_tg ||
      lj_state_owner_word_acq(claim->L) != claim->owner_word)
    abort();
  if (status)
    lj_tg_root_anchor_rollback(boundary->owner_tg,
			       boundary->root_anchor_top);
  else if (lj_tg_root_anchor_top_acq(boundary->owner_tg) !=
	   boundary->root_anchor_top)
    abort();
  lj_tg_store_cur_L(boundary->owner_tg, boundary->cur_L);
  boundary->owner_tg = NULL;
  boundary->cur_L = NULL;
  boundary->root_anchor_top = 0;
}

int lj_state_gcscan_claim(lua_State *L, LJStateClaim *claim)
{
  LJStateOwner current, desired;
  TGState *tg;
  uint32_t owner;
  state_claim_init(claim);
  if (!state_current_protocol_owner(L, LJ_THREAD_GCSCAN, &tg, &desired))
    return 0;
  for (;;) {
    if (lj_state_gcprep_state_acq(L) != LJ_STATE_GCPREP_NONE)
      return 0;
    current = lj_state_owner_word_acq(L);
    owner = lj_state_owner_tid(current);
    if (owner == 0) {
      LJStateOwner expect = 0;
      if (current != 0)
	return 0;
      if (lj_state_owner_word_cas(L, &expect, desired)) {
	if (claim) {
	  claim->L = L;
	  claim->tg_hint = NULL;
	  claim->owner_tg = tg;
	  claim->owner_word = desired;
	  claim->tid = LJ_THREAD_GCSCAN;
	  claim->release = 1;
	}
	return 1;
      }
      continue;
    }
    if (owner == LJ_THREAD_GCSCAN) {
      /*
      ** The scan sentinel carries an actor but no logical TG owner id. A scanner can
      ** rediscover the same lua_State through another grey edge while it owns
      ** that sentinel, so waiting here can self-deadlock. Report the state as
      ** busy; GC2 will requeue it or let the owning thread satisfy NEEDSCAN.
      */
      return 0;  /* 05 section 5.7.2: scan claim handoff. */
    }
    if (owner == LJ_THREAD_GCPREP)
      return 0;
    return 0;
  }
}

static void state_stack_dirty(lua_State *L, TGState *tg, uint32_t tid)
{
  if (!L || !tg || !lj_thr_id_is_owner(tid) || tg->gl != G(L) ||
      lj_tg_tid_acq(tg) != tid)
    return;
  lj_tg_stack_dirty_epoch_add_rlx(tg, 1);
}

static int state_release_exact(lua_State *L, TGState *tg,
			       LJStateOwner expected)
{
  global_State *g;
  uint32_t actor = lj_state_owner_actor(expected);
  uint32_t tid = lj_state_owner_tid(expected);
  LJStateOwner current = expected;
  if (!L || !(g = G(L)) || actor == 0 ||
      lj_thr_actor_current() != actor)
    return 0;
  if (lj_thr_id_is_owner(tid)) {
    LJStateOwner sentinel = lj_state_owner_pack(LJ_THREAD_GCSCAN, actor);
    uint32_t tgactor;
    if (!tg || tg->gl != g || lj_tg_tid_acq(tg) != tid)
      return 0;
    tgactor = lj_tg_actor_acq(tg);
    if (tgactor != actor || lj_tg_flags_test_acq(tg, TGF_DEAD) ||
	lj_tg_actor_acq(tg) != actor)
      return 0;
    state_stack_dirty(L, tg, tid);
    if (!lj_state_owner_word_cas(L, &current, sentinel))
      return 0;
    if (lj_thr_actor_current() != actor || lj_tg_tid_acq(tg) != tid ||
	lj_tg_flags_test_acq(tg, TGF_DEAD) ||
	lj_tg_actor_acq(tg) != actor)
      abort();  /* Never continue cleanup after paired authority was lost. */
    lj_gc2_thread_owner_releasing(g, L, tid, 0);
    /* Notify under the sentinel. Publishing owner zero is the final L access. */
    lj_state_owner_notify(L);
    lj_state_owner_word_rel(L, 0);
  } else {
    if (tid != LJ_THREAD_GCSCAN && tid != LJ_THREAD_GCPREP)
      return 0;
    if (lj_thr_actor_current() != actor)
      abort();
    /* Protocol waiters never sleep on sentinel words. Wake first anyway so
    ** an old-tid waiter from a completed transfer is conservatively released,
    ** then make the exact CAS the final access to L. */
    lj_state_owner_notify(L);
    if (!lj_state_owner_word_cas(L, &current, 0))
      return 0;
  }
  return 1;
}

/* Release an exact physical state capability without dereferencing its TG.
** This covers nested/non-TLS carriers when the nonwaiting metadata reader is
** closed, and post-detach wrappers whose TG is already terminal. Invalidate
** the prior owner-scan certificate after taking the GCSCAN sentinel, then
** publish an unconditional recovery identity before owner zero. */
static int state_release_cold_exact(global_State *g, lua_State *L,
				    LJStateOwner expected)
{
  uint32_t actor = lj_state_owner_actor(expected);
  uint32_t tid = lj_state_owner_tid(expected);
  LJStateOwner current = expected;
  LJStateOwner sentinel = lj_state_owner_pack(LJ_THREAD_GCSCAN, actor);
  if (!g || !L || G(L) != g || !lj_thr_id_is_owner(tid) || actor == 0 ||
      lj_thr_actor_current() != actor ||
      !lj_state_owner_word_cas(L, &current, sentinel))
    return 0;
  if (lj_thr_actor_current() != actor)
    abort();
  lj_state_scan_epoch_rel(L, 0);
  lj_state_scan_dirty_epoch_rel(L, ~(uint64_t)0);
  lj_gc2_thread_owner_releasing(g, L, tid, 1);
  /* Recovery is durable before this wake. As in the hot path, the sentinel
  ** keeps the address live and owner zero is the final body access. */
  lj_state_owner_notify(L);
  lj_state_owner_word_rel(L, 0);
  return 1;
}

void lj_state_dropclaim(LJStateClaim *claim)
{
  if (claim && claim->release) {
    if (!state_release_exact(claim->L, claim->owner_tg,
			     claim->owner_word))
      abort();  /* A stack handle cannot durably retain lost claim authority. */
    claim->release = 0;
  }
}

void lj_state_resume_release(lua_State *L, uint32_t tid)
{
  if (L && tid != 0) {
    L->tg_hint = NULL;
    lj_state_release(L, tid);
  }
}

uint32_t lj_state_resume_release_result(lua_State *L, uint32_t tid,
					 uint32_t result)
{
  lj_state_resume_release(L, tid);
  return result;
}

void lj_state_dropresumeclaim(LJStateClaim *claim)
{
  if (claim && claim->release) {
    TGState *running_hint = claim->L->tg_hint;
    claim->L->tg_hint = claim->tg_hint;
    /* VM entry can publish the target as current. Restore the caller while
    ** the target is still owned, before another actor can claim it. */
    lj_tg_store_cur_L(claim->owner_tg, claim->previous_L);
    if (!state_release_exact(claim->L, claim->owner_tg,
			     claim->owner_word)) {
      claim->L->tg_hint = running_hint;
      abort();  /* Keep the running carrier attached on impossible cleanup. */
    }
    claim->release = 0;
  }
}

uint32_t lj_state_owner_wait(lua_State *L, lua_State *target, uint32_t owner,
			     int64_t ns)
{
  LJStateOwner expected;
  if (!target || owner == 0)
    return 0;
  /* Scan release publishes zero as its final access to the state. It
  ** cannot send a second notification after that lifetime boundary. */
  if (owner == LJ_THREAD_GCSCAN || owner == LJ_THREAD_GCPREP)
    return lj_thr_retry_yield(L);
  expected = lj_state_owner_word_acq(target);
  if (lj_state_owner_tid(expected) != owner)
    return 0;
  return lj_thr_wait_owner(L, &target->thr_owner, expected,
                           &target->owner_wait_seq, ns);
}

uint32_t lj_thr_wait_owner(lua_State *L, uint64_t *word, uint64_t expected,
                           uint32_t *signal, int64_t ns)
{
  uint32_t seq = la_load32_acq(signal);
  if (!(seq & 1u)) {
    if (!la_cas32(signal, &seq, seq + 1u, LA_ACQ_REL, LA_ACQ))
      return 0;
    seq++;
  }
  /* Order registration against the releasing owner's CAS on the same
  ** full word, including any actor handoff. If we win, its acquire CAS
  ** observes the armed generation. If we lose, retry without sleeping. The
  ** kernel compares the generation, so a wake before syscall entry counts
  ** even if the numeric owner id remains the same. */
  if (!la_cas64(word, &expected, expected, LA_ACQ_REL, LA_ACQ))
    return 0;
  return lj_thr_wait_u32(L, signal, seq, ns);
}

/* A parked mutator must stay visible to stack scans and shutdown. The
** caller keeps the word alive, decides whether its recorder may be detached
** and checks its own STOPREQ policy on return. A wake is only a reason to
** recheck the predicate. In particular the kernel may observe a newer word
** before it puts this thread to sleep. */
uint32_t lj_thr_wait_u32(lua_State *L, uint32_t *word, uint32_t expected,
                          int64_t ns)
{
  TGState *tg = L ? L2TG(L) : lj_thr_tls_get();
  if (tg)
    lj_native_enter(tg);
  (void)la_futex_wait(word, expected, ns);
  return L ? lj_native_leave(L) : tg ? lj_native_leave_tg(tg) : 0;
}

void lj_state_release(lua_State *L, uint32_t tid)
{
  global_State *g;
  TGState *tg = NULL;
  LJStateOwner expected = 0;
  if (!L || tid == 0)
    return;
  g = G(L);  /* Retain before owner0 makes L eligible for reclamation. */
  if (lj_thr_id_is_owner(tid)) {
    if (!state_current_normal_owner(L, tid, &tg, &expected)) {
      uint32_t actor = lj_thr_actor_current();
      expected = lj_state_owner_pack(tid, actor);
      if (actor == 0 || lj_state_owner_word_acq(L) != expected ||
	  !state_release_cold_exact(g, L, expected))
	abort();
      return;
    }
  } else if (!state_current_protocol_owner(L, tid, &tg, &expected)) {
    abort();
  }
  if (!state_release_exact(L, tg, expected))
    abort();
}

uint32_t lj_thr_cpucount(void)
{
#if LJ_TARGET_WINDOWS
  SYSTEM_INFO si;
  GetSystemInfo(&si);
  return si.dwNumberOfProcessors ? (uint32_t)si.dwNumberOfProcessors : 1u;
#else
  long n = sysconf(_SC_NPROCESSORS_ONLN);
  return n > 0 ? (uint32_t)n : 1u;
#endif
}

void lj_thr_fence(void)
{
  la_fence_seq();  /* 09 section 9.1 threading.fence memory edge. */
}

void lj_thr_sched_yield(void)
{
#if LJ_TARGET_WINDOWS
  if (!SwitchToThread())
    Sleep(0);
#else
  (void)sched_yield();
#endif
}

uint32_t lj_thr_yield(lua_State *L)
{
  TGState *tg = L ? L2TG(L) : lj_thr_tls_get();
  uint32_t actions = 0;
  if (tg)
    lj_native_enter(tg);
  lj_thr_sched_yield();
  if (L) {
    actions = lj_native_leave(L);
  } else if (tg) {
    actions = lj_native_leave_tg(tg);
  }
  return actions;
}

uint32_t lj_thr_retry_yield(lua_State *L)
{
  uint32_t i;
  for (i = 0; i < 64; i++)
    la_cpu_pause();
  return lj_thr_yield(L);
}

uint32_t lj_thr_sleep_ns(lua_State *L, int64_t ns)
{
  TGState *tg = L ? L2TG(L) : lj_thr_tls_get();
  uint32_t actions = 0;
  if (tg)
    lj_native_enter(tg);  /* 09 section 9.1 sleep is a native region. */
  if (ns > 0) {
#if LJ_TARGET_WINDOWS
    uint64_t ms = ((uint64_t)ns + 999999u) / 1000000u;
    if (ms == 0)
      ms = 1;
    Sleep(ms >= INFINITE ? INFINITE - 1u : (DWORD)ms);
#else
    struct timespec req;
    req.tv_sec = (time_t)(ns / 1000000000ll);
    req.tv_nsec = (long)(ns % 1000000000ll);
    while (nanosleep(&req, &req) != 0 && errno == EINTR)
      ;
#endif
  }
  if (L) {
    actions = lj_native_leave(L);
  } else if (tg) {
    actions = lj_native_leave_tg(tg);  /* TG-private owner poll, no Lua stack. */
  }
  return actions;
}
