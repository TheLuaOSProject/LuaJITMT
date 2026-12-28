# Synchronization review for Linux x86-64

This review covers the shared-heap runtime, including C entry points and
compiled traces. The runtime still has blocking paths. A single atomic
instruction, a successful stress test or the absence of a pthread mutex
does not prove lock freedom.

The useful test for each path is to stop one participant indefinitely.
Can another caller complete the same operation on the same object?
Can it run unrelated Lua code? Can it reclaim memory? These answers often
differ. A successful CAS by a rival shows progress. Retrying until a
particular thread clears a flag is a wait, even if it only calls
`lj_thr_retry_yield`.

## Shared mechanisms

* **Publication and reclamation.** Publish initialized values and immutable
  records with release operations. Readers acquire the publication and
  protect the body with its existing root, epoch or lease. A retired pointer
  needs a lifetime guarantee even if the pointer load was atomic.
* **Native roots.** A spawn, result handoff or table resize retains the
  source through publication and applies the typed GC barrier to the new
  root. An active collection can mark or revisit it and SWEEP can rescue
  it. The publisher need not take phase ownership or ask other threads
  to return to IDLE. A suspended owner can still delay phase completion.
* **Exclusive ownership.** `la_lock_try` in `src/lj_atomic.h` claims one
  32-bit word. A loser can leave immediately. A caller that must wait marks
  the same word contended before sleeping. `la_lock_release` wakes all only
  if it observes that marker. A timeout never removes another waiter's
  registration. This is a sleeping mutex with no FIFO guarantee.
* **Owners with an identity.** A state claim records a thread and actor.
  The compiler records a token and callback reservation. These must change
  as complete 64-bit pairs. `lj_thr_wait_owner` arms a separate generation
  and confirms the same pair before parking. `la_owner_notify` consumes
  the registration on release. A stack scanner can lose the right to
  access the state on release, so waiters on its temporary claim yield
  and recheck instead. Hot recording reads the owner pair first and only
  attempts its ownership CAS on zero.
* **Notifications.** `lj_thr_wait_u32` in `src/lj_thr.c` parks on an exact
  32-bit value. It publishes the caller as native so GC can still scan its
  roots and returns pending safepoint actions. The caller keeps the word
  alive and rechecks its predicate after every return. Use
  `lj_thr_lock_wait` for the exclusive word. Low-level waits are also
  needed before thread registration, during native teardown and inside the
  handshake implementation itself. Entering the VM there could recurse.
* **Stopping an owner.** A Lua call that can block on another worker must
  first release any detachable recorder that worker could need. Check for
  shutdown after returning from native code. Avoid throwing while a
  partial resize, a stack claim or teardown still needs cleanup.

The lock word is for a single exclusive owner with no identity. Other
words carry information the consumer needs, including a module completion
epoch, a parser generation and pending handshake actions. The OS wait
primitive is shared. Combining these predicates would make unrelated
operations contend or let a stale wake authorize a new operation.

## Data and execution paths

