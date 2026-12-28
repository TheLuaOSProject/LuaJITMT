/*
** Snapshot handling.
** Copyright (C) 2005-2026 Mike Pall. See Copyright Notice in luajit.h
*/

#define lj_snap_c
#define LUA_CORE

#include "lj_obj.h"

#if LJ_HASJIT

#include "lj_err.h"
#include "lj_gc.h"
#include "lj_gc2.h"
#include "lj_tab.h"
#include "lj_state.h"
#include "lj_tg.h"
#include "lj_frame.h"
#include "lj_bc.h"
#include "lj_ir.h"
#include "lj_jit.h"
#include "lj_iropt.h"
#include "lj_trace.h"
#include "lj_snap.h"
#include "lj_target.h"
#if LJ_HASFFI
#include "lj_ctype.h"
#include "lj_cdata.h"
#endif

#ifdef LJ_GC2_TEST_HELPERS
static LJSnapTestRootsHook snap_test_roots_hook;

void lj_snap_test_roots_hook(LJSnapTestRootsHook hook)
{
  la_storefunc_rel(&snap_test_roots_hook, hook);
}

static void snap_test_roots(lua_State *L, int published)
{
  LJSnapTestRootsHook hook = la_loadfunc_acq(&snap_test_roots_hook);
  if (hook)
    hook(L, published);
}
#else
#define snap_test_roots(L, published) ((void)0)
#endif

/* Pass IR on to next optimization in chain (FOLD). */
#define emitir(ot, a, b)	(lj_ir_set(J, (ot), (a), (b)), lj_opt_fold(J))

/* Emit raw IR without passing through optimizations. */
#define emitir_raw(ot, a, b)	(lj_ir_set(J, (ot), (a), (b)), lj_ir_emit(J))

/* -- Snapshot buffer allocation ------------------------------------------ */

/* Grow snapshot buffer. */
void lj_snap_grow_buf_(jit_State *J, MSize need)
{
  MSize maxsnap = (MSize)J->record_param[JIT_P_maxsnap];
  if (need > maxsnap)
    lj_trace_err(J, LJ_TRERR_SNAPOV);
  lj_mem_growvec(J->L, J->snapbuf, J->sizesnap, maxsnap, SnapShot);
  J->cur.snap = J->snapbuf;
}

/* Grow snapshot map buffer. */
void lj_snap_grow_map_(jit_State *J, MSize need)
{
  if (need < 2*J->sizesnapmap)
    need = 2*J->sizesnapmap;
  else if (need < 64)
    need = 64;
  J->snapmapbuf = (SnapEntry *)lj_mem_realloc(J->L, J->snapmapbuf,
		    J->sizesnapmap*sizeof(SnapEntry), need*sizeof(SnapEntry));
  J->cur.snapmap = J->snapmapbuf;
  J->sizesnapmap = need;
}

/* -- Snapshot generation ------------------------------------------------- */

static int snapshot_child_cellslot(jit_State *J, GCproto *pt, BCReg slot)
{
  GCRef *kr;
  ptrdiff_t i, n;
  if (!(proto_flags_acq(pt) & PROTO_CHILD))
    return 0;
  n = proto_sizekgc_acq(pt);
  kr = mref(pt->k, GCRef) - 1;
  for (i = 0; i < n; i++, kr--) {
    LJGC2Lease lease;
    GCobj *o = gcref_acq(*kr);
    if (lj_gc2_obj_lease_acquire(J2G(J), o,
	  (uint32_t)~LJ_TPROTO, NULL, &lease) >= 0) {
      GCproto *child = gco2pt(o);
      MSize j, nuv = child->sizeuv;
      if (proto_celluv(child)) {
	for (j = 0; j < nuv; j++) {
	  uint32_t v = proto_uv(child)[j];
	  if ((v & PROTO_UV_LOCAL) &&
	      (BCReg)(v & 0xff) == slot) {
	    lj_gc2_lease_release(&lease);
	    return 1;
	  }
	}
      }
      lj_gc2_lease_release(&lease);
    }
  }
  return 0;
}

static int snapshot_cellref_pt(jit_State *J, GCproto *pt, BCReg slot)
{
  const BCIns *pc, *end;
  if (!pt)
    return 0;
  if (!proto_cellops(pt) && !(proto_flags_acq(pt) & PROTO_CHILD))
    return 0;
  pc = proto_bc(pt);
  end = pc + pt->sizebc;
  for (; pc < end; pc++) {
    BCIns ins = bc_load_acq(pc);
    BCOp op = bc_op(ins);
    if ((op == BC_CGET && bc_d(ins) == slot) ||
	(op == BC_CSET && bc_a(ins) == slot))
      return 1;
  }
  return snapshot_child_cellslot(J, pt, slot);
}

static GCproto *snapshot_frame_pt(cTValue *frame)
{
  if (frame_islua(frame)) {
    GCfunc *fn = frame_func(frame);
    if (isluafunc(fn))
      return funcproto(fn);
  }
  return NULL;
}

static int snapshot_cellref_slot(jit_State *J, BCReg slot, TRef tr)
{
  cTValue *base;
  GCproto *slotpt;
  BCReg s, slotbase;
  if ((tr & (TREF_FRAME|TREF_CONT)) ||
      !(tref_istype(tr, IRT_P32) || tref_istype(tr, IRT_PGC)))
    return 0;
  if (J->pt && slot >= J->baseslot)
    return snapshot_cellref_pt(J, J->pt, (BCReg)(slot - J->baseslot));
  base = J->L->base - J->baseslot;
  slotpt = snapshot_frame_pt(base + LJ_FR2);
  slotbase = 1 + LJ_FR2;
  for (s = 0; s <= slot; s++) {
    if (s == slot)
      return s >= slotbase &&
	     snapshot_cellref_pt(J, slotpt, (BCReg)(s - slotbase));
    if ((J->slot[s] & TREF_FRAME)) {
      cTValue *tv = &base[s];
      GCfunc *fn = gco2func(frame_gc(tv));
      slotpt = isluafunc(fn) ? funcproto(fn) : NULL;
      slotbase = (BCReg)(s + 1u);
    }
  }
  return 0;
}

/* Add all modified slots to the snapshot. */
static MSize snapshot_slots(jit_State *J, SnapEntry *map, BCReg nslots)
{
  IRRef retf = J->chain[IR_RETF];  /* Limits SLOAD restore elimination. */
  BCReg s;
  MSize n = 0;
  for (s = 0; s < nslots; s++) {
    TRef tr = J->slot[s];
    IRRef ref = tref_ref(tr);
    if (s == 1) {  /* Ignore slot 1 in LJ_FR2 mode, except if tailcalled. */
      if ((tr & TREF_FRAME))
	map[n++] = SNAP(1, SNAP_FRAME | SNAP_NORESTORE, REF_NIL);
      continue;
    }
    if ((tr & (TREF_FRAME | TREF_CONT)) && !ref) {
      cTValue *base = J->L->base - J->baseslot;
      tr = J->slot[s] = (tr & 0xff0000) | lj_ir_k64(J, IR_KNUM, base[s].u64);
      ref = tref_ref(tr);
    }
    if (ref) {
      SnapEntry sn = SNAP_TR(s, tr);
      IRIns *ir = &J->cur.ir[ref];
	if (ir->o == IR_SLOAD && ir->op1 == s && ref > retf) {
	/*
	** No need to snapshot unmodified non-inherited slots.
	** But always snapshot the function below a frame in LJ_FR2 mode.
	*/
	if (!(ir->op2 & IRSLOAD_INHERIT) &&
	    (s == 0 || s+1 == nslots ||
	     !(J->slot[s+1] & (TREF_CONT|TREF_FRAME))))
	  continue;
	/* No need to restore readonly slots and unmodified non-parent slots. */
	if (!(LJ_DUALNUM && (ir->op2 & IRSLOAD_CONVERT)) &&
	    (ir->op2 & (IRSLOAD_READONLY|IRSLOAD_PARENT)) != IRSLOAD_PARENT)
	  sn |= SNAP_NORESTORE;
      }
      /*
      ** Local-cell source slots may be represented by internal cell refs in the
      ** recorder. The helper has already updated the real stack slot to a TUPVAL
      ** before any dependent exit can fire, so restoring the pointer as a Lua
      ** value would corrupt interpreter-visible state.
      */
      if (snapshot_cellref_slot(J, s, tr))
	sn |= SNAP_NORESTORE;
      if (LJ_SOFTFP32 && irt_isnum(ir->t))
	sn |= SNAP_SOFTFPNUM;
      map[n++] = sn;
    }
  }
  return n;
}

