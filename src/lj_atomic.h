/*
** lj_atomic.h — atomics layer for LuaJIT-MT.
**
** Conventions:
**  - operates on PLAIN types (uint8_t/uint32_t/uint64_t/void*), not
**    _Atomic, so struct layouts stay identical to upstream;
**  - suffix = memory order: _rlx relaxed, _acq acquire, _rel release,
**    _seq seq_cst;
**  - document the publication or lifetime invariant at the call site.
**    See lj_mtfields.md for shared field ownership and ordering.
*/
#ifndef _LJ_ATOMIC_H
#define _LJ_ATOMIC_H

#include <stdint.h>
#include <stddef.h>

#if !defined(__GNUC__) && !defined(__clang__)
#error "lj_atomic.h requires GCC or Clang __atomic builtins"
#endif

#define LA_INLINE static inline __attribute__((always_inline))

/* ---- loads ---------------------------------------------------------- */
LA_INLINE uint8_t  la_load8_rlx (const uint8_t  *p){return __atomic_load_n(p,__ATOMIC_RELAXED);}
LA_INLINE uint32_t la_load32_rlx(const uint32_t *p){return __atomic_load_n(p,__ATOMIC_RELAXED);}
LA_INLINE uint64_t la_load64_rlx(const uint64_t *p){return __atomic_load_n(p,__ATOMIC_RELAXED);}
LA_INLINE uintptr_t la_loaduptr_rlx(const uintptr_t *p){return __atomic_load_n(p,__ATOMIC_RELAXED);}
LA_INLINE uint8_t  la_load8_acq (const uint8_t  *p){return __atomic_load_n(p,__ATOMIC_ACQUIRE);}
LA_INLINE uint16_t la_load16_acq(const uint16_t *p){return __atomic_load_n(p,__ATOMIC_ACQUIRE);}
LA_INLINE uint32_t la_load32_acq(const uint32_t *p){return __atomic_load_n(p,__ATOMIC_ACQUIRE);}
LA_INLINE uint64_t la_load64_acq(const uint64_t *p){return __atomic_load_n(p,__ATOMIC_ACQUIRE);}
LA_INLINE uintptr_t la_loaduptr_acq(const uintptr_t *p){return __atomic_load_n(p,__ATOMIC_ACQUIRE);}
LA_INLINE void    *la_loadptr_rlx(void *const *p) {return __atomic_load_n((void *const *)p,__ATOMIC_RELAXED);}
LA_INLINE void    *la_loadptr_acq(void *const *p) {return __atomic_load_n((void *const *)p,__ATOMIC_ACQUIRE);}
#define la_loadfunc_acq(p) __atomic_load_n((p),__ATOMIC_ACQUIRE)

/* ---- stores --------------------------------------------------------- */
LA_INLINE void la_store8_rlx (uint8_t  *p,uint8_t  v){__atomic_store_n(p,v,__ATOMIC_RELAXED);}
LA_INLINE void la_store8_rel (uint8_t  *p,uint8_t  v){__atomic_store_n(p,v,__ATOMIC_RELEASE);}
LA_INLINE void la_store32_rlx(uint32_t *p,uint32_t v){__atomic_store_n(p,v,__ATOMIC_RELAXED);}
LA_INLINE void la_store32_rel(uint32_t *p,uint32_t v){__atomic_store_n(p,v,__ATOMIC_RELEASE);}
LA_INLINE void la_store64_rlx(uint64_t *p,uint64_t v){__atomic_store_n(p,v,__ATOMIC_RELAXED);}
LA_INLINE void la_storeuptr_rlx(uintptr_t *p,uintptr_t v){__atomic_store_n(p,v,__ATOMIC_RELAXED);}
LA_INLINE void la_store64_rel(uint64_t *p,uint64_t v){__atomic_store_n(p,v,__ATOMIC_RELEASE);}
LA_INLINE void la_storeuptr_rel(uintptr_t *p,uintptr_t v){__atomic_store_n(p,v,__ATOMIC_RELEASE);}
LA_INLINE void la_store16_rel(uint16_t *p,uint16_t v){__atomic_store_n(p,v,__ATOMIC_RELEASE);}
LA_INLINE void la_storeptr_rlx(void **p,void *v){__atomic_store_n(p,v,__ATOMIC_RELAXED);}
LA_INLINE void la_storeptr_rel(void **p,void *v){__atomic_store_n(p,v,__ATOMIC_RELEASE);}
#define la_storefunc_rel(p,v) __atomic_store_n((p),(v),__ATOMIC_RELEASE)