| Path | What another thread can do | Remaining dependency |
| --- | --- | --- |
| Buffered channels, `lj_chan.c` | A 16-byte CAS publishes or removes the value and sequence together. Either side can advance lagging cursors and finish a close. | A full or empty queue can park by API contract. An unbuffered send needs a receiver. Returning a collectable value also needs a GC lease and a rooted destination. |
| Completed joins, `lib_threading.c` | The worker publishes one immutable tuple. Readers can finish with another joiner or a GC scanner stopped on the child stack. | Waiting for completion is explicit. One joiner reaps the native thread and removes the live root. The handle keeps results alive until collection. |
| FFI metadata, `lj_ctype.c`, `lj_cdata.c` | Readers of committed types can use the parser's saved layout. Mutators can finish a published resize of a metatype table or function-pointer miscmap. `ffi.typeinfo` reports a provisional ID as absent. Callback blacklist insertions probe past CAS winners. A competing cdata finalizer publisher can adopt the winning registration. | A layout version change can require a retry. A registry reader can yield if GC refuses its lease. Operations that depend on declarations under construction can wait. |
| Tables, `lj_tab.c` | Atomic slot updates and helping on published resize descriptors let peers continue. Blocking metamethod lookups can finish a resize of their metatable. Read epochs protect old storage. Idle VM hits revalidate before exposing a result. | A private migration cursor or a GC store gate can delay access. A stalled reader can defer reclamation. |
| Strings, `lj_str.c` | Interners can race to publish one canonical identity. During a published expansion, exact directory pins let an interner copy its route and the publisher finish handoff while the GC2 registry is closed. A parked quarantine reader pins only its current bucket, so other buckets can finish reclamation. | A parked copier can delay generation handoff. Interning may retry an exclusive resize or wait for a lease on a quarantined string during sweep. An exact body lease or activity in the same quarantine bucket can defer reuse. |
| Lua stacks and coroutines, `lj_thr.c` | Independent states run concurrently. A conflicting public claim can return busy. | A stack has one execution owner. GC needs a stable stack or an acknowledged native snapshot. State handoff and teardown can wait. |
| JIT engine and options, `lj_dispatch.c`, `lj_trace.c` | Hot recording tries the recorder once and falls back to the VM. Options are snapshotted for compilation. Engine changes, hotcount resets and re-enabling a prototype bypass the recorder. Flushing or disabling a single prototype with no compiled or publishing root can also bypass it. A numeric flush can finish on a retained observation of a vacant number. | A heap has one compiler scratch area. Live or publishing trace removal, recursive prototype controls, first shared admission and GC worker setup can wait for ownership. An empty trace selection normally skips the peer handshake. Retiring live code protects native users and their dependencies. |
| JIT trace reflection, `lib_jit.c` | Published instructions are immutable. `jit.util.tracemc` and the trace-specific `jit.util.traceexitstub` can read through SMR or retain the exact body and mcode while a recorder is stopped. | A read can return no result if the trace disappears or lifetime admission fails. A reader that has retained bytes can defer physical reclamation. |
| JIT exit pacing, `lj_gc.c` | Native exits and allocation checks consult the phase gate and debt before reading the TG registry. On Linux x64, an active current carrier suffices to schedule an exit. | The collector still needs the full active-TG census before reclaiming native state. |
| Collection, `lj_gc2.c`, `lj_safepoint.c` | Automatic assists can decline a busy worker and leave work due. Other owners can service a pending cycle. Native threads can be scanned where permitted. | Explicit collection and pool changes can park. A counted phase transition needs the required acknowledgements. An owner in a nonpolling region or a retained lifetime lease can delay completion. |
| GC pacing, `lj_gc.h`, `lj_api.c` | The automatic threshold, public STOP and temporary finalizer pause share one word. Changing the live thread count never saves or restores pacing. A finalizer clears only its own pause. The pause percentage and allocation limit publish together. Each assist derives its budget from the current step multiplier. | Sole-mutator physical reclamation can exclude a new attachment. Shutdown waits for attached threads and in-flight admissions before freeing the heap. |
| Allocation and retirement, `lj_arena.c`, `lj_tg.c` | Thread-local allocation, atomic bitmap transitions, sparse directory scans and batched thread retirement avoid one shared allocator lock. | Safe reuse needs readers to leave and active owners to pass a grace boundary. OS allocation, thread creation and deallocation have their own progress limits. |

The main thread can take over a dead allocator only while other mutators
and GC workers are absent. It tries metadata exclusion and checks existing
readers before touching owner-private lists. If admission fails the dead
allocator remains registered. During transfer, only incoming owned arenas
need their free runs rebuilt. The destination keeps its bins and private
bump interval. Suspending the transfer can still delay a new attachment.

Execution ownership of a Lua state is independent of the allocator that
supplied its stack. The parent can allocate the initial stack before
starting a worker. Only the worker installs its arguments and grows that
stack. Cross-owner growth allocates from the current thread and returns
the old block through the original arena's remote free path. No worker
consumes a different allocator's private bump or bin state.

Debug access claims the target frame. A sibling closure can still change
a captured value. `debug.getlocal` leases that value until it reaches the
caller's stack. On a failed read it drops its claim before waiting and
resolves the level again. The C API keeps its target claimed while growing
the result stack, locates the local by offset after growth, and restores
the suspended state before propagating an error to the caller.
Both local setters publish the exact stored value while the frame is
claimed. They can change a captured local without the recorder once
shared x64 traces reload closed cells. Earlier code may have folded
the value and still needs invalidation.

Hash insertion reserves capacity in one generation. A stopped writer can
leave a debit or a nil-valued key there. A resize can retire the generation
and recover capacity while the writer is stopped. Collectable stores retain
their root payload before trying the GC gate. Concurrent stores can reopen
that gate to pending by CAS. A held weak-write token can still defer GC
closure while other writers continue.

Default bounds for `table.concat`, `table.sort`, `unpack` and `rawlen` use
rooted raw length. The checked library frame retains a colocated array, so
its raw length can be computed directly while the inline size and nil hash
root still match. Other layouts use the rooted path that can finish a
published resize. `table.maxn` scans a retained array/hash pair and retries
after a structural change. Both paths drop their vector retention before an
L-aware wait on a private copy. Compound library operations read and write
individual slots in order.

The parser and bytecode loader normalize local captures before the prototype
can execute. Lua closures share a closed heap cell with the owner frame,
including while that frame is live during the first secondary admission.
First admission still retires traces compiled before the shared-runtime
guards were active.

## Operations that deliberately serialize