/* Add frame links at the end of the snapshot. */
static int snapshot_pc_valid(jit_State *J, const BCIns *pc)
{
  if (!pc)
    return 0;
  if (J->pt) {
    uintptr_t p = (uintptr_t)pc;
    uintptr_t lo = (uintptr_t)proto_bc(J->pt);
    uintptr_t hi = lo + (uintptr_t)J->pt->sizebc * sizeof(BCIns);
    return p >= lo && p < hi;
  }
  return 1;
}

static MSize snapshot_framelinks(jit_State *J, SnapEntry *map, uint8_t *topslot)
{
  cTValue *frame = J->L->base - 1;
  cTValue *lim = J->L->base - J->baseslot + LJ_FR2;
  GCfunc *fn = frame_func(frame);
  cTValue *ftop = isluafunc(fn) ? (frame+funcproto(fn)->framesize) : J->L->top;
  if (LJ_UNLIKELY(!snapshot_pc_valid(J, J->pc)))
    lj_trace_err(J, LJ_TRERR_RECERR);
  uint64_t pcbase = (u64ptr(J->pc) << 8) | (J->baseslot - 2);
  lj_assertJ(2 <= J->baseslot && J->baseslot <= 257, "bad baseslot");
  memcpy(map, &pcbase, sizeof(uint64_t));
  lj_assertJ(!J->pt ||
	     (J->pc >= proto_bc(J->pt) &&
	      J->pc < proto_bc(J->pt) + J->pt->sizebc), "bad snapshot PC");
  while (frame > lim) {  /* Backwards traversal of all frames above base. */
    if (frame_islua(frame)) {
      frame = frame_prevl(frame);
    } else if (frame_iscont(frame)) {
      frame = frame_prevd(frame);
    } else {
      lj_assertJ(!frame_isc(frame), "broken frame chain");
      frame = frame_prevd(frame);
      continue;
    }
    if (frame + funcproto(frame_func(frame))->framesize > ftop)
      ftop = frame + funcproto(frame_func(frame))->framesize;
  }
  *topslot = (uint8_t)(ftop - lim);
  lj_assertJ(sizeof(SnapEntry) * 2 == sizeof(uint64_t), "bad SnapEntry def");
  return 2;
}

/* Take a snapshot of the current stack. */
static void snapshot_stack(jit_State *J, SnapShot *snap, MSize nsnapmap)
{
  BCReg nslots = J->baseslot + J->maxslot;
  MSize nent;
  SnapEntry *p;
  /* Conservative estimate. */
  lj_snap_grow_map(J, nsnapmap + nslots + (MSize)(LJ_FR2?2:J->framedepth+1));
  p = &J->cur.snapmap[nsnapmap];
  nent = snapshot_slots(J, p, nslots);
  snap->nent = (uint8_t)nent;
  nent += snapshot_framelinks(J, p + nent, &snap->topslot);
  snap->mapofs = (uint32_t)nsnapmap;
  snap->ref = (IRRef1)J->cur.nins;
  snap->mcofs = 0;
  snap->nslots = (uint8_t)nslots;
  snap->count = 0;
  J->cur.nsnapmap = (uint32_t)(nsnapmap + nent);
}

/* Add or merge a snapshot. */
void lj_snap_add(jit_State *J)
{
  MSize nsnap = J->cur.nsnap;
  MSize nsnapmap = J->cur.nsnapmap;
  /* Preserve rooted continuations and pure Lua incoming arguments even when
  ** the next snapshot produces no intervening IR. */
  if ((nsnap == 0 || (!lj_snap_rooted_continuation(J, &J->cur.snap[nsnap-1]) &&
                     !lj_snap_lua_call(J, &J->cur.snap[nsnap-1]))) &&
      ((nsnap > 0 && J->cur.snap[nsnap-1].ref == J->cur.nins) ||
       (J->mergesnap && !irt_isguard(J->guardemit)))) {
    if (nsnap == 1) {  /* But preserve snap #0 PC. */
      emitir_raw(IRT(IR_NOP, IRT_NIL), 0, 0);
      goto nomerge;
    }
    nsnapmap = J->cur.snap[--nsnap].mapofs;
  } else {
  nomerge:
    if (LJ_UNLIKELY(nsnap == UINT16_MAX))
      lj_trace_err(J, LJ_TRERR_SNAPOV);
    lj_snap_grow_buf(J, nsnap+1);
    J->cur.nsnap = (uint16_t)(nsnap+1);
  }
  J->mergesnap = 0;
  J->guardemit.irt = 0;
  snapshot_stack(J, &J->cur.snap[nsnap], nsnapmap);
}

/* -- Snapshot modification ----------------------------------------------- */

#define SNAP_USEDEF_SLOTS	(LJ_MAX_JSLOTS+LJ_STACK_EXTRA)