/* ---- CAS (strong; returns 1 on success; *exp updated on failure) ---- */
LA_INLINE int la_cas32(uint32_t *p,uint32_t *exp,uint32_t des,int mo_s,int mo_f)
{return __atomic_compare_exchange_n(p,exp,des,0,mo_s,mo_f);}
LA_INLINE int la_cas8(uint8_t *p,uint8_t *exp,uint8_t des,int mo_s,int mo_f)
{return __atomic_compare_exchange_n(p,exp,des,0,mo_s,mo_f);}
LA_INLINE int la_cas16(uint16_t *p,uint16_t *exp,uint16_t des,int mo_s,int mo_f)
{return __atomic_compare_exchange_n(p,exp,des,0,mo_s,mo_f);}
LA_INLINE int la_cas64(uint64_t *p,uint64_t *exp,uint64_t des,int mo_s,int mo_f)
{return __atomic_compare_exchange_n(p,exp,des,0,mo_s,mo_f);}
LA_INLINE int la_casuptr(uintptr_t *p,uintptr_t *exp,uintptr_t des,int mo_s,int mo_f)
{return __atomic_compare_exchange_n(p,exp,des,0,mo_s,mo_f);}
LA_INLINE int la_casptr(void **p,void **exp,void *des,int mo_s,int mo_f)
{return __atomic_compare_exchange_n(p,exp,des,0,mo_s,mo_f);}
/* convenience orders */
#define LA_RLX __ATOMIC_RELAXED
#define LA_ACQ __ATOMIC_ACQUIRE
#define LA_REL __ATOMIC_RELEASE
#define LA_ACQ_REL __ATOMIC_ACQ_REL
#define LA_SEQ __ATOMIC_SEQ_CST

/* 128-bit CAS for tagged pointers (Treiber stacks, 04 §4.5).
** x86-64: cmpxchg16b (compile with -mcx16). ARM64: LSE casp or LL/SC pair.
** Represented as a 16-byte aligned struct to avoid __int128 strict-alias
** pitfalls in user code. Apple AArch64 keeps the builtin operand typed as this
** struct; the generic fallback below packs through unsigned __int128. */
typedef struct la_u128 { uint64_t lo, hi; } __attribute__((aligned(16))) la_u128;

#if defined(__x86_64__)
#define LA_HAS_LOCKFREE_CAS128 1
#define LA_USE_SPLIT128_SNAPSHOT 1
#elif defined(__aarch64__) && defined(__APPLE__)
#define LA_HAS_LOCKFREE_CAS128 1
#define LA_USE_SPLIT128_SNAPSHOT 0
/* The supported Apple AArch64 compiler/target contract must inline CASP (or an
** equivalent lock-free sequence).  Fail at compile time instead of accepting
** an outlined helper which may hide a lock.  Mach-O artifact tests separately
** enforce the expected lowering and absence of undefined atomic helpers. */
typedef char la_assert_cas128_always_lock_free[
  __atomic_always_lock_free(16, 0) ? 1 : -1];
#else
#define LA_HAS_LOCKFREE_CAS128 0
#define LA_USE_SPLIT128_SNAPSHOT 0
#endif

#if defined(__SANITIZE_THREAD__)
#define LA_THREAD_SANITIZER 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define LA_THREAD_SANITIZER 1
#endif
#endif