| Operation | Reason | Implementation |
| --- | --- | --- |
| Lua mutex | The caller requests exclusion across several Lua operations. | `threading_mutex_lock` parks only on contention. `trylock` never waits. |
| Table resize without a descriptor | Before the first shared admission or when descriptor IDs run out, the fallback copy has private replacement storage and a cursor that peers cannot advance. | Resize and rehash sizing reject retiring roots in one attempt, then drop their reservations and read epoch before parking on the table's owner word. Release wakes waiters and timed returns allow safepoint checks. Published descriptors still use helping. |
| Module loading | A loader can run arbitrary Lua and native side effects. A second loader for the same name must observe the first result or failure. | `package_claim_wait` checks a per-name claim and sleeps on a completion epoch. Recursive require observes the owner. |
| FFI declaration changes | A full parse can complete a tag in place. Two concurrent writers could overwrite each other's rollback records. | `lj_ctype_parse_lock` claims an odd generation. Unlock publishes the next even generation and wakes registered readers and writers. |
| Locale | libc owns a process-wide locale and may reuse the returned string. Heap registration, checking for active participants, mutation and copying the result must agree. | `lib_os.c` uses a process lock and a temporary writer flag observed by entrants. The lock is released before handing a Lua string to the caller. |
| Profiling and optional GDB JIT support | Signal and timer state and the debugger descriptor are process resources. Stopping a session must respect callbacks and descriptor lifetimes. | `lj_profile.c` waits on lifecycle changes and active callbacks. `lj_gdbjit.c` uses try-only live updates. Teardown waits to unregister surviving entries. |
| Worker startup and completion | Stack setup can fail. A fresh shutdown request must let the parent cancel startup before the child runs user code. | In `lib_threading.c` the worker publishes READY. The parent changes it to RUNNING and returns immediately, even if the child stops there. Cancellation can win before or after READY. The same state word wakes the parent on setup failure and all joiners on DONE. Timed waits let owners service safepoints. |
| Shutdown and finalization | A closing heap cannot free storage reachable by a worker. A finalizer must run once and can call Lua. | `lib_threading.c` tracks entrants and live workers. GC2 and FFI retain finalizer records until the corresponding generation is finished. |

## Checking a change

Start with the field rules in [lj_mtfields.md](../src/lj_mtfields.md).
For each wait, document the protected resource, the actor that can wake
it and the exit path on timeout, shutdown or error. Prefer avoiding the
claim, publishing a complete value or helping an existing operation when
that preserves semantics. Keep the reason for necessary waiting next to
the code.

Use [the test launcher](../tests/README.md) in separate build directories.
Useful checks include the following.

* `tests/threading/t-chan-stress.c` stops participants between a slot
  commit and a cursor update.
* `tests/threading/t-thread-live-slots.c` removes the original stack
  values and holds the child scan claim through a repeated join.
* `tests/threading/t-threading-spawn-native.c` stops a released worker
  before its user call. The parent must return from spawn and observe a
  timed-out join. It also cancels startup on either side of READY.
  Repeated spawns must allow collection to complete in both GC modes,
  including when no background workers are configured.
* `tests/gc/t-gc2-worker-scheduler.c` covers release before registration,
  several sleepers and a timeout on the same word.
* `tests/gc/t-auto-control-peer-transitions.c` pauses a first attach or
  last detach while another thread changes automatic collection. It also
  checks that native startup storage alone cannot start a shared cycle
  while allocation debt is below the trigger. An explicit pressure request
  can still start collection at zero debt.
* `tests/gc/t-gc2-auto-mark-activation.c` crosses the shared trigger with
  bytecode allocations while a managed peer cannot acknowledge MARK.
* `tests/gc/t-gc2-pacing-controls.c` pauses a setter at publication and
  lets another owner complete its update. It checks the previous value,
  derived allocation limits, trace deadline and assist budget.
* `tests/table/t-tab-struct-owner.c` checks unrelated-table progress and
  that a resize loser drops its read epoch while the old array is still
  retiring. It covers Lua and FFI metamethod lookup while the resize
  initiator is stopped, shrinking a table without an old hash, and a key
  reservation that becomes visible late.
* `tests/bytecode/t-legacy-upvalue-entering.c` checks first foreign attach
  with live source captures and first spawn with stock v2 bytecode in both
  byte orders. `tests/vm/t-func-construction-anchor.c` checks closed-cell
  publication and rollback when closure allocation fails partway.
* `tests/jit/t-jit-token.c` and `tests/threading/t-safepoint-handshake.c`
  exercise a stopped recorder and owner-local dispatch repair.
* `tests/string/t-strtab-cas.c` exercises an intern miss while a copier and
  registry reclaimer are parked, and verifies that retired directory storage
  remains live during a parked publisher's handoff. It checks that a parked
  quarantine reader retains its bucket while an unrelated bucket finishes
  reclamation.
* `tests/jit/t-jit-stop-admission.c` stops a recorder before and after its
  first-root publication claim. It checks which disables can complete while
  that recorder is stopped and checks retirement when the claim has won.
* `tests/threading/t-lockless-progress-metrics.c` and the Linux CI
  sanitizer jobs check additional schedules. Also test with the JIT off.

Application code still needs synchronization for compound invariants.
For instance, a read, addition and write to one table field can lose an
update. Use a channel or an explicit Lua mutex when every increment must
be counted. FFI pointers and user-supplied native code require their own
lifetime and synchronization rules.