/* Find unused slots with reaching-definitions bytecode data-flow analysis. */
static BCReg snap_usedef(jit_State *J, uint8_t *udf,
			 const BCIns *pc, BCReg maxslot)
{
  BCReg s;
  GCobj *o;

  if (maxslot == 0) return 0;
#ifdef LUAJIT_USE_VALGRIND
  /* Avoid errors for harmless reads beyond maxslot. */
  memset(udf, 1, SNAP_USEDEF_SLOTS);
#else
  memset(udf, 1, maxslot);
#endif

  /* Treat open upvalues as used. */
  o = lj_state_openupval_acq(J->L);
  while (o) {
    if (uvval(gco2uv(o)) < J->L->base) break;
    udf[uvval(gco2uv(o)) - J->L->base] = 0;
    o = lj_obj_gcw_acq(o);
  }

#define USE_SLOT(s)		udf[(s)] &= ~1
#define DEF_SLOT(s)		udf[(s)] *= 3

  /* Scan through following bytecode and check for uses/defs. */
  lj_assertJ(pc >= proto_bc(J->pt) && pc < proto_bc(J->pt) + J->pt->sizebc,
	     "snapshot PC out of range");
  for (;;) {
    BCIns ins = bc_load_acq(pc++);
    BCOp op = bc_op(ins);
    switch (bcmode_b(op)) {
    case BCMvar: USE_SLOT(bc_b(ins)); break;
    default: break;
    }
    switch (bcmode_c(op)) {
    case BCMvar: USE_SLOT(bc_c(ins)); break;
    case BCMrbase:
      lj_assertJ(op == BC_CAT, "unhandled op %d with RC rbase", op);
      for (s = bc_b(ins); s <= bc_c(ins); s++) USE_SLOT(s);
      for (; s < maxslot; s++) DEF_SLOT(s);
      break;
    case BCMjump:
    handle_jump: {
      BCReg minslot = bc_a(ins);
      if (op >= BC_FORI && op <= BC_JFORL) minslot += FORL_EXT;
      else if (op >= BC_ITERL && op <= BC_JITERL) minslot += bc_b(bc_load_acq(pc-2))-1;
      else if (op == BC_UCLO) {
	ptrdiff_t delta = bc_j(ins);
	if (delta < 0) return maxslot;  /* Prevent loop. */
	pc += delta;
	break;
      }
      for (s = minslot; s < maxslot; s++) DEF_SLOT(s);
      return minslot < maxslot ? minslot : maxslot;
      }
    case BCMlit:
      if (op == BC_JFORL || op == BC_JITERL || op == BC_JLOOP) {
	goto handle_jump;
      } else if (bc_isret(op)) {
	BCReg top = op == BC_RETM ? maxslot : (bc_a(ins) + bc_d(ins)-1);
	for (s = 0; s < bc_a(ins); s++) DEF_SLOT(s);
	for (; s < top; s++) USE_SLOT(s);
	for (; s < maxslot; s++) DEF_SLOT(s);
	return 0;
      }
      break;
    case BCMfunc: return maxslot;  /* NYI: will abort, anyway. */
    default: break;
    }
    if (op == BC_CGET || op == BC_CSET) {
      /*
      ** Local-cell ops use AD encoding. CGET reads D as the raw local-cell
      ** source slot; CSET reads D as the value source. The operand mode table
      ** only exposes C for ordinary var operands, so mark D explicitly for
      ** snapshot liveness.
      */
      USE_SLOT(bc_d(ins));
    }
    switch (bcmode_a(op)) {
    case BCMvar: USE_SLOT(bc_a(ins)); break;
    case BCMdst:
       if (!(op == BC_ISTC || op == BC_ISFC)) DEF_SLOT(bc_a(ins));
       break;
    case BCMbase:
      if (op >= BC_CALLM && op <= BC_ITERN) {
	BCReg top = (op == BC_CALLM || op == BC_CALLMT || bc_c(ins) == 0) ?
		    maxslot : (bc_a(ins) + bc_c(ins)+LJ_FR2);
	if (LJ_FR2) DEF_SLOT(bc_a(ins)+1);
	s = bc_a(ins) - ((op == BC_ITERC || op == BC_ITERN) ? 3 : 0);
	for (; s < top; s++) USE_SLOT(s);
	for (; s < maxslot; s++) DEF_SLOT(s);
	if (op == BC_CALLT || op == BC_CALLMT) {
	  for (s = 0; s < bc_a(ins); s++) DEF_SLOT(s);
	  return 0;
	}
      } else if (op == BC_VARG) {
	return maxslot;  /* NYI: punt. */
      } else if (op == BC_KNIL) {
	for (s = bc_a(ins); s <= bc_d(ins); s++) DEF_SLOT(s);
      } else if (op == BC_TSETM) {
	for (s = bc_a(ins)-1; s < maxslot; s++) USE_SLOT(s);
      }
      break;
    default: break;
    }
    lj_assertJ(pc >= proto_bc(J->pt) && pc < proto_bc(J->pt) + J->pt->sizebc,
	       "use/def analysis PC out of range");
  }

#undef USE_SLOT
#undef DEF_SLOT

  return 0;  /* unreachable */
}

/* Mark slots used by upvalues of child prototypes as used. */
static void snap_useuv(jit_State *J, GCproto *pt, uint8_t *udf)
{
  /* This is a coarse check, because it's difficult to correlate the lifetime
  ** of slots and closures. But the number of false positives is quite low.
  ** A false positive may cause a slot not to be purged, which is just
  ** a missed optimization.
  */
  if ((proto_flags_acq(pt) & PROTO_CHILD)) {
    ptrdiff_t i, j, n = (ptrdiff_t)proto_sizekgc_acq(pt);
    GCRef *kr = mref(pt->k, GCRef) - 1;
    for (i = 0; i < n; i++, kr--) {
      LJGC2Lease lease;
      GCobj *o = gcref_acq(*kr);
      /*
      ** Snapshot pruning is an optimization pass, not the owner of the proto
      ** graph. Concurrent trace/proto retention can leave stale KGC snapshots
      ** visible long enough for recording to see them, so prove the candidate
      ** cell before reading a child-proto payload. Skipping an unproven child
      ** only keeps fewer slots live for this optimization decision.
      */
      if (lj_gc2_obj_lease_acquire(J2G(J), o,
	    (uint32_t)~LJ_TPROTO, NULL, &lease) >= 0) {
	GCproto *child = gco2pt(o);
	for (j = 0; j < child->sizeuv; j++) {
	  uint32_t v = proto_uv(child)[j];
	  if ((v & PROTO_UV_LOCAL)) {
	    udf[(v & 0xff)] = 0;
	  }
	}
	lj_gc2_lease_release(&lease);
      }
    }
  }
}

static void snap_usechildcellsrc(jit_State *J, GCproto *pt, uint8_t *udf,
				 BCReg maxslot)
{
  GCRef *kr;
  ptrdiff_t i, n;
  if (!(proto_flags_acq(pt) & PROTO_CHILD))
    return;
  n = proto_sizekgc_acq(pt);
  kr = mref(pt->k, GCRef) - 1;
  for (i = 0; i < n; i++, kr--) {
    LJGC2Lease lease;
    GCobj *o = gcref_acq(*kr);
    if (lj_gc2_obj_lease_acquire(J2G(J), o,
	  (uint32_t)~LJ_TPROTO, NULL, &lease) >= 0) {
      GCproto *child = gco2pt(o);
      MSize j, nuv = child->sizeuv;
      if (proto_celluv(child)) {
	for (j = 0; j < nuv; j++) {
	  uint32_t v = proto_uv(child)[j];
	  BCReg slot = (BCReg)(v & 0xff);
	  if ((v & PROTO_UV_LOCAL) &&
	      slot < maxslot)
	    udf[slot] = 0;
	}
      }
      lj_gc2_lease_release(&lease);
    }
  }
}

/* Mark raw local-cell sources as used for the whole frame lifetime. */
static void snap_usecellsrc(jit_State *J, GCproto *pt, uint8_t *udf,
			    BCReg maxslot)
{
  const BCIns *pc, *end;
  if (!pt)
    return;
  if (!proto_cellops(pt) && !(proto_flags_acq(pt) & PROTO_CHILD))
    return;
  /*
  ** Non-GC64 prototypes do not carry flags2, but local-cell bytecode still
  ** needs its raw CGET source slots preserved for side exits.
  */
  pc = proto_bc(pt);
  end = pc + pt->sizebc;
  for (; pc < end; pc++) {
    BCIns ins = bc_load_acq(pc);
    BCOp op = bc_op(ins);
    if (op == BC_CGET || op == BC_CSET) {
      BCReg slot = op == BC_CGET ? bc_d(ins) : bc_a(ins);
      /*
      ** CGET copies from, and CSET writes to, the canonical raw local/cell
      ** slot. Exits from nested calls resume in the interpreter against that
      ** source slot, so keep it restorable even when local use/def scanning
      ** stops at the call boundary.
      */
      if (slot < maxslot)
	udf[slot] = 0;
    }
  }
  snap_usechildcellsrc(J, pt, udf, maxslot);
}

