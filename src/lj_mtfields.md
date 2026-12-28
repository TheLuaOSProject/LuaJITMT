# LuaJIT-MT Shared Field Classification

Use the accessors in `lj_atomic.h` for shared fields. Update this table when
introducing a shared field or changing its ownership or memory ordering.
See the [synchronization review](../doc/lockless.md) for blocking paths
and the reasons for retaining them.

| field | class | ordering |
|---|---|---|
| TValue in table array/hash, upvalue cell, registry, gcroot | shared slot | rlx (store: rlx; structural publish: rel) |
| GCupval.v / closed | live closed-cell identity | constructors set `v` to the embedded TValue and set `closed` before publishing a cell. Parent slots and closures retain the same cell. The embedded TValue remains mutable. |
| GCtab.array / node | RCU pointer | load acq / store rel or exact acq_rel CAS. Resize and rehash sample both roots and reject retiring vectors under a read epoch. A blocked resize contender drops its pins before waiting. |
| GCtab.arrayhdr / nodehdr (MRefs) | side-vector header | load acq / store rel; flags CAS acq_rel |
| GCtab.asize / hmask / acap | size/capacity mirrors | load acq / store rel; snapshot against array/node headers where needed |
| GCtab.freetop | hash free-cursor hint | load acq / store rel on GC64; correctness revalidates nodes or scans |
| GCtab.colo | colocated-array/advisory byte | load acq / store rel |
| GCtab.struct_control | array capacity and structural owner, or a tagged resize descriptor | full-width acquire reads and acq_rel CAS. A descriptor is helpable. For a private copy the Linux x64 futex compares the owner half. Releasing that owner publishes the replacement before waking peers. |
| GCtab.metatable, GCudata.metatable | shared ptr | rlx; publish rel |
| GCtab.nomm | advisory byte | load acq / store rel; construction masks and explicit clears only |
| GCtab.gc2_rescan_state | exact table-rescan aggregate membership | load acq; private construction store rlx; state transitions CAS acq_rel; terminal publication store rel only with exclusive ownership |
| GCobj.gch.gct | immutable after publish | plain read; written pre-publish |
| arena bitmaps (block/mark) | atomic bitset | fetch_or rlx; sweep owns exclusive |
| g->gc.threshold | low 62 bits hold the automatic threshold, bit 62 records STOP and bit 63 records a finalizer pause | public control and callback updates are acq_rel. Pacing uses a conditional CAS on the sampled unpaused word. Either high bit suppresses the ordinary unsigned allocation check. |
| g->gc2.pacing | high 32 bits preserve the public pause value, low 32 bits hold the bounded hard limit | setters exchange the pair. Collector estimates use a conditional CAS. The trigger is half the hard limit. A VM hard check needs only the low word. |
| g->gc2.hard_check_bytes | adaptive trace assist deadline in bytes | 64-bit acquire load and conditional advance. Pacing changes and allocation resets rearm from the current hard limit, retrying if it changed concurrently. |
| g->gc.stepmul | public step multiplier | acq_rel exchange. Each assist reads it once to compute the bounded work budget. |
| g->mt_live / mt_entering | secondary thread and admission counts | transfer the last thread's heap lifetime to an admission reservation before publishing the live decrement. The final admission decrement releases access to the heap. Neither count owns GC pacing. |
| g->gc2.phase_leader | low 32 bits hold the phase, high 32 bits hold the request tid or GCSCAN | C uses 64-bit acquire loads and acq_rel CAS. A request changes only (IDLE, 0) to (IDLE, tid). Helpers retain the tid through MARK startup. The VM reads the named halves at their generated offsets. |
| g->gc2.activation | veto-only typed phase mirror | stable acq snapshot; exact CX16 transitions; mismatch vetoes reclaim; no positive authority yet |
| g->gc2.tg_registry_head / LJTGRegistrySlot.next_all | stable shadow TG spine | head CAS acq_rel; next initialized before successful link and immutable thereafter; slots freed only after terminal legacy TG drain |
| g->gc2.tg_registry_incomplete / TG.registry_shadow_missed | sticky universe veto + exact per-body legacy-only marker | failure store rel; readers acq; universe bit never clears; future stable authority must reject an incomplete spine |
| LJTGRegistrySlot.token / body_value | shadow TG lifecycle + tagged body lease | exact CX16 lifecycle/lease CAS; tagged body exact-CAS; negative reclaim veto only while legacy raw-list/SMR gates remain positive authority |
| TG.registry_key | owner lifecycle key | owner-private before slot head release; immutable while attached; cleared only by the legacy reclaimer after RECLAIMING admission |
| TG.hs_request_epoch | last counted request | single epoch publisher stores release before counting. Rescans use acquire and skip consumed requests even before the ACK. |
| TG.poll / TG.reqmask | safepoint signal and actions | release stores, acquire loads and acq_rel exchange on consumption. A refused remote executor requeues its original request. |
| TabNodeHdr.flags | free-slot count and generation flags | acquire loads and exact acq_rel CAS. Shared insertion debits one free-slot credit before publishing a key. Retirement forbids new debits, and a rebuild counts the successor's own empty slots. |
| Node.key | write-once within a shared generation | publish the canonical key with a nil-to-key acq_rel CAS; readers acquire it and validate the generation. A nil value leaves the key semantically absent. |
| Node.next | chain link | CAS rel insert; load acq walk |
| strtab bucket head | chain link | CAS rel insert; load acq walk; bit0 = Harris mark, bit1 = secondary hash, bit2 = frozen |
| TG.strtab_active_hdr / TG.strtab_forward_hdr | exact source and destination directory pins | publish rel, fence seq, then validate the current directory; transfer writes active before clearing forward, and predicates load forward before active; retirement fences after the directory move and checks both pins |
| g->str.mask | compatibility mirror | bootstrap store rlx; resize publish rel; diagnostic readers acq |
| g->str.num | conservative string count | range fetch_add rlx; free/credit flush fetch_sub acq_rel; readers acq |
| g->str.id | string ID range allocator | range fetch_add rlx; gaps are allowed |
| g->str.second | secondary-hash table flag | store rel under table claim; readers acq |
| TG.strq_active_bucket | exact quarantine bucket metadata pin | store rel and fence seq before the first bucket load; clear rel after the last record access; reclaimer fences after unlink and scans acq before reuse; directory tiers persist until close |
| J->tracev / TraceVec.slot[i] | RCU vector + publish-once slots | vector store rel / load acq. Slot store rel after mcode sync / load acq. Under a contended recorder a numeric flush can linearize at a vacant or unpublished slot, or at a retained body that has already relinquished the number. It validates the directory generation and keeps the normal transaction for an inconclusive observation or a body that still owns the number. |
| J->L | recorder-token owner pointer | store rel / load acq; only unchanged token owner may restore or clear |
| J->activemcode | preowned active-mcode retirement records | CAS rel/acq; batch exchange at full flush; raw nodes marked from JIT roots |
| J->retiredmcode | retired mcode records | CAS rel/acq; retire epoch store rel; free after `LJ_FLUSH_EPOCHS` completed epochs |
| J->mcreserve_generation | token-owned exact mcode reservation ticket | plain monotonic generation under the recorder token; odd means one active reservation, even means none; reserve, abort/commit and current-area replacement advance it, and prepared commits require the exact odd generation |
| J->retiredtraces / GCtrace.retired_next | token-owned tagged retired trace bodies | head CAS/exchange acq_rel; embedded link rel/acq; free only under token + zero-reader gate after `LJ_FLUSH_EPOCHS` |
| GCtrace.retire_epoch | trace-entry retirement gate | token-owned CAS acq_rel of encoded epoch + 1; zero means live |
| GCtrace.native_pins | exact native-body admission + lease count | high `CLOSED` bit and low 31-bit count share one CAS acq_rel word; pin increments only while open under an independent body lease; retirement closes after the epoch LP and before slot disposition; final closed unpin publishes count zero before notifying reclaim and must not dereference the body afterward |
| GCtrace.mcode / szmcode / mcloop / exitstub on Linux x64 | immutable instruction ranges | publish with the trace slot after mcode sync. Side links and flushes write separate exit target slots. Reflection can hold full SMR or pair a body lease with an exact native pin. |
| J->trace_pin_release_seq / J->{trace,mcode}_reclaim_pin_seq | final native-unpin notification + token-owned scan memos | final closed unpin increments by CAS acq_rel; reclaimers load acq before scanning; memo fields are mutated only with recorder token + exact reclaimer gate and are authoritative only when both completed epoch and release sequence match |
| TG.ffi_native_seq | whole-stack generic FFI native-frame sequence | single owner publishes odd with release then a writer barrier before mutation; final even generation stores release; observers load the initial and final generation acquire and accept only the same even value; wrap poisons odd and fail-stops |
| TG.ffi_native_depth / TG.ffi_native_frame[] payload | production generic FFI native-frame stack and preallocated result roots | depth and every remotely sampled payload word use atomic release/acquire access; a coherent snapshot additionally requires the enclosing same-even `ffi_native_seq`; offsets are opaque until the certified stack scanner validates them; `result_root` is marked as an exact thread root in ACTIVE, every SUSPENDED continuation, and POSTCALL until odd-sequence cleanup clears it |
| g->gc2.ffi_native_scan_* | certified native-frame scanner telemetry | relaxed atomic increments; acquire stats snapshots; counters carry no root-scanning authority |
| GCtrace.unused_gc64 admission / unused1 lifecycle bits | trace metadata flags | `TRACE_ARM64_INT_LOOP_ADMITTED`, `TRACE_ARM64_INT_FORL_ADMITTED`, direction-specific NUM-FORL admission, or `TRACE_ARM64_TRUE_FUNCF_ADMITTED` is release-stored into the existing 32-bit GC64 field on the token-private trace only after root-specific semantic and post-RA validation, then becomes immutable before trace-slot release publication. Entry independently acquires and revalidates the complete admission word and common lifecycle byte; unknown admission bits reject. ARM64 loop entry selects exactly one loop/FORL bit from the consumed full JLOOP/JFORL word on both metadata passes; the word must still match its startins-derived op/A/D generation. JFORL reaches native code only from its taken post-update edge: INT uses mode 0, while NUM ascending/descending modes are separately certified and checked against the exact step-sign branch taken by the VM. The function bit admits only an exact fixed, non-vararg three-word literal-true root with `link=0`, `RETURN`, zero mcloop/spadjust/children/side links and spill-free post-RA IR. JFUNCF entry independently acquire-proves the live JFUNCF/KPRI-true/RET1 generation on both metadata views and the final admission check, publishes `TG.jit_base` only after that certificate, and transfers to mcode with the exact trace as the PAUTH discriminator. `TRACE_SCOPE_FLUSH_PENDING` and `TRACE_ENTRY_INVALIDATED` publish by byte CAS acq_rel and VM/C entry loads acq; invalidation gates entry only, while scoped pending authorizes dependency closure + `EXIT_TRACES` retirement; exittab ownership remains an independent relaxed bit |
| jit_State.flags / param | public JIT options | acquire loads, masked CAS on flags and release stores on individual parameters |
| jit_State.record_flags / record_param | private to the recorder token owner | copied once after the trace start event and used through code emission |
| main_tg.hotcount_reset_word | desired generation and 16-bit bucket value | one 64-bit acq_rel CAS, acquire load before x64 counter use |
| g->gc2.dispatchmode / hookmask / jit_phase_gate on Linux x64 | public dispatch, hook events and JIT admission | controllers publish the hotcount generation before enabling dispatch with a byte CAS. The interpreter samples the adjacent mode and hook bytes. Native polls include the low gate bit and exit on closure or a mismatch. |
| TG.dispatch_events on Linux x64 | installed engine and hook mask plus expected open gate | the TG owner or its certified native-park delegate publishes the masked word with release after rebuilding dispatch. Polls compare it with the public bits and the owner repairs stale dispatch. |
| TG.hotcount / hotcount_applied_word | owner or certified native park | plain bucket fills precede the release store of the sampled word. The next x64 comparison detects a newer reset. |
| g->vmevent_owner | VM-event callback owner TG id | one nonwaiting CAS acq_rel and exact-owner CAS release to zero |
| GCproto.flags | immutable prototype properties and closure count | the upper three bits count closures. Shared FNEW updates them by relaxed CAS. |
| GCproto.jit_control | 16-bit root anchor, JIT mode and first-root publication claim | Root updates retain JIT flags. On Linux x64 a cold disable and the first-root publisher race by acq_rel CAS on this word. The publisher completes mcode preparation and native sync first, claims the empty anchor, then replaces its claim with the exact root number after the trace slot is published. The claim and any live anchor force a controller to take the recorder token before proceeding. PROTO_ILOOP is a sticky hint so another enabler can finish restoring hot opcodes. Lazy patching rechecks NOJIT by an acq_rel update after the instruction CAS. |
| BCIns at patch sites | generation word | one 32-bit load acq snapshot; idempotent single-writer transitions store rel; competing semantic transitions use exact full-word CAS acq_rel (`bc_publish_cas`), with immutable prototype sidecars for stale JIT recovery |
| GCproto.jit_startins[i] | immutable original-bytecode recovery sidecar | zero at prototype construction; publish the complete original word rel before the first J* publication; load acq after observing J*; a nonzero slot may only be republished identically and lives with the prototype |
| GCtrace.exittab / GCtrace.exitstub | per-trace ARM64 exit routing owner | token-private heap table and immutable executable gate base publish with the trace body; root entry acquire-loads both in two equal metadata views and requires heap ownership; final body destruction release-clears both before freeing the exact `nsnap + (root != 0)` ARM64 slot vector |
| GCtrace.exittab[i] | authenticated retarget word | ARM64 ordinary targets store rel and gates load with `LDAR`; ARM64e stores preserve an IA-function pointer signed with the owning `global_State *`, and immutable gates execute `BRAA target,x22`; PAC is stripped only for identity/lifetime range checks. Reset and side unlink publish the shared `exitstub-4` fallback before child reclamation; no ARM64 retarget mutates published MAP_JIT instructions |
| L->thr_owner | logical thread and physical actor | one 64-bit acquire snapshot or acq_rel CAS |
| g->jit_owner_word | one recorder or a reservation while its callback runs | the token and reservation change together by acq_rel CAS. Try-only claimants read the complete pair and attempt that CAS only after observing zero. |
| L->owner_wait_seq, g->jit_owner_wait_seq | waiter generation for a 64-bit owner pair | arm even to odd with acq_rel CAS, then revalidate the full owner word with a same-value acq_rel CAS. The releasing owner consumes an odd generation and wakes all. A waiter can time out without disarming others. |
| LJMutex.state, g->gc2.worker_active, g->gc2.worker_control, os_locale_lock, gdbjit_lock | exclusive ownership | `la_lock_try` claims 0 to 1. A waiter marks 1 as 2. The releasing acq_rel exchange wakes all on 2. Both 1 and 2 have one owner. |
| os_locale_writer | first attach exclusion | the sole writer stores 1 under os_locale_lock and fences before checking heaps. Entrants publish their reservation, fence and wait for 0 with the same lock protocol. |
| LJChanSlot | queue position and payload | the full 128-bit word changes together. A successful slot transition commits the operation. Another thread may advance a lagging cursor. |
| LJChan.signal | event generation and waiter count | one 64-bit acq_rel update. The upper half supplies the futex address. |
| LJThread.state | one-way startup and completion state, also the futex address | startup uses acq_rel CAS from STARTING to READY to RUNNING. The parent can replace STARTING or READY with ABORTING. DONE is a release store. A waiter acquires the state and parks only on that exact value. |
| LJThread.results / nresults | immutable join results owned by the thread userdata | the worker initializes the count and values before releasing the pointer, then publishes DONE. GC acquires the pointer before reading the count. Joiners acquire DONE before copying. Up to two results fit inside the handle. Larger arrays use the same lifetime rules as startup roots. |
| g->str.tabh | RCU pointer | acq / rel |
| cts->tab / top | permanent page directory and type ID frontier | acquire the published directory page and validate slot visibility. The allocation frontier alone does not commit a type. |
| cts->parse_token / parse_waiters | exclusive parser transaction and registered waiters | acq_rel CAS from an even generation to odd. A release store publishes completion. A waiter registers before rechecking the generation. Unlock samples the count with an acq_rel RMW before waking. |
| cts->layout_version / layout_top / layout_pages | committed CType prefix and saved layouts | readers acquire the version, copy the slot and any matching undo image, and validate the version again. Individually published interned types can extend the visible prefix during a parse. |
| cts->cbblack | append-only set of exact callback addresses | acquire loads and an empty-to-key CAS. A collision with a different key advances the probe. |

`GCtab.gc2_rescan_state` is not an advisory copy of `LJ_GC_NEEDSCAN`.
`NONE` owns no aggregate credit, `INSTALLING` owns a provisional credit,
`COUNTED` owns one committed credit, and `CANCELLED` leaves settlement to the
installer that owns the provisional credit. Shared code must use the atomic
accessors in `lj_obj.h`; constructors initialize `NONE` before publishing the
table body.