LA_INLINE int la_cas128(la_u128 *p, la_u128 *exp, la_u128 des)
{
#if defined(__x86_64__) && defined(__linux__) && defined(LA_THREAD_SANITIZER)
  /* TSan cannot observe synchronization in inline assembly. Use its
  ** instrumented 16-byte CAS so the actual comparison, success publication
  ** and failed acquire all participate in the race detector's history. */
  return __atomic_compare_exchange(p, exp, &des, 0, LA_ACQ_REL, LA_ACQ);
#elif defined(__x86_64__)
  /* GCC ≥7 may route the 16-byte builtin through libatomic even with -mcx16
  ** (PR80878). Clang 19.1 may also miscompile its builtin when ASan inlines it
  ** by reusing the desired-low register as the memory base. The lockless fast
  ** path wants the real instruction on every supported x86-64 compiler. */
  uint8_t ok;
  __asm__ __volatile__("lock cmpxchg16b %1"
                       : "=@ccz"(ok), "+m"(*p), "+a"(exp->lo), "+d"(exp->hi)
                       : "b"(des.lo), "c"(des.hi)
                       : "memory");
  return (int)ok;
#elif defined(__aarch64__) && defined(__APPLE__)
  /* Apple Clang lowers the generic aligned-struct builtin to CASPAL on LSE
  ** CPUs and to an inline LDXP/STXP loop for a generic ARMv8 target.  Keeping
  ** the operand typed as la_u128 avoids an aliasing cast through __int128. */
  return __atomic_compare_exchange(p, exp, &des, 0,
                                   __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
#else
  __extension__ typedef unsigned __int128 u128;
  u128 e = ((u128)exp->hi << 64) | exp->lo;
  u128 d = ((u128)des.hi << 64) | des.lo;
  int ok = __atomic_compare_exchange_n((u128 *)p, &e, d, 0,
                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
  if (!ok) { exp->lo = (uint64_t)e; exp->hi = (uint64_t)(e >> 64); }
  return ok;
#endif
}

/* Exact acquire snapshot using the same lock-free 128-bit authority.  A zero
** comparison necessarily fails for every non-zero value and returns the
** observed pair.  For the canonical zero value it writes the same value. */
LA_INLINE la_u128 la_load128_acq(const la_u128 *p)
{
  la_u128 observed, zero;
  observed.lo = observed.hi = 0;
  zero = observed;
  (void)la_cas128((la_u128 *)(void *)p, &observed, zero);
  return observed;
}

/* ---- fetch ops ------------------------------------------------------ */
LA_INLINE uint32_t la_add32_rlx(uint32_t *p,uint32_t v){return __atomic_fetch_add(p,v,__ATOMIC_RELAXED);}
LA_INLINE uint32_t la_add32_acqrel(uint32_t *p,uint32_t v){return __atomic_fetch_add(p,v,__ATOMIC_ACQ_REL);}
LA_INLINE uint64_t la_add64_rlx(uint64_t *p,uint64_t v){return __atomic_fetch_add(p,v,__ATOMIC_RELAXED);}
LA_INLINE uint64_t la_add64_acqrel(uint64_t *p,uint64_t v){return __atomic_fetch_add(p,v,__ATOMIC_ACQ_REL);}
LA_INLINE uint32_t la_sub32_rlx(uint32_t *p,uint32_t v){return __atomic_fetch_sub(p,v,__ATOMIC_RELAXED);}
LA_INLINE uint64_t la_sub64_rlx(uint64_t *p,uint64_t v){return __atomic_fetch_sub(p,v,__ATOMIC_RELAXED);}
LA_INLINE uint32_t la_sub32_acqrel(uint32_t *p,uint32_t v){return __atomic_fetch_sub(p,v,__ATOMIC_ACQ_REL);}
LA_INLINE uint32_t la_and32_rel(uint32_t *p,uint32_t v){return __atomic_fetch_and(p,v,__ATOMIC_RELEASE);}
LA_INLINE uint32_t la_and32_acqrel(uint32_t *p,uint32_t v){return __atomic_fetch_and(p,v,__ATOMIC_ACQ_REL);}
LA_INLINE uint32_t la_or32_acqrel(uint32_t *p,uint32_t v){return __atomic_fetch_or(p,v,__ATOMIC_ACQ_REL);}
LA_INLINE uint64_t la_sub64_acqrel(uint64_t *p,uint64_t v){return __atomic_fetch_sub(p,v,__ATOMIC_ACQ_REL);}
LA_INLINE uint8_t  la_or8_rlx (uint8_t  *p,uint8_t  v){return __atomic_fetch_or(p,v,__ATOMIC_RELAXED);}
LA_INLINE uint8_t  la_and8_rlx(uint8_t  *p,uint8_t  v){return __atomic_fetch_and(p,v,__ATOMIC_RELAXED);}
LA_INLINE uint8_t  la_or8_acqrel(uint8_t *p,uint8_t v){return __atomic_fetch_or(p,v,__ATOMIC_ACQ_REL);}
LA_INLINE uint8_t  la_and8_acqrel(uint8_t *p,uint8_t v){return __atomic_fetch_and(p,v,__ATOMIC_ACQ_REL);}
LA_INLINE uint64_t la_or64_rlx(uint64_t *p,uint64_t v){return __atomic_fetch_or(p,v,__ATOMIC_RELAXED);}
LA_INLINE uint64_t la_and64_rlx(uint64_t *p,uint64_t v){return __atomic_fetch_and(p,v,__ATOMIC_RELAXED);}
LA_INLINE uint64_t la_or64_acqrel(uint64_t *p,uint64_t v){return __atomic_fetch_or(p,v,__ATOMIC_ACQ_REL);}
LA_INLINE uint64_t la_and64_acqrel(uint64_t *p,uint64_t v){return __atomic_fetch_and(p,v,__ATOMIC_ACQ_REL);}
LA_INLINE uint8_t  la_xchg8_acqrel(uint8_t *p,uint8_t v){return __atomic_exchange_n(p,v,__ATOMIC_ACQ_REL);}
LA_INLINE uint32_t la_xchg32_acqrel(uint32_t *p,uint32_t v){return __atomic_exchange_n(p,v,__ATOMIC_ACQ_REL);}
LA_INLINE uint64_t la_xchg64_acqrel(uint64_t *p,uint64_t v){return __atomic_exchange_n(p,v,__ATOMIC_ACQ_REL);}
LA_INLINE void    *la_xchgptr_acqrel(void **p,void *v){return __atomic_exchange_n(p,v,__ATOMIC_ACQ_REL);}
#define la_xchgfunc_acqrel(p,v) __atomic_exchange_n((p),(v),__ATOMIC_ACQ_REL)

/* Test-and-set one bit in a 64-bit word; returns previous bit value.
** The mark-bitmap primitive (05 §5.6.1): relaxed is sufficient because
** mark publication is ordered by the grey-push release / steal acquire. */
LA_INLINE int la_bit_test_and_set64(uint64_t *word, unsigned bit)
{
  uint64_t m = 1ull << (bit & 63);
  return (__atomic_fetch_or(word, m, __ATOMIC_RELAXED) & m) != 0;
}

/* ---- fences --------------------------------------------------------- */
LA_INLINE void la_fence_acq(void){__atomic_thread_fence(__ATOMIC_ACQUIRE);}
LA_INLINE void la_fence_rel(void){__atomic_thread_fence(__ATOMIC_RELEASE);}
LA_INLINE void la_fence_seq(void){__atomic_thread_fence(__ATOMIC_SEQ_CST);}

/* ---- cpu pause ------------------------------------------------------ */
LA_INLINE void la_cpu_pause(void)
{
#if defined(__x86_64__) || defined(__i386__)
  __builtin_ia32_pause();
#elif defined(__aarch64__)
  __asm__ __volatile__("yield" ::: "memory");
#else
  __asm__ __volatile__("" ::: "memory");
#endif
}

/* ---- futex + membarrier (Linux) ------------------------------------- */
#if defined(__linux__)
#define LA_HAS_FUTEX 1
#include <unistd.h>
#include <sys/syscall.h>
#include <linux/futex.h>
#include <time.h>
#include <errno.h>

/* Wait while *p == val. ns<0: infinite. Returns 0 woken/changed,
** -1 with errno on error (ETIMEDOUT/EINTR are normal). */
LA_INLINE int la_futex_wait(uint32_t *p, uint32_t val, int64_t ns)
{
  struct timespec ts, *tp = 0;
  if (ns >= 0) { ts.tv_sec = ns/1000000000; ts.tv_nsec = ns%1000000000; tp=&ts; }
  return (int)syscall(SYS_futex, p, FUTEX_WAIT_PRIVATE, val, tp, 0, 0);
}
LA_INLINE int la_futex_wake(uint32_t *p, int n)
{
  return (int)syscall(SYS_futex, p, FUTEX_WAKE_PRIVATE, n, 0, 0, 0);
}

#ifndef MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE
#define MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE (1<<5)
#define MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE (1<<6)
#endif
#ifndef SYS_membarrier
#define SYS_membarrier 324  /* x86-64; aarch64=283 — guarded below */
#endif
LA_INLINE int la_membarrier_register_synccore(void)
{
  return (int)syscall(SYS_membarrier,
                      MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE, 0, 0);
}
/* Cross-core code-publication barrier (08 §8.5 step 3). Returns 0 ok. */
LA_INLINE int la_membarrier_synccore(void)
{
  return (int)syscall(SYS_membarrier,
                      MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE, 0, 0);
}
#endif /* __linux__ */

/* ---- futex-style waits (Darwin) -------------------------------------- */
#if defined(__APPLE__) && defined(__MACH__)
#define LA_HAS_FUTEX 1
#include <errno.h>
#include <limits.h>

extern int __ulock_wait(uint32_t op, void *addr, uint64_t value,
			uint32_t timeout_us);
extern int __ulock_wake(uint32_t op, void *addr, uint64_t wake_value);

#ifndef UL_COMPARE_AND_WAIT
#define UL_COMPARE_AND_WAIT 1
#endif
#ifndef ULF_WAKE_ALL
#define ULF_WAKE_ALL 0x00000100
#endif

LA_INLINE uint32_t la_timeout_ns_to_darwin_us(int64_t ns)
{
  uint64_t us;
  if (ns < 0)
    return 0;  /* Darwin ulock timeout 0 means no timeout. */
  us = ((uint64_t)ns + 999u) / 1000u;
  if (us == 0)
    us = 1;
  return us > UINT_MAX ? UINT_MAX : (uint32_t)us;
}

/* Wait while *p == val. ns<0: infinite. Returns 0 woken/changed,
** -1 with errno on error (ETIMEDOUT/EINTR/EWOULDBLOCK are normal). */
LA_INLINE int la_futex_wait(uint32_t *p, uint32_t val, int64_t ns)
{
  return __ulock_wait(UL_COMPARE_AND_WAIT, p, (uint64_t)val,
		      la_timeout_ns_to_darwin_us(ns));
}

LA_INLINE int la_futex_wake(uint32_t *p, int n)
{
  uint32_t op;
  if (n <= 0)
    return 0;
  op = UL_COMPARE_AND_WAIT;
  if (n != 1)
    op |= ULF_WAKE_ALL;
  return __ulock_wake(op, p, 0);
}
#endif /* __APPLE__ && __MACH__ */

/* ---- futex-style waits (Windows) ------------------------------------- */
#if defined(_WIN32)
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0602
#elif _WIN32_WINNT < 0x0602
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0602
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <errno.h>

#define LA_HAS_FUTEX 1

LA_INLINE DWORD la_timeout_ns_to_windows_ms(int64_t ns)
{
  uint64_t ms;
  if (ns < 0)
    return INFINITE;
  ms = ((uint64_t)ns + 999999u) / 1000000u;
  if (ms == 0)
    ms = 1;
  return ms >= INFINITE ? INFINITE - 1u : (DWORD)ms;
}

/* Wait while *p == val. ns<0: infinite. Returns 0 woken/changed,
** -1 with errno on error (ETIMEDOUT is normal). */
LA_INLINE int la_futex_wait(uint32_t *p, uint32_t val, int64_t ns)
{
  if (WaitOnAddress((volatile VOID *)p, &val, sizeof(val),
		    la_timeout_ns_to_windows_ms(ns)))
    return 0;
  switch (GetLastError()) {
  case ERROR_TIMEOUT: errno = ETIMEDOUT; break;
  case ERROR_INVALID_ADDRESS: errno = EINVAL; break;
  default: errno = EAGAIN; break;
  }
  return -1;
}

LA_INLINE int la_futex_wake(uint32_t *p, int n)
{
  if (n == 1)
    WakeByAddressSingle((PVOID)p);
  else if (n > 1)
    WakeByAddressAll((PVOID)p);
  return 0;
}
#endif /* _WIN32 */

/* Keep the futex address and its full expected value intact. A waiter
** registers before its last check and stays counted across the syscall,
** including same-value wakes, timeouts and rearming. The zero-add after
** publishing the new value pairs with registration in modification order.
** Either the notifier sees a waiter or the registering thread acquires
** the publication before checking the word. Two plain loads after stores
** could miss each other. */
LA_INLINE void la_futex_wait_counted(uint32_t *p, uint32_t *waiters,
                                     uint32_t val, int64_t ns)
{
  (void)la_add32_acqrel(waiters, 1);
  if (la_load32_acq(p) == val)
    la_futex_wait(p, val, ns);
  (void)la_sub32_acqrel(waiters, 1);
}

LA_INLINE void la_futex_wake_counted(uint32_t *p, uint32_t *waiters, int n)
{
  if (la_add32_acqrel(waiters, 0) != 0)
    la_futex_wake(p, n);
}

/* A 64-bit owner can carry two identities and cannot double as a futex.
** Its waiters arm one odd generation in lj_thr_wait_owner. Call this
** after replacing the exact owner, while the signal word is still live.
** A new owner may already be present. All waiters recheck ownership. */
LA_INLINE void la_owner_notify(uint32_t *signal)
{
  uint32_t seq = la_load32_acq(signal);
  if ((seq & 1u) && la_cas32(signal, &seq, seq + 1u, LA_ACQ_REL, LA_ACQ))
    (void)la_futex_wake(signal, 0x7fffffff);
}

/* One waitable lock protocol for operations that require exclusive
** ownership. A failed try never parks. Before sleeping a contender changes
** HELD to CONTENDED, or finds that another waiter already did so. A release
** either wins before registration or sees the sticky marker and wakes all
** registered waiters. A timeout must never clear another waiter's marker.
** All waiters retry acquisition, including after a same-value wake.
** See doc/lockless.md for the operations that need this exclusion. */
enum { LA_LOCK_FREE, LA_LOCK_HELD, LA_LOCK_CONTENDED };

LA_INLINE int la_lock_try(uint32_t *word)
{
  uint32_t freeword = LA_LOCK_FREE;
  return la_cas32(word, &freeword, LA_LOCK_HELD, LA_ACQ_REL, LA_ACQ);
}

LA_INLINE int la_lock_prepare_wait(uint32_t *word)
{
  uint32_t held = LA_LOCK_HELD;
  return la_cas32(word, &held, LA_LOCK_CONTENDED, LA_ACQ_REL, LA_ACQ) ||
         held == LA_LOCK_CONTENDED;
}

/* For callers already outside the VM. Lua owners use lj_thr_lock_wait. */
LA_INLINE void la_lock_wait(uint32_t *word, int64_t timeout_ns)
{
  if (la_lock_prepare_wait(word))
    (void)la_futex_wait(word, LA_LOCK_CONTENDED, timeout_ns);
}

LA_INLINE int la_lock_release(uint32_t *word)
{
  uint32_t old = la_xchg32_acqrel(word, LA_LOCK_FREE);
  if (old == LA_LOCK_CONTENDED)
    (void)la_futex_wake(word, 0x7fffffff);
  return old != LA_LOCK_FREE;
}

/* ---- compile-time checks ------------------------------------------- */
typedef char la_assert_ptr8[sizeof(void *) == 8 ? 1 : -1];
/* x86-64: build with -mcx16 so la_cas128 lowers to cmpxchg16b; without it
** the builtin routes through libatomic, which uses a lock. The required
** observable result is the cmpxchg16b instruction in generated code/artifacts;
** this comment documents why the flag is part of the x86-64 build contract. */
/* Apple AArch64: the compile-time assertion above and target artifact tests
** require an inline lock-free 16-byte compare/exchange. */

#endif /* _LJ_ATOMIC_H */