/* Purge dead slots before the next snapshot. */
void lj_snap_purge(jit_State *J)
{
  uint8_t udf[SNAP_USEDEF_SLOTS];
  BCReg s, maxslot = J->maxslot;
  if (bc_op(bc_load_acq(J->pc)) == BC_FUNCV && maxslot > J->pt->numparams)
    maxslot = J->pt->numparams;
  s = snap_usedef(J, udf, J->pc, maxslot);
  if (s < maxslot) {
    snap_useuv(J, J->pt, udf);
    snap_usecellsrc(J, J->pt, udf, maxslot);
    for (; s < maxslot; s++)
      if (udf[s] != 0)
	J->base[s] = 0;  /* Purge dead slots. */
  }
}

/* Shrink last snapshot. */
void lj_snap_shrink(jit_State *J)
{
  SnapShot *snap = &J->cur.snap[J->cur.nsnap-1];
  SnapEntry *map = &J->cur.snapmap[snap->mapofs];
  MSize n, m, nlim, nent = snap->nent;
  uint8_t udf[SNAP_USEDEF_SLOTS];
  BCReg maxslot = J->maxslot;
  BCReg baseslot = J->baseslot;
  const BCIns *pc = snap_pc(&map[nent]);
  BCReg minslot;
  if (LJ_UNLIKELY(!snapshot_pc_valid(J, pc)))
    lj_trace_err(J, LJ_TRERR_RECERR);
  minslot = snap_usedef(J, udf, pc, maxslot);
  if (minslot < maxslot) {
    snap_useuv(J, J->pt, udf);
    snap_usecellsrc(J, J->pt, udf, maxslot);
  }
  maxslot += baseslot;
  minslot += baseslot;
  snap->nslots = (uint8_t)maxslot;
  for (n = m = 0; n < nent; n++) {  /* Remove unused slots from snapshot. */
    BCReg s = snap_slot(map[n]);
    if (s < minslot || (s < maxslot && udf[s-baseslot] == 0))
      map[m++] = map[n];  /* Only copy used slots. */
  }
  snap->nent = (uint8_t)m;
  nlim = J->cur.nsnapmap - snap->mapofs - 1;
  while (n <= nlim) map[m++] = map[n++];  /* Move PC + frame links down. */
  J->cur.nsnapmap = (uint32_t)(snap->mapofs + m);  /* Free up space in map. */
}

/* -- Snapshot access ----------------------------------------------------- */

/* Initialize a Bloom Filter with all renamed refs.
** There are very few renames (often none), so the filter has
** very few bits set. This makes it suitable for negative filtering.
*/
static BloomFilter snap_renamefilter(GCtrace *T, SnapNo lim)
{
  BloomFilter rfilt = 0;
  IRIns *irbase = trace_ir_acq(T);
  IRIns *ir;
  for (ir = &irbase[trace_nins_acq(T)-1]; ; ir--) {
    IRIns irs = ir_load_acq(ir);
    if (irs.o != IR_RENAME)
      break;
    if (irs.op2 <= lim)
      bloomset(rfilt, irs.op1);
  }
  return rfilt;
}

/* Process matching renames to find the original RegSP. */
static RegSP snap_renameref(GCtrace *T, SnapNo lim, IRRef ref, RegSP rs)
{
  IRIns *irbase = trace_ir_acq(T);
  IRIns *ir;
  for (ir = &irbase[trace_nins_acq(T)-1]; ; ir--) {
    IRIns irs = ir_load_acq(ir);
    if (irs.o != IR_RENAME)
      break;
    if (irs.op1 == ref && irs.op2 <= lim)
      rs = irs.prev;
  }
  return rs;
}

/* Copy RegSP from parent snapshot to the parent links of the IR. */
IRIns *lj_snap_regspmap(jit_State *J, GCtrace *T, SnapNo snapno, IRIns *ir)
{
  IRIns *irbase = trace_ir_acq(T);
  SnapShot *snap = &trace_snap_acq(T)[snapno];
  SnapEntry *map = &trace_snapmap_acq(T)[snap_mapofs_acq(snap)];
  BloomFilter rfilt = snap_renamefilter(T, snapno);
  MSize n = 0;
  IRRef ref = 0;
  UNUSED(J);
  for ( ; ; ir++) {
    uint32_t rs;
    if (ir->o == IR_SLOAD) {
      if (!(ir->op2 & IRSLOAD_PARENT)) break;
      for ( ; ; n++) {
	lj_assertJ(n < snap_nent_acq(snap), "slot %d not found in snapshot", ir->op1);
	SnapEntry sn = snapentry_acq(&map[n]);
	if (snap_slot(sn) == ir->op1) {
	  ref = snap_ref(sn);
	  n++;
	  break;
	}
      }
    } else if (LJ_SOFTFP32 && ir->o == IR_HIOP) {
      ref++;
    } else if (ir->o == IR_PVAL) {
      ref = ir->op1 + REF_BIAS;
    } else {
      break;
    }
    rs = ir_load_acq(&irbase[ref]).prev;
    if (bloomtest(rfilt, ref))
      rs = snap_renameref(T, snapno, ref, rs);
    ir->prev = (uint16_t)rs;
    lj_assertJ(regsp_used(rs), "unused IR %04d in snapshot", ref - REF_BIAS);
  }
  return ir;
}

/* -- Snapshot replay ----------------------------------------------------- */

/* Replay constant from parent trace. */
static TRef snap_replay_const(jit_State *J, IRIns *ir)
{
  /* Only have to deal with constants that can occur in stack slots. */
  switch ((IROp)ir->o) {
  case IR_KPRI: return TREF_PRI(irt_type(ir->t));
  case IR_KINT: return lj_ir_kint(J, ir->i);
  case IR_KGC: return lj_ir_kgc(J, ir_kgc_acq(ir), irt_t(ir->t));
  case IR_KNUM: case IR_KINT64:
    return lj_ir_k64(J, (IROp)ir->o, ir_k64(ir)->u64);
  case IR_KPTR: return lj_ir_kptr(J, ir_kptr(ir));  /* Continuation. */
  case IR_KNULL: return lj_ir_knull(J, irt_type(ir->t));
  default: lj_assertJ(0, "bad IR constant op %d", ir->o); return TREF_NIL;
  }
}

/* De-duplicate parent reference. */
static TRef snap_dedup(jit_State *J, SnapEntry *map, MSize nmax, IRRef ref)
{
  MSize j;
  for (j = 0; j < nmax; j++) {
    SnapEntry sn = snapentry_acq(&map[j]);
    if (snap_ref(sn) == ref)
      return J->slot[snap_slot(sn)] & ~(SNAP_KEYINDEX|SNAP_CONT|SNAP_FRAME);
  }
  return 0;
}

/* Emit parent reference with de-duplication. */
static TRef snap_pref(jit_State *J, GCtrace *T, SnapEntry *map, MSize nmax,
		      BloomFilter seen, IRRef ref)
{
  IRIns *ir = &trace_ir_acq(T)[ref];
  TRef tr;
  if (irref_isk(ref))
    tr = snap_replay_const(J, ir);
  else if (!regsp_used(ir->prev))
    tr = 0;
  else if (!bloomtest(seen, ref) || (tr = snap_dedup(J, map, nmax, ref)) == 0)
    tr = emitir(IRT(IR_PVAL, irt_type(ir->t)), ref - REF_BIAS, 0);
  return tr;
}

/* Check whether a sunk store corresponds to an allocation. Slow path. */
static int snap_sunk_store2(GCtrace *T, IRIns *ira, IRIns *irs)
{
  IRIns *irbase = trace_ir_acq(T);
  if (irs->o == IR_ASTORE || irs->o == IR_HSTORE ||
      irs->o == IR_FSTORE || irs->o == IR_XSTORE) {
    IRIns *irk = &irbase[irs->op1];
    if (irk->o == IR_AREF || irk->o == IR_HREFK)
      irk = &irbase[irk->op1];
    return (&irbase[irk->op1] == ira);
  }
  return 0;
}

/* Check whether a sunk store corresponds to an allocation. Fast path. */
static LJ_AINLINE int snap_sunk_store(GCtrace *T, IRIns *ira, IRIns *irs)
{
  if (irs->s != 255)
    return (ira + irs->s == irs);  /* Fast check. */
  return snap_sunk_store2(T, ira, irs);
}

/* Replay snapshot state to setup side trace. */
void lj_snap_replay(jit_State *J, GCtrace *T)
{
  IRIns *irbase = trace_ir_acq(T);
  IRRef nins = trace_nins_acq(T);
  SnapShot *snap = &trace_snap_acq(T)[J->exitno];
  SnapEntry *map = &trace_snapmap_acq(T)[snap_mapofs_acq(snap)];
  MSize n, nent = snap_nent_acq(snap);
  BloomFilter seen = 0;
  int pass23 = 0;
  J->framedepth = 0;
  /* Emit IR for slots inherited from parent snapshot. */
  for (n = 0; n < nent; n++) {
    SnapEntry sn = snapentry_acq(&map[n]);
    BCReg s = snap_slot(sn);
    IRRef ref = snap_ref(sn);
    IRIns *ir = &irbase[ref];
    TRef tr;
    /* The bloom filter avoids O(nent^2) overhead for de-duping slots. */
    if (bloomtest(seen, ref) && (tr = snap_dedup(J, map, n, ref)) != 0)
      goto setslot;
    bloomset(seen, ref);
    if (irref_isk(ref)) {
      /* See special treatment of LJ_FR2 slot 1 in snapshot_slots() above. */
      if (LJ_FR2 && (sn == SNAP(1, SNAP_FRAME | SNAP_NORESTORE, REF_NIL)))
	tr = 0;
      else
	tr = snap_replay_const(J, ir);
    } else if (!regsp_used(ir->prev)) {
      pass23 = 1;
      lj_assertJ(s != 0, "unused slot 0 in snapshot");
      tr = s;
    } else {
      IRType t = irt_type(ir->t);
      uint32_t mode = IRSLOAD_INHERIT|IRSLOAD_PARENT;
      if (LJ_SOFTFP32 && (sn & SNAP_SOFTFPNUM)) t = IRT_NUM;
      if (ir->o == IR_SLOAD) mode |= (ir->op2 & IRSLOAD_READONLY);
      if ((sn & SNAP_KEYINDEX)) mode |= IRSLOAD_KEYINDEX;
      tr = emitir_raw(IRT(IR_SLOAD, t), s, mode);
    }
  setslot:
    /* Same as TREF_* flags. */
    J->slot[s] = tr | (sn&(SNAP_KEYINDEX|SNAP_CONT|SNAP_FRAME));
    J->framedepth += ((sn & (SNAP_CONT|SNAP_FRAME)) && (s != LJ_FR2));
    if ((sn & SNAP_FRAME))
      J->baseslot = s+1;
  }
  if (pass23) {
    IRIns *irlast = &irbase[snap_ref_acq(snap)];
    pass23 = 0;
    /* Emit dependent PVALs. */
    for (n = 0; n < nent; n++) {
      SnapEntry sn = snapentry_acq(&map[n]);
      IRRef refp = snap_ref(sn);
      IRIns *ir = &irbase[refp];
      if (regsp_reg(ir->r) == RID_SUNK) {
	uint8_t m;
	if (J->slot[snap_slot(sn)] != snap_slot(sn)) continue;
	pass23 = 1;
	lj_assertJ(ir->o == IR_TNEW || ir->o == IR_TDUP ||
		   ir->o == IR_CNEW || ir->o == IR_CNEWI,
		   "sunk parent IR %04d has bad op %d", refp - REF_BIAS, ir->o);
	m = lj_ir_mode[ir->o];
	if (irm_op1(m) == IRMref) snap_pref(J, T, map, nent, seen, ir->op1);
	if (irm_op2(m) == IRMref) snap_pref(J, T, map, nent, seen, ir->op2);
	if (LJ_HASFFI && ir->o == IR_CNEWI) {
	  if (LJ_32 && refp+1 < nins && (ir+1)->o == IR_HIOP)
	    snap_pref(J, T, map, nent, seen, (ir+1)->op2);
	} else {
	  IRIns *irs;
	  for (irs = ir+1; irs < irlast; irs++)
	    if (irs->r == RID_SINK && snap_sunk_store(T, ir, irs)) {
	      if (snap_pref(J, T, map, nent, seen, irs->op2) == 0)
		snap_pref(J, T, map, nent, seen, irbase[irs->op2].op1);
	      else if ((LJ_SOFTFP32 || (LJ_32 && LJ_HASFFI)) &&
		       irs+1 < irlast && (irs+1)->o == IR_HIOP)
		snap_pref(J, T, map, nent, seen, (irs+1)->op2);
	    }
	}
      } else if (!irref_isk(refp) && !regsp_used(ir->prev)) {
	lj_assertJ(ir->o == IR_CONV && ir->op2 == IRCONV_NUM_INT,
		   "sunk parent IR %04d has bad op %d", refp - REF_BIAS, ir->o);
	J->slot[snap_slot(sn)] = snap_pref(J, T, map, nent, seen, ir->op1);
      }
    }
    /* Replay sunk instructions. */
    for (n = 0; pass23 && n < nent; n++) {
      SnapEntry sn = snapentry_acq(&map[n]);
      IRRef refp = snap_ref(sn);
      IRIns *ir = &irbase[refp];
      if (regsp_reg(ir->r) == RID_SUNK) {
	TRef op1, op2;
	uint8_t m;
	if (J->slot[snap_slot(sn)] != snap_slot(sn)) {  /* De-dup allocs. */
	  J->slot[snap_slot(sn)] = J->slot[J->slot[snap_slot(sn)]];
	  continue;
	}
	op1 = ir->op1;
	m = lj_ir_mode[ir->o];
	if (irm_op1(m) == IRMref) op1 = snap_pref(J, T, map, nent, seen, op1);
	op2 = ir->op2;
	if (irm_op2(m) == IRMref) op2 = snap_pref(J, T, map, nent, seen, op2);
	if (LJ_HASFFI && ir->o == IR_CNEWI) {
	  if (LJ_32 && refp+1 < nins && (ir+1)->o == IR_HIOP) {
	    lj_needsplit(J);  /* Emit joining HIOP. */
	    op2 = emitir_raw(IRT(IR_HIOP, IRT_I64), op2,
			     snap_pref(J, T, map, nent, seen, (ir+1)->op2));
	  }
	  J->slot[snap_slot(sn)] = emitir(ir->ot & ~(IRT_MARK|IRT_ISPHI), op1, op2);
	} else {
	  IRIns *irs;
	  TRef tr = emitir(ir->ot, op1, op2);
	  J->slot[snap_slot(sn)] = tr;
	  for (irs = ir+1; irs < irlast; irs++)
	    if (irs->r == RID_SINK && snap_sunk_store(T, ir, irs)) {
	      IRIns *irr = &irbase[irs->op1];
	      TRef val, key = irr->op2, tmp = tr;
	      if (irr->o != IR_FREF) {
		IRIns *irk = &irbase[key];
		if (irr->o == IR_HREFK)
		  key = lj_ir_kslot(J, snap_replay_const(J, &irbase[irk->op1]),
				    irk->op2);
		else
		  key = snap_replay_const(J, irk);
		if (irr->o == IR_HREFK || irr->o == IR_AREF) {
		  IRIns *irf = &irbase[irr->op1];
		  tmp = emitir(irf->ot, tmp, irf->op2);
		} else if (irr->o == IR_NEWREF) {
		  IRRef allocref = tref_ref(tr);
		  IRRef keyref = tref_ref(key);
		  IRRef newref_ref = J->chain[IR_NEWREF];
		  IRIns *newref = &J->cur.ir[newref_ref];
		  lj_assertJ(irref_isk(keyref),
			     "sunk store for parent IR %04d with bad key %04d",
			     refp - REF_BIAS, keyref - REF_BIAS);
		  if (newref_ref > allocref && newref->op2 == keyref) {
		    lj_assertJ(newref->op1 == allocref,
			       "sunk store for parent IR %04d with bad tab %04d",
			       refp - REF_BIAS, allocref - REF_BIAS);
		    tmp = newref_ref;
		    goto skip_newref;
		  }
		}
	      }
	      tmp = emitir(irr->ot, tmp, key);
	    skip_newref:
	      val = snap_pref(J, T, map, nent, seen, irs->op2);
	      if (val == 0) {
		IRIns *irc = &irbase[irs->op2];
		lj_assertJ(irc->o == IR_CONV && irc->op2 == IRCONV_NUM_INT,
			   "sunk store for parent IR %04d with bad op %d",
			   refp - REF_BIAS, irc->o);
		val = snap_pref(J, T, map, nent, seen, irc->op1);
		val = emitir(IRTN(IR_CONV), val, IRCONV_NUM_INT);
	      } else if ((LJ_SOFTFP32 || (LJ_32 && LJ_HASFFI)) &&
			 irs+1 < irlast && (irs+1)->o == IR_HIOP) {
		IRType t = IRT_I64;
		if (LJ_SOFTFP32 && irt_type((irs+1)->t) == IRT_SOFTFP)
		  t = IRT_NUM;
		lj_needsplit(J);
		if (irref_isk(irs->op2) && irref_isk((irs+1)->op2)) {
		  uint64_t k = (uint32_t)irbase[irs->op2].i +
			       ((uint64_t)irbase[(irs+1)->op2].i << 32);
		  val = lj_ir_k64(J, t == IRT_I64 ? IR_KINT64 : IR_KNUM, k);
		} else {
		  val = emitir_raw(IRT(IR_HIOP, t), val,
			  snap_pref(J, T, map, nent, seen, (irs+1)->op2));
		}
		tmp = emitir(IRT(irs->o, t), tmp, val);
		continue;
	      }
	      tmp = emitir(irs->ot, tmp, val);
	    } else if (LJ_HASFFI && irs->o == IR_XBAR && ir->o == IR_CNEW) {
	      emitir(IRT(IR_XBAR, IRT_NIL), 0, 0);
	    }
	}
      }
    }
  }
  J->base = J->slot + J->baseslot;
  J->maxslot = snap_nslots_acq(snap) - J->baseslot;
  lj_snap_add(J);
  if (pass23)  /* Need explicit GC step _after_ initial snapshot. */
    emitir_raw(IRTG(IR_GCSTEP, IRT_NIL), 0, 0);
}

/* -- Snapshot restore ---------------------------------------------------- */

static void snap_unsink(lua_State *L, jit_State *J, GCtrace *T, ExitState *ex,
			SnapNo snapno, BloomFilter rfilt,
			IRIns *ir, TValue *o);

static LJ_AINLINE int snap_restore_isbool(const IRIns *ir)
{
  return ir->o == IR_CONV &&
    (ir->op2 & IRCONV_CONVMASK) == IRCONV_BOOL;
}

/* Restore a value from the trace exit state. */
static void snap_restoreval(lua_State *L, jit_State *J, GCtrace *T, ExitState *ex,
			    SnapNo snapno, BloomFilter rfilt,
			    IRRef ref, TValue *o)
{
  IRIns *ir = &trace_ir_acq(T)[ref];
  IRType1 t = ir->t;
  RegSP rs = ir->prev;
  if (irref_isk(ref)) {  /* Restore constant slot. */
    if (ir->o == IR_KPTR) {
      o->u64 = (uint64_t)(uintptr_t)ir_kptr(ir);
    } else {
      lj_assertJ(!(ir->o == IR_KKPTR || ir->o == IR_KNULL),
		 "restore of const from IR %04d with bad op %d",
		 ref - REF_BIAS, ir->o);
      lj_ir_kvalue(L, o, ir);
    }
    return;
  }
  if (LJ_UNLIKELY(bloomtest(rfilt, ref)))
    rs = snap_renameref(T, snapno, ref, rs);
  if (ra_hasspill(regsp_spill(rs))) {  /* Restore from spill slot. */
    int32_t *sps = &ex->spill[regsp_spill(rs)];
    if (irt_isinteger(t)) {
      if (snap_restore_isbool(ir))
	setboolV(o, *sps != 0);
      else
	setintV(o, *sps);
#if !LJ_SOFTFP32
    } else if (irt_isnum(t)) {
      o->u64 = *(uint64_t *)sps;
#endif
    } else {
      lj_assertJ(!irt_ispri(t), "PRI ref with spill slot");
      setgcV(L, o, (GCobj *)(uintptr_t)*(GCSize *)sps, irt_toitype(t));
    }
  } else {  /* Restore from register. */
    Reg r = regsp_reg(rs);
    if (ra_noreg(r)) {
      if (snap_restore_isbool(ir)) {
	TValue tmp;
	IRType st = irt_type(trace_ir_acq(T)[ir->op1].t);
	snap_restoreval(L, J, T, ex, snapno, rfilt, ir->op1, &tmp);
	lj_assertJ(tvisint(&tmp), "non-integer dynamic boolean source");
	lj_assertJ(st == IRT_U8 || st == IRT_U32,
		   "bad dynamic boolean source type");
	/* A byte result only defines its low ABI byte. The conversion normally
	** zero-extends it, but a snapshot-only conversion may be rematerialized
	** from the raw call result with unspecified upper register bits. */
	setboolV(o, st == IRT_U8 ? (uint8_t)intV(&tmp) != 0 :
				  (uint32_t)intV(&tmp) != 0);
	return;
      }
      lj_assertJ(ir->o == IR_CONV && ir->op2 == IRCONV_NUM_INT,
		 "restore from IR %04d has no reg", ref - REF_BIAS);
      snap_restoreval(L, J, T, ex, snapno, rfilt, ir->op1, o);
      if (LJ_DUALNUM) setnumV(o, (lua_Number)intV(o));
      return;
    } else if (irt_isinteger(t)) {
      if (snap_restore_isbool(ir))
	setboolV(o, ex->gpr[r-RID_MIN_GPR] != 0);
      else
	setintV(o, (int32_t)ex->gpr[r-RID_MIN_GPR]);
#if !LJ_SOFTFP
    } else if (irt_isnum(t)) {
      setnumV(o, ex->fpr[r-RID_MIN_FPR]);
#elif LJ_64  /* && LJ_SOFTFP */
    } else if (irt_isnum(t)) {
      o->u64 = ex->gpr[r-RID_MIN_GPR];
#endif
    } else if (irt_ispri(t)) {
      setpriV(o, irt_toitype(t));
    } else {
      setgcV(L, o, (GCobj *)ex->gpr[r-RID_MIN_GPR], irt_toitype(t));
    }
  }
}

#if LJ_HASFFI
/* Restore raw data from the trace exit state. */
static void snap_restoredata(jit_State *J, GCtrace *T, ExitState *ex,
			     SnapNo snapno, BloomFilter rfilt,
			     IRRef ref, void *dst, CTSize sz)
{
  IRIns *ir = &trace_ir_acq(T)[ref];
  RegSP rs = ir->prev;
  int32_t *src;
  uint64_t tmp;
  UNUSED(J);
  if (irref_isk(ref)) {
    if (ir_isk64(ir)) {
      src = (int32_t *)&ir[1];
    } else if (sz == 8) {
      tmp = (uint64_t)(uint32_t)ir->i;
      src = (int32_t *)&tmp;
    } else {
      src = &ir->i;
    }
  } else {
    if (LJ_UNLIKELY(bloomtest(rfilt, ref)))
      rs = snap_renameref(T, snapno, ref, rs);
    if (ra_hasspill(regsp_spill(rs))) {
      src = &ex->spill[regsp_spill(rs)];
      if (sz == 8 && !irt_is64(ir->t)) {
	tmp = (uint64_t)(uint32_t)*src;
	src = (int32_t *)&tmp;
      }
    } else {
      Reg r = regsp_reg(rs);
      if (ra_noreg(r)) {
	/* Note: this assumes CNEWI is never used for SOFTFP split numbers. */
	lj_assertJ(sz == 8 && ir->o == IR_CONV && ir->op2 == IRCONV_NUM_INT,
		   "restore from IR %04d has no reg", ref - REF_BIAS);
	snap_restoredata(J, T, ex, snapno, rfilt, ir->op1, dst, 4);
	*(lua_Number *)dst = (lua_Number)*(int32_t *)dst;
	return;
      }
#if !LJ_SOFTFP
      if (r >= RID_MAX_GPR) {
	src = (int32_t *)&ex->fpr[r-RID_MIN_FPR];
#if LJ_TARGET_PPC
	if (sz == 4) {  /* PPC FPRs are always doubles. */
	  *(float *)dst = (float)*(double *)src;
	  return;
	}
#else
	if (LJ_BE && sz == 4) src++;
#endif
      } else
#endif
      {
	src = (int32_t *)&ex->gpr[r-RID_MIN_GPR];
	if (LJ_64 && LJ_BE && sz == 4) src++;
      }
    }
  }
  lj_assertJ(sz == 1 || sz == 2 || sz == 4 || sz == 8,
	     "restore from IR %04d with bad size %d", ref - REF_BIAS, sz);
  if (sz == 4) *(int32_t *)dst = *src;
  else if (sz == 8) *(int64_t *)dst = *(int64_t *)src;
  else if (sz == 1) *(int8_t *)dst = (int8_t)*src;
  else *(int16_t *)dst = (int16_t)*src;
}
#endif

/* Unsink allocation from the trace exit state. Unsink sunk stores. */
static void snap_unsink(lua_State *L, jit_State *J, GCtrace *T, ExitState *ex,
			SnapNo snapno, BloomFilter rfilt,
			IRIns *ir, TValue *o)
{
  IRIns *irbase = trace_ir_acq(T);
  IRRef nins = trace_nins_acq(T);
  SnapShot *snap = &trace_snap_acq(T)[snapno];
  lj_assertJ(ir->o == IR_TNEW || ir->o == IR_TDUP ||
	     ir->o == IR_CNEW || ir->o == IR_CNEWI,
	     "sunk allocation with bad op %d", ir->o);
#if LJ_HASFFI
  if (ir->o == IR_CNEW || ir->o == IR_CNEWI) {
    CTState *cts = ctype_cts(L);
    CTypeID id = (CTypeID)irbase[ir->op1].i;
    CTSize sz;
    CTInfo info;
    if (lj_ctype_info_wait(L, cts, id, &info, &sz, NULL, NULL) <= 0)
      lj_err_callerv(L, LJ_ERR_FFI_INVSIZE);
    GCcdata *cd = lj_cdata_newx_l(L, cts, id, sz, info);
    setcdataV(L, o, cd);
    if (ir->o == IR_CNEWI) {
      uint8_t *p = (uint8_t *)cdataptr(cd);
      lj_assertJ(sz == 4 || sz == 8, "sunk cdata with bad size %d", sz);
      if (LJ_32 && sz == 8 && ir+1 < irbase + nins && (ir+1)->o == IR_HIOP) {
	snap_restoredata(J, T, ex, snapno, rfilt, (ir+1)->op2,
			 LJ_LE ? p+4 : p, 4);
	if (LJ_BE) p += 4;
	sz = 4;
      }
      snap_restoredata(J, T, ex, snapno, rfilt, ir->op2, p, sz);
    } else {
      IRIns *irs, *irlast = &irbase[snap_ref_acq(snap)];
      for (irs = ir+1; irs < irlast; irs++)
	if (irs->r == RID_SINK && snap_sunk_store(T, ir, irs)) {
	  IRIns *ira = &irbase[irs->op1];
	  IRIns *iro = &irbase[ira->op2];
	  uint8_t *p = (uint8_t *)cd;
	  CTSize szs;
	  lj_assertJ(irs->o == IR_XSTORE, "sunk store with bad op %d", irs->o);
	  lj_assertJ(ira->o == IR_ADD,
		     "sunk store with bad add op %d", ira->o);
	  lj_assertJ(iro->o == IR_KINT || iro->o == IR_KINT64,
		     "sunk store with bad const offset op %d", iro->o);
	  if (irt_is64(irs->t)) szs = 8;
	  else if (irt_isi8(irs->t) || irt_isu8(irs->t)) szs = 1;
	  else if (irt_isi16(irs->t) || irt_isu16(irs->t)) szs = 2;
	  else szs = 4;
	  if (LJ_64 && iro->o == IR_KINT64)
	    p += (int64_t)ir_k64(iro)->u64;
	  else
	    p += iro->i;
	  lj_assertJ(p >= (uint8_t *)cdataptr(cd) &&
		     p + szs <= (uint8_t *)cdataptr(cd) + sz,
		     "sunk store with offset out of range");
	  if (LJ_32 && irs+1 < irbase + nins && (irs+1)->o == IR_HIOP) {
	    lj_assertJ(szs == 4, "sunk store with bad size %d", szs);
	    snap_restoredata(J, T, ex, snapno, rfilt, (irs+1)->op2,
			     LJ_LE ? p+4 : p, 4);
	    if (LJ_BE) p += 4;
	  }
	  snap_restoredata(J, T, ex, snapno, rfilt, irs->op2, p, szs);
	}
    }
  } else
#endif
  {
    IRIns *irs, *irlast;
    GCtab *t = ir->o == IR_TNEW ? lj_tab_new(L, ir->op1, ir->op2) :
				  lj_tab_dup(L, ir_ktab(&irbase[ir->op1]));
    {
      TValue tv;
      settabV(L, &tv, t);
      copyTVrel(L, o, &tv);
      /* Snapshot restoration can allocate while filling sunk fields. Keep the
      ** just-materialized table live until the complete restored stack range is
      ** published at the trace-exit boundary. */
      lj_gc_pubroot(L, o);
    }
    irlast = &irbase[snap_ref_acq(snap)];
    for (irs = ir+1; irs < irlast; irs++)
      if (irs->r == RID_SINK && snap_sunk_store(T, ir, irs)) {
	IRIns *irk = &irbase[irs->op1];
	TValue tmp, *val;
	lj_assertJ(irs->o == IR_ASTORE || irs->o == IR_HSTORE ||
		   irs->o == IR_FSTORE,
		   "sunk store with bad op %d", irs->o);
	if (irk->o == IR_FREF) {
	  switch (irk->op2) {
	  case IRFL_TAB_META:
	    if (irbase[irs->op2].o == IR_KNULL) {
	      lj_tab_metatable_rel(t, NULL);
	    } else {
	      GCtab *mt;
	      snap_restoreval(L, J, T, ex, snapno, rfilt, irs->op2, &tmp);
	      mt = tabV(&tmp);
	      lj_tab_metatable_rel(t, mt);
	      lj_gc_pubtabobj(L, t, mt);
	    }
	    break;
	  case IRFL_TAB_NOMM:
	    /* Negative metamethod cache invalidated by lj_tab_set() below. */
	    break;
	  default:
	    lj_assertJ(0, "sunk store with bad field %d", irk->op2);
	    break;
	  }
	} else {
	  irk = &irbase[irk->op2];
	  if (irk->o == IR_KSLOT) irk = &irbase[irk->op1];
	  lj_ir_kvalue(L, &tmp, irk);
	  val = lj_tab_set(L, t, &tmp);
	  /*
	  ** GC2 may allocate the restored table black during an active cycle.
	  ** Publish the unsunk key/value write like an ordinary table store.
	  */
	  {
	    TValue key = tmp;
	    cTValue *keyp = &key;
	    snap_restoreval(L, J, T, ex, snapno, rfilt, irs->op2, &tmp);
	    if (LJ_SOFTFP32 && irs+1 < irbase + nins &&
		(irs+1)->o == IR_HIOP) {
	      TValue hi;
	      snap_restoreval(L, J, T, ex, snapno, rfilt, (irs+1)->op2, &hi);
	      tmp.u32.hi = hi.u32.lo;
	    }
	    lj_gc2_barrier_weak_write(L, t, keyp, &tmp);
	    lj_gc_pubtabkey(L, t, keyp);
	    lj_gc_pubtabtv(L, t, &tmp);
	  }
	  lj_tab_storetv(L, val, &tmp);
	}
      }
  }
}

/* Restore interpreter state from exit state with the help of a snapshot. */
static const BCIns *snap_restore(jit_State *J, void *exptr, lua_State *L,
				 GCtrace *T, TraceNo parent, ExitNo exitno)
{
  ExitState *ex = (ExitState *)exptr;
  SnapNo snapno = exitno;  /* For now, snapno == exitno. */
  if (T == NULL)
    T = traceref_safe(J, parent);
  lj_assertJ(T != NULL, "missing snapshot trace");
  IRIns *irbase = trace_ir_acq(T);
  SnapShot *snap = &trace_snap_acq(T)[snapno];
  MSize n, nent = snap_nent_acq(snap);
  MSize topslot = snap_topslot_acq(snap);
  SnapEntry *map = &trace_snapmap_acq(T)[snap_mapofs_acq(snap)];
#ifdef LUA_USE_ASSERT
  SnapEntry *flinks = &trace_snapmap_acq(T)[snap_nextofs_acq(T, snap)-1-LJ_FR2];
#endif
  TValue *frame;
  BloomFilter rfilt = snap_renamefilter(T, snapno);
  const BCIns *pc = snap_pc_acq(&map[nent]);
  BCOp op = bc_op(bc_load_acq(pc));

  /* Set interpreter PC to the next PC to get correct error messages.
  ** But not for returns or tail calls, since pc+1 may be out-of-range.
  */
  setcframe_pc(L->cframe, bc_isret_or_tail(op) ? pc : pc+1);
  setcframe_pc(cframe_raw(cframe_prev(L->cframe)), pc);

  /* Make sure the stack is big enough for the slots from the snapshot. */
  if (LJ_UNLIKELY(L->base + topslot >= tvref(L->maxstack))) {
    L->top = curr_topL(L);
    lj_state_growstack(L, topslot - curr_proto(L)->framesize);
  }

  /* Fill stack slots with data from the registers and spill slots. */
  frame = L->base-1-LJ_FR2;
  for (n = 0; n < nent; n++) {
    SnapEntry sn = snapentry_acq(&map[n]);
    if (!(sn & SNAP_NORESTORE)) {
      TValue *o = &frame[snap_slot(sn)];
      IRRef ref = snap_ref(sn);
      IRIns *ir = &irbase[ref];
      if (ir->r == RID_SUNK) {
	MSize j;
	for (j = 0; j < n; j++) {
	  SnapEntry dupsn = snapentry_acq(&map[j]);
	  if (snap_ref(dupsn) == ref) {  /* De-duplicate sunk allocations. */
	    copyTV(L, o, &frame[snap_slot(dupsn)]);
	    goto dupslot;
	  }
	}
	snap_unsink(L, J, T, ex, snapno, rfilt, ir, o);
      dupslot:
	continue;
      }
      snap_restoreval(L, J, T, ex, snapno, rfilt, ref, o);
      if (LJ_SOFTFP32 && (sn & SNAP_SOFTFPNUM) && tvisint(o)) {
	TValue tmp;
	snap_restoreval(L, J, T, ex, snapno, rfilt, ref+1, &tmp);
	o->u32.hi = tmp.u32.lo;
      } else if ((sn & SNAP_KEYINDEX)) {
	/* A IRT_INT key index slot is restored as a number. Undo this. */
	o->u32.lo = (uint32_t)(LJ_DUALNUM ? intV(o) : lj_num2int(numV(o)));
	o->u32.hi = LJ_KEYINDEX;
      }
    }
  }
  L->base += (snapentry_acq(&map[nent+LJ_BE]) & 0xff);
  lj_assertJ(map + nent == flinks, "inconsistent frames in snapshot");

  /* Compute current stack top. */
  switch (op) {
  default:
    if (!bc_isfunc_or_ff(op)) {
      L->top = curr_topL(L);
      break;
    }
    /* fallthrough */
  case BC_CALLM: case BC_CALLMT: case BC_RETM: case BC_TSETM:
    L->top = frame + snap_nslots_acq(snap);
    break;
  }
  /*
  ** Snapshot restore publishes interpreter stack values after the trace exit
  ** snapshot, including KGC strings and sunk objects. Invalidate same-cycle
  ** owner-scan proofs after base/top are stable so GC2 cannot accept a root
  ** scan taken before these stack slots existed.
  */
  snap_test_roots(L, 0);
  {
    TValue *slot = tvref(L->stack) + 1 + LJ_FR2;
    for (; slot < L->top; slot++) {
      if (tvisfunc(slot)) {
        /* Snapshot restoration moves closure identities. It never constructs
        ** a closure or changes its payload. Preserve the same owner-stack
        ** publication ordering while using the closure's traversal proof. */
        tv_rawstore_rel(slot, tv_rawload(slot));
        lj_gc2_publish_read_root(L, slot, 1);
      } else {
        lj_state_stack_pubtv(L, L, slot);
      }
    }
  }
  snap_test_roots(L, 1);
  return pc;
}

const BCIns *lj_snap_restore(jit_State *J, void *exptr)
{
  return snap_restore(J, exptr, J->L, NULL, J->parent, J->exitno);
}

#if LJ_TARGET_X64 || LJ_TARGET_ARM64
const BCIns *lj_snap_restore_exit(jit_State *J, void *exptr, lua_State *L,
				  GCtrace *T, TraceNo parent, ExitNo exitno)
{
  return snap_restore(J, exptr, L, T, parent, exitno);
}
#endif

#undef emitir_raw
#undef emitir

#endif
