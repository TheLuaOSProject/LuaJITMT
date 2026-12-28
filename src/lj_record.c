/*
** Trace recorder (bytecode -> SSA IR).
** Copyright (C) 2005-2026 Mike Pall. See Copyright Notice in luajit.h
*/

#define lj_record_c
#define LUA_CORE

#include "lj_obj.h"
#include "lj_atomic.h"

#if LJ_HASJIT

#include "lj_err.h"
#include "lj_gc.h"
#include "lj_func.h"
#include "lj_gc2.h"
#include "lj_state.h"
#include "lj_str.h"
#include "lj_tab.h"
#include "lj_thr.h"
#include "lj_meta.h"
#include "lj_frame.h"
#if LJ_HASFFI
#include "lj_ctype.h"
#endif
#include "lj_bc.h"
#include "lj_ff.h"
#if LJ_HASPROFILE
#include "lj_debug.h"
#include "lj_profile.h"
#endif
#include "lj_ir.h"
#include "lj_jit.h"
#if LJ_TARGET_ARM64 && defined(LUAJIT_MT_ARM64_JIT_EXPERIMENTAL)
#include "lj_asm.h"
#endif
#include "lj_ircall.h"
#include "lj_iropt.h"
#include "lj_trace.h"
#include "lj_record.h"
#include "lj_ffrecord.h"
#include "lj_snap.h"
#include "lj_dispatch.h"
#include "lj_vm.h"
#include "lj_prng.h"

/* Some local macros to save typing. Undef'd at the end. */
#define IR(ref)			(&J->cur.ir[(ref)])

/* Pass IR on to next optimization in chain (FOLD). */
#define emitir(ot, a, b)	(lj_ir_set(J, (ot), (a), (b)), lj_opt_fold(J))

/* Emit raw IR without passing through optimizations. */
#define emitir_raw(ot, a, b)	(lj_ir_set(J, (ot), (a), (b)), lj_ir_emit(J))

static GCtrace *rec_traceref_live(jit_State *J, TraceNo traceno);

static LJ_AINLINE void rec_copy_runtime_tv(jit_State *J, TValue *dst,
					   const TValue *src)
{
  TValue snap;
  /*
  ** The recorder samples live VM slots while other threads and GC2 may retire
  ** table/stack objects. If an acquired GC TValue no longer matches the body
  ** header type, the value is a stale race snapshot and cannot be specialized
  ** into IR. Retry recording after the interpreter reaches a coherent value.
  */
  lj_tv_load_acq(&snap, src);
#if LJ_TARGET_ARM64 && defined(LUAJIT_MT_ARM64_JIT_EXPERIMENTAL)
  if (itype(&snap) == LJ_TUPVAL &&
      lj_record_mt_runtime_shared(J2G(J), J->L)) {
    /* Cell operands are identity tags only. Their body and payload are sampled
    ** later by the rooted helper under exact leases, never by copyTV checks. */
    tv_rawstore(dst, tv_rawload(&snap));
    return;
  }
#endif
  if (LJ_UNLIKELY(!lj_tv_gcref_type_match(&snap)))
    lj_trace_err(J, LJ_TRERR_RETRY);
  copyTV(J->L, dst, &snap);
}

/* -- Sanity checks ------------------------------------------------------- */

#ifdef LUA_USE_ASSERT
/* Sanity check the whole IR -- sloooow. */
static void rec_check_ir(jit_State *J)
{
  IRRef i, nins = J->cur.nins, nk = J->cur.nk;
  lj_assertJ(nk <= REF_BIAS && nins >= REF_BIAS && nins < 65536,
	     "inconsistent IR layout");
  for (i = nk; i < nins; i++) {
    IRIns *ir = IR(i);
    uint32_t mode = lj_ir_mode[ir->o];
    IRRef op1 = ir->op1;
    IRRef op2 = ir->op2;
    const char *err = NULL;
    switch (irm_op1(mode)) {
    case IRMnone:
      if (op1 != 0) err = "IRMnone op1 used";
      break;
    case IRMref:
      if (op1 < nk || (i >= REF_BIAS ? op1 >= i : op1 <= i))
	err = "IRMref op1 out of range";
      break;
    case IRMlit: break;
    case IRMcst:
      if (i >= REF_BIAS) { err = "constant in IR range"; break; }
      if (irt_is64(ir->t) && ir->o != IR_KNULL)
	i++;
      continue;
    }
    switch (irm_op2(mode)) {
    case IRMnone:
      if (op2) err = "IRMnone op2 used";
      break;
    case IRMref:
      if (op2 < nk || (i >= REF_BIAS ? op2 >= i : op2 <= i))
	err = "IRMref op2 out of range";
      break;
    case IRMlit: break;
    case IRMcst: err = "IRMcst op2"; break;
    }
    if (!err && ir->prev) {
      if (ir->prev < nk || (i >= REF_BIAS ? ir->prev >= i : ir->prev <= i))
	err = "chain out of range";
      else if (ir->o != IR_NOP && IR(ir->prev)->o != ir->o)
	err = "chain to different op";
    }
    lj_assertJ(!err, "bad IR %04d op %d(%04d,%04d): %s",
	       i-REF_BIAS,
	       ir->o,
	       irm_op1(mode) == IRMref ? op1-REF_BIAS : op1,
	       irm_op2(mode) == IRMref ? op2-REF_BIAS : op2,
	       err);
  }
}

static int rec_check_child_cellslot(jit_State *J, GCproto *pt,
				    BCReg slotno);

static int rec_check_may_pending_celluv(jit_State *J, BCReg slotno)
{
  /* Assertion-only verification still runs against concurrently collectible
  ** child constants. Reuse the exact typed-lease walk instead of treating a
  ** diagnostic gct byte as permission to inspect sizeuv/proto_uv. */
  return J->pt ? rec_check_child_cellslot(J, J->pt, slotno) : 0;
}

static int rec_check_child_cellslot(jit_State *J, GCproto *pt, BCReg slotno)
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
	      (BCReg)(v & 0xff) == slotno) {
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

static int rec_check_cellsrc_slot(jit_State *J, GCproto *pt, BCReg slotno)
{
  const BCIns *pc, *end;
  if (!pt)
    return 0;
  if (!proto_cellops(pt) && !(proto_flags_acq(pt) & PROTO_CHILD))
    return 0;
  /*
  ** Non-GC64 prototypes do not carry flags2, but the parser can still emit
  ** CGET/CSET.  This assertion-only path scans bytecode directly instead of
  ** trusting proto_cellops().
  */
  pc = proto_bc(pt);
  end = pc + pt->sizebc;
  for (; pc < end; pc++) {
    BCIns ins = bc_load_acq(pc);
    BCOp op = bc_op(ins);
    if ((op == BC_CGET && bc_d(ins) == slotno) ||
	(op == BC_CSET && bc_a(ins) == slotno))
      return 1;
  }
  return rec_check_child_cellslot(J, pt, slotno);
}

static GCproto *rec_check_frame_pt(cTValue *frame)
{
  if (frame_islua(frame)) {
    GCfunc *fn = frame_func(frame);
    if (isluafunc(fn))
      return funcproto(fn);
  }
  return NULL;
}

/* Compare stack slots and frames of the recorder and the VM. */
static void rec_check_slots(jit_State *J)
{
  BCReg s, nslots = J->baseslot + J->maxslot;
  int32_t depth = 0;
  cTValue *base = J->L->base - J->baseslot;
  GCproto *slotpt = rec_check_frame_pt(base + LJ_FR2);
  BCReg slotbase = 1+LJ_FR2;
  /* A trace entered from a C/fast frame has no Lua prototype at its initial
  ** stack frame marker. Keep the root prototype available for validating
  ** slots that setup has already represented as pending local cells; nested
  ** Lua frame markers below replace slotpt in the ordinary way.
  */
  if (slotpt == NULL)
    slotpt = trace_startpt_acq(&J->cur);
  lj_assertJ(J->baseslot >= 1+LJ_FR2, "bad baseslot");
  lj_assertJ(J->baseslot == 1+LJ_FR2 || (J->slot[J->baseslot-1] & TREF_FRAME),
	     "baseslot does not point to frame");
  lj_assertJ(nslots <= LJ_MAX_JSLOTS, "slot overflow");
  for (s = 0; s < nslots; s++) {
    TRef tr = J->slot[s];
    if (tr) {
      cTValue *tv = &base[s];
      IRRef ref = tref_ref(tr);
      IRIns *ir = NULL;  /* Silence compiler. */
      lj_assertJ(tv < J->L->top, "slot %d above top of Lua stack", s);
      if (ref || !(tr & (TREF_FRAME | TREF_CONT))) {
	lj_assertJ(ref >= J->cur.nk && ref < J->cur.nins,
		   "slot %d ref %04d out of range", s, ref - REF_BIAS);
	ir = IR(ref);
	lj_assertJ(irt_t(ir->t) == tref_t(tr), "slot %d IR type mismatch", s);
      }
      if (s == 0) {
	lj_assertJ(tref_isfunc(tr), "frame slot 0 is not a function");
      } else if (s == 1) {
	lj_assertJ((tr & ~TREF_FRAME) == 0, "bad frame slot 1");
      } else if ((tr & TREF_FRAME)) {
	GCfunc *fn = gco2func(frame_gc(tv));
	BCReg delta = (BCReg)(tv - frame_prev(tv));
	lj_assertJ(!ref || ir_knum(ir)->u64 == tv->u64,
		   "frame slot %d PC mismatch", s);
	tr = J->slot[s-1];
	ir = IR(tref_ref(tr));
	lj_assertJ(tref_isfunc(tr),
		   "frame slot %d is not a function", s-LJ_FR2);
	lj_assertJ(!tref_isk(tr) || fn == ir_kfunc(ir),
		   "frame slot %d function mismatch", s-LJ_FR2);
	lj_assertJ(s > delta + LJ_FR2 ? (J->slot[s-delta] & TREF_FRAME)
				      : (s == delta + LJ_FR2),
		   "frame slot %d broken chain", s-LJ_FR2);
	slotpt = isluafunc(fn) ? funcproto(fn) : NULL;
	slotbase = s + 1u;
	depth++;
      } else if ((tr & TREF_CONT)) {
	lj_assertJ(!ref || ir_knum(ir)->u64 == tv->u64,
		   "cont slot %d continuation mismatch", s);
	lj_assertJ((J->slot[s+1+LJ_FR2] & TREF_FRAME),
		   "cont slot %d not followed by frame", s);
	depth++;
      } else if ((tr & TREF_KEYINDEX)) {
	lj_assertJ(tref_isint(tr), "keyindex slot %d bad type %d",
				   s, tref_type(tr));
      } else {
	/* Number repr. may differ, but other types must be the same.
	** Pending local-cell promotion records a P32 cell before the
	** interpreter stack slot is physically promoted by compiled code.
	** Local-cell source slots are canonical recorder values.  The VM may
	** keep only the cell storage there, or nil-clear a temporary raw slot,
	** while CGET materializes the value used by later bytecode and exits.
	*/
	int cellsrc = s >= J->baseslot &&
		      rec_check_cellsrc_slot(J, J->pt,
					     (BCReg)(s - J->baseslot));
	if (!cellsrc && s >= slotbase)
	  cellsrc = rec_check_cellsrc_slot(J, slotpt,
					   (BCReg)(s - slotbase));
	lj_assertJ((tvisnumber(tv) ? tref_isnumber(tr) :
		    itype2irt(tv) == tref_type(tr)) ||
		   (cellsrc && (tref_istype(tr, IRT_P32) ||
				tref_istype(tr, IRT_PGC))) ||
		   (tref_istype(tr, IRT_PGC) && s >= J->baseslot &&
		    rec_check_may_pending_celluv(J, (BCReg)(s - J->baseslot))),
		   "slot %d type mismatch: stack type %d vs IR type %d",
		   s, itypemap(tv), tref_type(tr));
	if (!cellsrc && tref_isk(tr)) {  /* Compare constants. */
	  TValue tvk;
	  lj_ir_kvalue(J->L, &tvk, ir);
	  lj_assertJ((tvisnum(&tvk) && tvisnan(&tvk)) ?
		     (tvisnum(tv) && tvisnan(tv)) :
		     lj_obj_equal(tv, &tvk),
		     "slot %d const mismatch: stack %016llx vs IR %016llx",
		     s, tv->u64, tvk.u64);
	}
      }
    }
  }
  lj_assertJ(J->framedepth == depth,
	     "frame depth mismatch %d vs %d", J->framedepth, depth);
}
#endif

/* -- Type handling and specialization ------------------------------------ */

/* Note: these functions return tagged references (TRef). */

/* Specialize a slot to a specific type. Note: slot can be negative! */
static TRef sloadt(jit_State *J, int32_t slot, IRType t, int mode)
{
  /* Caller may set IRT_GUARD in t. */
  TRef ref = emitir_raw(IRT(IR_SLOAD, t), (int32_t)J->baseslot+slot, mode);
  J->base[slot] = ref;
  return ref;
}

/* Specialize a slot to the runtime type. Note: slot can be negative! */
static TRef sload(jit_State *J, int32_t slot)
{
  IRType t = itype2irt(&J->L->base[slot]);
  TRef ref = emitir_raw(IRTG(IR_SLOAD, t), (int32_t)J->baseslot+slot,
			IRSLOAD_TYPECHECK);
  if (irtype_ispri(t)) ref = TREF_PRI(t);  /* Canonicalize primitive refs. */
  /* A side exit can omit unchanged locals from its parent snapshot. Once
  ** the recorder reads such a local it is live. Include it in the frame
  ** extent before a later MOV clears the gap below its destination. */
  if (slot >= (int32_t)J->maxslot) {
    memset(J->base + J->maxslot, 0, ((BCReg)slot - J->maxslot)*sizeof(TRef));
    J->maxslot = (BCReg)slot + 1;
  }
  J->base[slot] = ref;
  return ref;
}

/* Get TRef from slot. Load slot and specialize if not done already. */
#define getslot(J, s)	(J->base[(s)] ? J->base[(s)] : sload(J, (int32_t)(s)))

/* Get TRef for current function. */
static TRef getcurrf(jit_State *J)
{
  if (J->base[-1-LJ_FR2])
    return J->base[-1-LJ_FR2];
  /* Non-base frame functions ought to be loaded already. */
  lj_assertJ(J->baseslot == 1+LJ_FR2, "bad baseslot");
  return sloadt(J, -1-LJ_FR2, IRT_FUNC, IRSLOAD_READONLY);
}

/* Address the current Lua frame when a helper materializes local cells. */
static TRef rec_celluv_base(jit_State *J)
{
  int32_t ofs = ((int32_t)J->baseslot - 1 - LJ_FR2) * 8;
  return ofs ? emitir(IRT(IR_ADD, IRT_PGC), REF_BASE,
		      lj_ir_kintpgc(J, ofs)) : REF_BASE;
}

/* Compare for raw object equality.
** Returns 0 if the objects are the same.
** Returns 1 if they are different, but the same type.
** Returns 2 for two different types.
** Comparisons between primitives always return 1 -- no caller cares about it.
*/
int lj_record_objcmp(jit_State *J, TRef a, TRef b, cTValue *av, cTValue *bv)
{
  int diff = !lj_obj_equal(av, bv);
  if (!tref_isk2(a, b)) {  /* Shortcut, also handles primitives. */
    IRType ta = tref_isinteger(a) ? IRT_INT : tref_type(a);
    IRType tb = tref_isinteger(b) ? IRT_INT : tref_type(b);
    if (ta != tb) {
      /* Widen mixed number/int comparisons to number/number comparison. */
      if (ta == IRT_INT && tb == IRT_NUM) {
	a = emitir(IRTN(IR_CONV), a, IRCONV_NUM_INT);
	ta = IRT_NUM;
      } else if (ta == IRT_NUM && tb == IRT_INT) {
	b = emitir(IRTN(IR_CONV), b, IRCONV_NUM_INT);
      } else {
	return 2;  /* Two different types are never equal. */
      }
    }
    emitir(IRTG(diff ? IR_NE : IR_EQ, ta), a, b);
  }
  return diff;
}

/* Constify a value. Returns 0 for non-representable object types. */
TRef lj_record_constify(jit_State *J, cTValue *o)
{
  if (tvisgcv(o))
    return lj_ir_kgc(J, gcV(o), itype2irt(o));
  else if (tvisint(o))
    return lj_ir_kint(J, intV(o));
  else if (tvisnum(o))
    return lj_ir_knumint(J, numV(o));
  else if (tvisbool(o))
    return TREF_PRI(itype2irt(o));
  else
    return 0;  /* Can't represent lightuserdata (pointless). */
}

/* Emit a VLOAD with the correct type. */
TRef lj_record_vload(jit_State *J, TRef ref, MSize idx, IRType t)
{
  TRef tr = emitir(IRTG(IR_VLOAD, t), ref, idx);
  if (irtype_ispri(t)) tr = TREF_PRI(t);  /* Canonicalize primitives. */
  return tr;
}

/* -- Record loop ops ----------------------------------------------------- */

/* Loop event. */
typedef enum {
  LOOPEV_LEAVE,		/* Loop is left or not entered. */
  LOOPEV_ENTERLO,	/* Loop is entered with a low iteration count left. */
  LOOPEV_ENTER		/* Loop is entered. */
} LoopEvent;

/* Canonicalize slots: convert integers to numbers. */
static void canonicalize_slots(jit_State *J)
{
  BCReg s;
  if (LJ_DUALNUM) return;
  for (s = J->baseslot+J->maxslot-1; s >= 1; s--) {
    TRef tr = J->slot[s];
    if (tref_isinteger(tr) && !(tr & TREF_KEYINDEX)) {
      IRIns *ir = IR(tref_ref(tr));
      if (!(ir->o == IR_SLOAD && (ir->op2 & (IRSLOAD_READONLY))))
	J->slot[s] = emitir(IRTN(IR_CONV), tr, IRCONV_NUM_INT);
    }
  }
}

#if (LJ_TARGET_X64 || LJ_TARGET_ARM64) && LJ_GC64
static LJ_AINLINE int rec_needs_xpoll(jit_State *J)
{
#if LJ_TARGET_ARM64
  /* ARM64 admission requires the full TG poll/profile
  ** check on every trace. Do not rely on activation-time elision yet. */
  UNUSED(J);
  return 1;
#else
  global_State *g = J2G(J);
  /* Keep this policy in step with loop_needs_xpoll(). Optimized self-loops get
  ** their poll next to IR_LOOP; every other trace needs a guarded tail poll so
  ** optimizer-disabled self-links and multi-trace cycles remain interruptible.
  */
  return gc2_n_threads_acq(g) > 1 || gc2_worker_jit_poll_required(g) ||
	 mt_active_or_entering_acq(g)
#if LJ_HASPROFILE
	 || lj_profile_poll_required(g)
#endif
	 ;
#endif
}
#endif

/* Stop recording. */
void lj_record_stop(jit_State *J, TraceLink linktype, TraceNo lnk)
{
#ifdef LUAJIT_ENABLE_TABLE_BUMP
  if (J->retryrec)
    lj_trace_err(J, LJ_TRERR_RETRY);
#endif
  lj_trace_end(J);
  J->cur.linktype = (uint8_t)linktype;
  J->cur.link = (uint16_t)lnk;
  /* Looping back at the same stack level? */
  if (lnk == J->cur.traceno && J->framedepth + J->retdepth == 0) {
    if (J->record_flags & JIT_F_OPT_LOOP)
      goto nocanon;  /* Do not canonicalize or we lose the narrowing. */
    if (J->cur.root)  /* Otherwise ensure we always link to the root trace. */
      J->cur.link = J->cur.root;
  }
  canonicalize_slots(J);
#if (LJ_TARGET_X64 || LJ_TARGET_ARM64) && LJ_GC64
  /* A guard consumes the newest snapshot whose ref is at or before the guard
  ** IR. Publish the terminal continuation snapshot first so the tail XPOLL
  ** cannot inherit the preceding loop-condition exit (which may leave a
  ** numeric loop at an arbitrary iteration when a safepoint closes the gate). */
  lj_snap_add(J);
  emitir_raw(IRTG(IR_XPOLL, IRT_NIL), rec_needs_xpoll(J), 0);
#else
  lj_snap_add(J);
#endif
  goto snapdone;
nocanon:
  /* Note: all loop ops must set J->pc to the following instruction! */
  lj_snap_add(J);  /* Add loop snapshot. */
snapdone:
  J->needsnap = 0;
  J->mergesnap = 1;  /* In case recording continues. */
}

/* Search bytecode backwards for a int/num constant slot initializer. */
static TRef find_kinit(jit_State *J, const BCIns *endpc, BCReg slot, IRType t)
{
  /* This algorithm is rather simplistic and assumes quite a bit about
  ** how the bytecode is generated. It works fine for FORI initializers,
  ** but it won't necessarily work in other cases (e.g. iterator arguments).
  ** It doesn't do anything fancy, either (like backpropagating MOVs).
  */
  const BCIns *pc, *startpc = proto_bc(J->pt);
  for (pc = endpc-1; pc > startpc; pc--) {
    BCIns ins = bc_load_acq(pc);
    BCOp op = bc_op(ins);
    /* First try to find the last instruction that stores to this slot. */
    if (bcmode_a(op) == BCMbase && bc_a(ins) <= slot) {
      return 0;  /* Multiple results, e.g. from a CALL or KNIL. */
    } else if (bcmode_a(op) == BCMdst && bc_a(ins) == slot) {
      if (op == BC_KSHORT || op == BC_KNUM) {  /* Found const. initializer. */
	/* Now try to verify there's no forward jump across it. */
	const BCIns *kpc = pc;
	for (; pc > startpc; pc--) {
	  BCIns branch = bc_load_acq(pc);
	  if (bc_op(branch) == BC_JMP) {
	    const BCIns *target = pc+bc_j(branch)+1;
	    if (target > kpc && target <= endpc)
	      return 0;  /* Conditional assignment. */
	  }
	}
	if (op == BC_KSHORT) {
	  int32_t k = (int32_t)(int16_t)bc_d(ins);
	  return t == IRT_INT ? lj_ir_kint(J, k) : lj_ir_knum(J, (lua_Number)k);
	} else {
	  cTValue *tv = proto_knumtv(J->pt, bc_d(ins));
	  if (t == IRT_INT) {
	    if (tvisint(tv)) {
	      return lj_ir_kint(J, intV(tv));
	    } else {
	      int64_t i64;
	      int32_t k;
	      if (lj_num2int_check(numV(tv), i64, k))  /* -0 is ok here. */
		return lj_ir_kint(J, k);
	    }
	    return 0;  /* Type mismatch. */
	  } else {
	    return lj_ir_knum(J, numberVnum(tv));
	  }
	}
      }
      return 0;  /* Non-constant initializer. */
    }
  }
  return 0;  /* No assignment to this slot found? */
}

/* Load and optionally convert a FORI argument from a slot. */
static TRef fori_load(jit_State *J, BCReg slot, IRType t, int mode)
{
  int conv = (tvisint(&J->L->base[slot]) != (t==IRT_INT)) ? IRSLOAD_CONVERT : 0;
  return sloadt(J, (int32_t)slot,
		t + (((mode & IRSLOAD_TYPECHECK) ||
		      (conv && t == IRT_INT && !(mode >> 16))) ?
		     IRT_GUARD : 0),
		mode + conv);
}

/* Convert FORI argument to expected target type. */
static TRef fori_conv(jit_State *J, TRef tr, IRType t)
{
  if (t == IRT_INT) {
    if (!tref_isinteger(tr))
      return emitir(IRTGI(IR_CONV), tr, IRCONV_INT_NUM|IRCONV_CHECK);
  } else {
    if (!tref_isnum(tr))
      return emitir(IRTN(IR_CONV), tr, IRCONV_NUM_INT);
  }
  return tr;
}

/* Peek before FORI to find a const initializer. Otherwise load from slot. */
static TRef fori_arg(jit_State *J, const BCIns *fori, BCReg slot,
		     IRType t, int mode)
{
  TRef tr = J->base[slot];
  if (tr) {
    tr = fori_conv(J, tr, t);
  } else {
    tr = find_kinit(J, fori, slot, t);
    if (!tr)
      tr = fori_load(J, slot, t, mode);
  }
  return tr;
}

static TRef rec_for_ext_cget(jit_State *J, BCReg slotno, TRef slotref)
{
  const BCIns *pc = J->pc;
  const BCIns *start = proto_bc(J->pt);
  for (; pc > start; pc--) {
    BCIns ins = bc_load_acq(pc-1);
    BCOp op = bc_op(ins);
    if (op == BC_FORI || op == BC_JFORI) {
      BCReg ra = bc_a(ins);
      const BCIns *exitpc = pc - 1 + bc_j(ins) + 1;
      if (J->pc >= exitpc)
	continue;
      if (slotno == ra + FORL_EXT && J->pc > pc - 1) {
	cTValue *tv = &J->L->base[ra];
	if (tvisnumber(&tv[FORL_IDX]) && tvisnumber(&tv[FORL_STOP]) &&
	    tvisnumber(&tv[FORL_STEP]) && !tvismzero(&tv[FORL_STEP]) &&
	    lj_opt_narrow_forl(J, tv) == IRT_INT) {
	  /*
	  ** Source-local CGET decouples the visible loop variable from the
	  ** hidden FORL slots. Side traces that start inside the loop body may
	  ** therefore miss rec_for_loop(), so recover stock's narrowed integer
	  ** shape from the already-recorded CGET value. Do not reload the raw
	  ** stack slot here: exits inside the loop can observe the interpreter's
	  ** advanced FORL slot while slotref still names the visible value.
	  */
	  return fori_conv(J, slotref, IRT_INT);
	}
      }
      return 0;
    }
  }
  return 0;
}

/* Return the direction of the FOR loop iterator.
** It's important to exactly reproduce the semantics of the interpreter.
*/
static int rec_for_direction(cTValue *o)
{
  return (tvisint(o) ? intV(o) : (int32_t)o->u32.hi) >= 0;
}

/* Simulate the runtime behavior of the FOR loop iterator. */
static LoopEvent rec_for_iter(IROp *op, cTValue *o, int isforl)
{
  lua_Number stopv = numberVnum(&o[FORL_STOP]);
  lua_Number idxv = numberVnum(&o[FORL_IDX]);
  lua_Number stepv = numberVnum(&o[FORL_STEP]);
  if (isforl)
    idxv += stepv;
  if (rec_for_direction(&o[FORL_STEP])) {
    if (idxv <= stopv) {
      *op = IR_LE;
      return idxv + 2*stepv > stopv ? LOOPEV_ENTERLO : LOOPEV_ENTER;
    }
    *op = IR_GT; return LOOPEV_LEAVE;
  } else {
    if (stopv <= idxv) {
      *op = IR_GE;
      return idxv + 2*stepv < stopv ? LOOPEV_ENTERLO : LOOPEV_ENTER;
    }
    *op = IR_LT; return LOOPEV_LEAVE;
  }
}

/* Record checks for FOR loop overflow and step direction. */
static void rec_for_check(jit_State *J, IRType t, int dir,
			  TRef stop, TRef step, int init)
{
  if (!tref_isk(step)) {
    /* Non-constant step: need a guard for the direction. */
    TRef zero = (t == IRT_INT) ? lj_ir_kint(J, 0) : lj_ir_knum_zero(J);
    emitir(IRTG(dir ? IR_GE : IR_LT, t), step, zero);
    /* Add hoistable overflow checks for a narrowed FORL index. */
    if (init && t == IRT_INT) {
      if (tref_isk(stop)) {
	/* Constant stop: optimize check away or to a range check for step. */
	int32_t k = IR(tref_ref(stop))->i;
	if (dir) {
	  if (k > 0)
	    emitir(IRTGI(IR_LE), step, lj_ir_kint(J, (int32_t)0x7fffffff-k));
	} else {
	  if (k < 0)
	    emitir(IRTGI(IR_GE), step, lj_ir_kint(J, (int32_t)0x80000000-k));
	}
      } else {
	/* Stop+step variable: need full overflow check. */
	TRef tr = emitir(IRTGI(IR_ADDOV), step, stop);
	emitir(IRTI(IR_USE), tr, 0);  /* ADDOV is weak. Avoid dead result. */
      }
    }
  } else if (init && t == IRT_INT && !tref_isk(stop)) {
    /* Constant step: optimize overflow check to a range check for stop. */
    int32_t k = IR(tref_ref(step))->i;
    k = (int32_t)(dir ? 0x7fffffff : 0x80000000) - k;
    emitir(IRTGI(dir ? IR_LE : IR_GE), stop, lj_ir_kint(J, k));
  }
}

/* Record a FORL instruction. */
static void rec_for_loop(jit_State *J, const BCIns *fori, ScEvEntry *scev,
			 int init)
{
  BCIns initins = bc_load_acq(fori);
  BCReg ra = bc_a(initins);
  cTValue *tv = &J->L->base[ra];
  TRef idx = J->base[ra+FORL_IDX];
  IRType t = idx ? tref_type(idx) :
	     (init || LJ_DUALNUM) ? lj_opt_narrow_forl(J, tv) : IRT_NUM;
  int mode = IRSLOAD_INHERIT +
    ((!LJ_DUALNUM || tvisint(tv) == (t == IRT_INT)) ? IRSLOAD_READONLY : 0);
  TRef stop = fori_arg(J, fori, ra+FORL_STOP, t, mode);
  TRef step = fori_arg(J, fori, ra+FORL_STEP, t, mode);
  int tc, dir = rec_for_direction(&tv[FORL_STEP]);
  lj_assertJ(bc_op(initins) == BC_FORI || bc_op(initins) == BC_JFORI,
	     "bad bytecode %d instead of FORI/JFORI", bc_op(initins));
  scev->t.irt = t;
  scev->dir = dir;
  scev->stop = tref_ref(stop);
  scev->step = tref_ref(step);
  rec_for_check(J, t, dir, stop, step, init);
  scev->start = tref_ref(find_kinit(J, fori, ra+FORL_IDX, IRT_INT));
  tc = (LJ_DUALNUM &&
	!(scev->start && irref_isk(scev->stop) && irref_isk(scev->step) &&
	  tvisint(&tv[FORL_IDX]) == (t == IRT_INT))) ?
	IRSLOAD_TYPECHECK : 0;
  if (tc) {
    J->base[ra+FORL_STOP] = stop;
    J->base[ra+FORL_STEP] = step;
  }
  if (!idx)
    idx = fori_load(J, ra+FORL_IDX, t,
		    IRSLOAD_INHERIT + tc + (J->scev.start << 16));
  if (!init)
    J->base[ra+FORL_IDX] = idx = emitir(IRT(IR_ADD, t), idx, step);
#if LJ_TARGET_ARM64 && defined(LUAJIT_MT_ARM64_JIT_EXPERIMENTAL)
  /* A first-side trace can reach this update from a body continuation before
  ** its parent FORL range guard. Re-establish the constant-step stop bound
  ** before the update result is consumed by the loop comparison. */
  if (!init && J->parent && t == IRT_INT && tref_isk(step) &&
      tref_isint(step) && IR(tref_ref(step))->i != 0) {
    GCtrace *parent = rec_traceref_live(J, J->parent);
    if (parent && bc_op(trace_startins_acq(parent)) == BC_FORL)
      rec_for_check(J, t, dir, stop, step, 1);
  }
#endif
  J->base[ra+FORL_EXT] = idx;
  scev->idx = tref_ref(idx);
  setmref(scev->pc, fori);
  J->maxslot = ra+FORL_EXT+1;
}

/* Record FORL/JFORL or FORI/JFORI. */
static LoopEvent rec_for(jit_State *J, const BCIns *fori, int isforl)
{
  BCIns initins = bc_load_acq(fori);
  BCReg ra = bc_a(initins);
  TValue *tv = &J->L->base[ra];
  TRef *tr = &J->base[ra];
  IROp op;
  LoopEvent ev;
  TRef stop;
  IRType t;
  /* Avoid semantic mismatches and always failing guards. */
  if ((tvisnum(&tv[FORL_IDX]) && tvisnan(&tv[FORL_IDX])) ||
      (tvisnum(&tv[FORL_STOP]) && tvisnan(&tv[FORL_STOP])) ||
      (tvisnum(&tv[FORL_STEP]) && tvisnan(&tv[FORL_STEP])) ||
      tvismzero(&tv[FORL_STEP]))
    lj_trace_err(J, LJ_TRERR_GFAIL);
  if (isforl) {  /* Handle FORL/JFORL opcodes. */
    TRef idx = tr[FORL_IDX];
    if (mref(J->scev.pc, const BCIns) == fori && tref_ref(idx) == J->scev.idx) {
      t = J->scev.t.irt;
      stop = J->scev.stop;
      idx = emitir(IRT(IR_ADD, t), idx, J->scev.step);
      tr[FORL_EXT] = tr[FORL_IDX] = idx;
    } else {
      ScEvEntry scev;
      rec_for_loop(J, fori, &scev, 0);
      t = scev.t.irt;
      stop = scev.stop;
    }
  } else {  /* Handle FORI/JFORI opcodes. */
    BCReg i;
    lj_meta_for(J->L, tv);
    t = (LJ_DUALNUM || tref_isint(tr[FORL_IDX])) ? lj_opt_narrow_forl(J, tv) :
						   IRT_NUM;
    for (i = FORL_IDX; i <= FORL_STEP; i++) {
      if (!tr[i]) sload(J, ra+i);
      lj_assertJ(tref_isnumber_str(tr[i]), "bad FORI argument type");
      if (tref_isstr(tr[i]))
	tr[i] = emitir(IRTG(IR_STRTO, IRT_NUM), tr[i], 0);
      tr[i] = fori_conv(J, tr[i], t);
    }
    tr[FORL_EXT] = tr[FORL_IDX];
    stop = tr[FORL_STOP];
    rec_for_check(J, t, rec_for_direction(&tv[FORL_STEP]),
		  stop, tr[FORL_STEP], 1);
  }

  ev = rec_for_iter(&op, tv, isforl);
  if (ev == LOOPEV_LEAVE) {
    J->maxslot = ra+FORL_EXT+1;
    J->pc = fori+1;
  } else {
    J->maxslot = ra;
    J->pc = fori+bc_j(initins)+1;
  }
  lj_snap_add(J);

  emitir(IRTG(op, t), tr[FORL_IDX], stop);

  if (ev == LOOPEV_LEAVE) {
    J->maxslot = ra;
    J->pc = fori+bc_j(initins)+1;
  } else {
    J->maxslot = ra+FORL_EXT+1;
    J->pc = fori+1;
  }
  J->needsnap = 1;
  return ev;
}

/* Record ITERL/JITERL. */
static LoopEvent rec_iterl(jit_State *J, const BCIns iterins)
{
  BCReg ra = bc_a(iterins);
  if (!tref_isnil(getslot(J, ra))) {  /* Looping back? */
    J->base[ra-1] = J->base[ra];  /* Copy result of ITERC to control var. */
    J->maxslot = ra-1+bc_b(bc_load_acq(J->pc-1));
    J->pc += bc_j(iterins)+1;
    return LOOPEV_ENTER;
  } else {
    J->maxslot = ra-3;
    J->pc++;
    return LOOPEV_LEAVE;
  }
}

/* Record LOOP/JLOOP. Now, that was easy. */
static LoopEvent rec_loop(jit_State *J, BCReg ra, int skip)
{
  if (ra < J->maxslot) J->maxslot = ra;
  J->pc += skip;
  return LOOPEV_ENTER;
}

/* Check if a loop repeatedly failed to trace because it didn't loop back. */
static int innerloopleft(jit_State *J, const BCIns *pc)
{
  ptrdiff_t i;
  for (i = 0; i < PENALTY_SLOTS; i++)
    if (mref(J->penalty[i].pc, const BCIns) == pc) {
      if ((J->penalty[i].reason == LJ_TRERR_LLEAVE ||
	   J->penalty[i].reason == LJ_TRERR_LINNER) &&
	  J->penalty[i].val >= 2*PENALTY_MIN)
	return 1;
      break;
    }
  return 0;
}

static GCtrace *rec_traceref_live(jit_State *J, TraceNo traceno)
{
  global_State *g = J2G(J);
  GCtrace *T;
  /* Recording can fail closed and retry from bytecode. It must never park the
  ** recorder token behind an exclusive trace-body reclaimer. */
  if (LJ_UNLIKELY(!lj_gc2_smr_read_try(g)))
    lj_trace_err(J, LJ_TRERR_SMRRETRY);
  T = traceref_safe(J, traceno);
  if (LJ_UNLIKELY(!trace_runnable_acq(T, traceno))) {
    lj_gc2_smr_read_leave(g);
    lj_trace_err(J, LJ_TRERR_RETRY);
  }
  lj_gc2_smr_read_leave(g);
  return T;
}

static int rec_builtin_name_eq(GCstr *name, const char *lit, size_t len)
{
  const char *s;
  size_t i;
  if (name->len != len)
    return 0;
  s = strdata(name);
  for (i = 0; i < len; i++)
    if (s[i] != lit[i])
      return 0;
  return 1;
}

static int rec_proto_table_compound_shift(GCproto *pt)
{
  GCstr *name;
  if (pt == NULL || pt->firstline != ~(BCLine)0)
    return 0;
  name = proto_chunkname_acq(pt);
  return rec_builtin_name_eq(name, "remove", 6) ||
	 rec_builtin_name_eq(name, "move", 4);
}

static int rec_proto_has_loop(GCproto *pt)
{
  const BCIns *pc, *end;
  if (pt == NULL)
    return 0;
  pc = proto_bc(pt);
  end = pc + pt->sizebc;
  for (; pc < end; pc++) {
    BCOp op = bc_op(bc_load_acq(pc));
    if (op == BC_FORL || op == BC_ITERL || op == BC_ITERN || op == BC_LOOP ||
	op == BC_JFORL || op == BC_JITERL || op == BC_JLOOP)
      return 1;
  }
  return 0;
}

static int rec_local_cell_entry_nyi(jit_State *J)
{
  return J->pt && proto_cellops(J->pt) && rec_proto_has_loop(J->pt);
}

/* Handle the case when an interpreted loop op is hit. */
static void rec_loop_interp(jit_State *J, const BCIns *pc, LoopEvent ev)
{
  if (J->parent == 0 && J->exitno == 0) {
    if (pc == J->startpc && J->framedepth + J->retdepth == 0) {
      if (bc_op(J->cur.startins) == BC_ITERN) return;  /* See rec_itern(). */
      /* Same loop? */
      if (ev == LOOPEV_LEAVE)  /* Must loop back to form a root trace. */
	lj_trace_err(J, LJ_TRERR_LLEAVE);
      lj_record_stop(J, LJ_TRLINK_LOOP, J->cur.traceno);  /* Looping trace. */
    } else if (ev != LOOPEV_LEAVE) {  /* Entering inner loop? */
      /* It's usually better to abort here and wait until the inner loop
      ** is traced. But if the inner loop repeatedly didn't loop back,
      ** this indicates a low trip count. In this case try unrolling
      ** an inner loop even in a root trace. But it's better to be a bit
      ** more conservative here and only do it for very short loops.
      */
      if (bc_j(bc_load_acq(pc)) != -1 && !innerloopleft(J, pc))
	lj_trace_err(J, LJ_TRERR_LINNER);  /* Root trace hit an inner loop. */
      if ((ev != LOOPEV_ENTERLO &&
	   J->loopref && J->cur.nins - J->loopref > 24) || --J->loopunroll < 0)
	lj_trace_err(J, LJ_TRERR_LUNROLL);  /* Limit loop unrolling. */
      J->loopref = J->cur.nins;
    }
  } else if (ev != LOOPEV_LEAVE) {  /* Side trace enters an inner loop. */
    J->loopref = J->cur.nins;
    if (--J->loopunroll < 0)
      lj_trace_err(J, LJ_TRERR_LUNROLL);  /* Limit loop unrolling. */
  }  /* Side trace continues across a loop that's left or not entered. */
}

/* Handle the case when an already compiled loop op is hit. */
static void rec_loop_jit(jit_State *J, TraceNo lnk, LoopEvent ev)
{
  if (J->parent == 0 && J->exitno == 0) {  /* Root trace hit an inner loop. */
    /* Better let the inner loop spawn a side trace back here. */
    lj_trace_err(J, LJ_TRERR_LINNER);
  } else if (ev != LOOPEV_LEAVE) {  /* Side trace enters a compiled loop. */
    J->instunroll = 0;  /* Cannot continue across a compiled loop op. */
    if (J->pc == J->startpc && J->framedepth + J->retdepth == 0)
      lj_record_stop(J, LJ_TRLINK_LOOP, J->cur.traceno);  /* Form extra loop. */
	else {
      (void)rec_traceref_live(J, lnk);
      lj_record_stop(J, LJ_TRLINK_ROOT, lnk);  /* Link to the loop. */
    }
  }  /* Side trace continues across a loop that's left or not entered. */
}

/* Record ITERN. */
static LoopEvent rec_itern(jit_State *J, BCReg ra, BCReg rb)
{
#if LJ_BE
  /* YAGNI: Disabled on big-endian due to issues with lj_vm_next,
  ** IR_HIOP, RID_RETLO/RID_RETHI and ra_destpair.
  */
  UNUSED(ra); UNUSED(rb);
  setintV(&J->errinfo, (int32_t)BC_ITERN);
  lj_trace_err_info(J, LJ_TRERR_NYIBC);
#else
  RecordIndex ix;
  if (J->pt && proto_cellops(J->pt)) {
    setintV(&J->errinfo, (int32_t)BC_ITERN);
    lj_trace_err_info(J, LJ_TRERR_NYIBC);
  }
  /* Since ITERN is recorded at the start, we need our own loop detection. */
  if (J->pc == J->startpc &&
      J->framedepth + J->retdepth == 0 && J->parent == 0 && J->exitno == 0) {
    IRRef ref = REF_FIRST + LJ_HASPROFILE;
#ifdef LUAJIT_ENABLE_CHECKHOOK
    ref += 3;
#endif
    if (J->cur.nins > ref ||
       (LJ_HASPROFILE && J->cur.nins == ref && J->cur.ir[ref-1].o != IR_PROF)) {
      J->instunroll = 0;  /* Cannot continue unrolling across an ITERN. */
      lj_record_stop(J, LJ_TRLINK_LOOP, J->cur.traceno);  /* Looping trace. */
      return LOOPEV_ENTER;
    }
  }
  J->maxslot = ra;
  lj_snap_add(J);  /* Required to make JLOOP the first ins in a side-trace. */
  ix.tab = getslot(J, ra-2);
  ix.key = J->base[ra-1] ? J->base[ra-1] :
	   sloadt(J, (int32_t)(ra-1), IRT_GUARD|IRT_INT,
		  IRSLOAD_TYPECHECK|IRSLOAD_KEYINDEX);
  copyTV(J->L, &ix.tabv, &J->L->base[ra-2]);
  copyTV(J->L, &ix.keyv, &J->L->base[ra-1]);
  ix.idxchain = (rb < 3);  /* Omit value type check, if unused. */
  ix.mobj = 1;  /* We need the next index, too. */
  J->maxslot = ra + lj_record_next(J, &ix);
  J->needsnap = 1;
  if (!tref_isnil(ix.key)) {  /* Looping back? */
    J->base[ra-1] = ix.mobj | TREF_KEYINDEX;  /* Control var has next index. */
    J->base[ra] = ix.key;
    J->base[ra+1] = ix.val;
    J->pc += bc_j(bc_load_acq(J->pc+1))+2;
    return LOOPEV_ENTER;
  } else {
    J->maxslot = ra-3;
    J->pc += 2;
    return LOOPEV_LEAVE;
  }
#endif
}

/* Record ISNEXT. */
static void rec_isnext(jit_State *J, BCReg ra)
{
  cTValue *b = &J->L->base[ra-3];
  if (tvisfunc(b) && funcV(b)->c.ffid == FF_next &&
      tvistab(b+1) && tvisnil(b+2)) {
    /* These checks are folded away for a compiled pairs(). */
    TRef func = getslot(J, ra-3);
    TRef trid = emitir(IRT(IR_FLOAD, IRT_U8), func, IRFL_FUNC_FFID);
    emitir(IRTGI(IR_EQ), trid, lj_ir_kint(J, FF_next));
    (void)getslot(J, ra-2); /* Type check for table. */
    (void)getslot(J, ra-1); /* Type check for nil key. */
    J->base[ra-1] = lj_ir_kint(J, 0) | TREF_KEYINDEX;
    J->maxslot = ra;
  } else {  /* Abort trace. Interpreter will despecialize bytecode. */
    lj_trace_err(J, LJ_TRERR_RECERR);
  }
}

/* -- Record profiler hook checks ----------------------------------------- */

#if LJ_HASPROFILE

/* Need to insert profiler hook check? */
static int rec_profile_need(jit_State *J, GCproto *pt, const BCIns *pc,
                            uint32_t mode)
{
  GCproto *ppt;
  lj_assertJ(mode == 'f' || mode == 'l', "bad profiler mode %c", mode);
  if (!pt)
    return 0;
  ppt = J->prev_pt;
  J->prev_pt = pt;
  if (pt != ppt && ppt) {
    J->prev_line = -1;
    return 1;
  }
  if (mode == 'l') {
    BCLine line = lj_debug_line(pt, proto_bcpos(pt, pc));
    BCLine pline = J->prev_line;
    J->prev_line = line;
    if (pline != line)
      return 1;
  }
  return 0;
}

static void rec_profile_ins(jit_State *J, const BCIns *pc)
{
  uint32_t mode = jit_profile_mode_acq(J);
  if (mode && rec_profile_need(J, J->pt, pc, mode)) {
    emitir(IRTG(IR_PROF, IRT_NIL), 0, 0);
    lj_snap_add(J);
  }
}

static void rec_profile_ret(jit_State *J)
{
  if (jit_profile_mode_acq(J) == 'f') {
    emitir(IRTG(IR_PROF, IRT_NIL), 0, 0);
    J->prev_pt = NULL;
    lj_snap_add(J);
  }
}

#endif

/* -- Record calls and returns -------------------------------------------- */

/* Check whether a called function value was created by same-trace FNEW. */
static int rec_call_same_trace_fnew(jit_State *J, GCproto *pt, TRef tr)
{
  IRRef ref = tref_ref(tr);
  IRIns *call;
  if (ref < REF_FIRST)
    return 0;
  call = IR(ref);
  if (call->o != IR_CALLA || call->op1 < REF_FIRST ||
      (call->op2 != IRCALL_lj_func_newL_gc_forjit &&
       call->op2 != IRCALL_lj_func_newL_gc1num_forjit))
    return 0;
  ref = call->op1;
  while (ref >= REF_FIRST) {
    IRIns *arg = IR(ref);
    if (arg->o != IR_CARG)
      return 0;
    if (arg->op1 == REF_BASE && irref_isk(arg->op2)) {
      IRIns *ptref = IR(arg->op2);
      if (ptref->o == IR_KGC)
	return ir_kgc(ptref) == obj2gco(pt);
      return (ptref->o == IR_KPTR || ptref->o == IR_KKPTR) &&
	     ir_kptr(ptref) == pt;
    }
    ref = arg->op1;
  }
  return 0;
}

/* Collect a C call's argument refs from the right-associated IR_CARG tree. */
static int rec_call_argrefs(jit_State *J, IRRef ref, IRRef *args, int maxargs)
{
  IRRef rev[8];
  int n = 0, i;
  for (;;) {
    if (ref >= REF_FIRST) {
      IRIns *ir = IR(ref);
      if (ir->o == IR_CARG) {
	if (n >= maxargs)
	  return -1;
	rev[n++] = ir->op2;
	ref = ir->op1;
	continue;
      }
    }
    if (n >= maxargs)
      return -1;
    rev[n++] = ref;
    break;
  }
  for (i = 0; i < n; i++)
    args[i] = rev[n-1-i];
  return n;
}

typedef struct RecFnew1NumUV {
  IRRef callref;
  TRef value;
  uint32_t uv;
} RecFnew1NumUV;

/* Decode the narrow helper used for one numeric local-cell upvalue. */
static int rec_fnew1num_call_info(jit_State *J, GCproto *pt, TRef tr,
				  IRRef *callrefp, TRef *valuep)
{
  IRRef ref = tref_ref(tr);
  IRRef args[5];
  IRIns *call, *ptref, *slotref, *valref;
  uint32_t v;
  if (ref < REF_FIRST)
    return 0;
  call = IR(ref);
  if (call->o != IR_CALLA ||
      call->op2 != IRCALL_lj_func_newL_gc1num_forjit)
    return 0;
  if (rec_call_argrefs(J, call->op1, args, 5) != 5)
    return 0;
  if (args[0] != REF_BASE || !irref_isk(args[1]) || !irref_isk(args[3]))
    return 0;
  ptref = IR(args[1]);
  if (ptref->o == IR_KGC) {
    if (ir_kgc(ptref) != obj2gco(pt))
      return 0;
  } else if (!((ptref->o == IR_KPTR || ptref->o == IR_KKPTR) &&
	       ir_kptr(ptref) == pt)) {
    return 0;
  }
  if (pt->sizeuv != 1 || !proto_celluv(pt))
    return 0;
  v = proto_uv(pt)[0];
  if (!(v & PROTO_UV_LOCAL))
    return 0;
  slotref = IR(args[3]);
  if (slotref->o != IR_KINT || (BCReg)slotref->i != (BCReg)(v & 0xff))
    return 0;
  valref = IR(args[4]);
  if (!irt_isnum(valref->t))
    return 0;
  *callrefp = ref;
  *valuep = TREF(args[4], IRT_NUM);
  return 1;
}

static int rec_fnew1num_ir_call_after(jit_State *J, IRRef callref)
{
  int op;
  for (op = IR_CALLN; op <= IR_CALLXS; op++) {
    IRRef ref;
    for (ref = J->chain[op]; ref; ref = IR(ref)->prev)
      if (ref > callref)
	return 1;
  }
  return 0;
}

static int rec_fnew1num_bc_call_before_pc(jit_State *J)
{
  const BCIns *pc, *start = proto_bc(J->pt);
  for (pc = start; pc < J->pc; pc++) {
    BCOp op = bc_op(bc_load_acq(pc));
    if (op >= BC_CALLM && op <= BC_ITERN)
      return 1;
  }
  return 0;
}

static int rec_fnew1num_ustore_after(jit_State *J, IRRef callref)
{
  IRRef ref;
  for (ref = J->chain[IR_USTORE]; ref; ref = IR(ref)->prev)
    if (ref > callref)
      return 1;
  return 0;
}

static int rec_fnew1num_current_uv(jit_State *J, uint32_t uv, GCupval *uvp,
				   RecFnew1NumUV *out)
{
  IRRef callref;
  TRef value;
  if (uv != 0 || !uvp->closed || uvval(uvp) != &uvp->tv)
    return 0;
  if (!rec_fnew1num_call_info(J, J->pt, getcurrf(J),
			      &callref, &value))
    return 0;
  if (rec_fnew1num_bc_call_before_pc(J) ||
      rec_fnew1num_ir_call_after(J, callref))
    return 0;
  out->callref = callref;
  out->value = value;
  out->uv = (uv << 8) | (hashrot(uvp->dhash, uvp->dhash + HASH_BIAS) & 0xff);
  return 1;
}

/* Specialize to the runtime value of the called function or its prototype. */
static TRef rec_call_specialize(jit_State *J, GCfunc *fn, TRef tr)
{
  TRef kfunc;
  if (isluafunc(fn)) {
    GCproto *pt = funcproto(fn);
    /* Same-trace FNEW helpers carry the prototype as a constant argument, so
    ** every runtime closure produced by that helper has this layout. Keep the
    ** dynamic function TRef for closure identity and upvalue cell semantics, but
    ** do not reload func.pc just to prove what the helper call already fixes.
    */
    if (rec_call_same_trace_fnew(J, pt, tr)) {
      setintV(&J->errinfo, BC_CALL);
      lj_trace_err_info(J, LJ_TRERR_NYIBC);
    }
    /* Too many closures created: specialize only by prototype, not identity. */
    if (proto_flags_acq(pt) >= PROTO_CLC_POLY) {
      TRef trpt = emitir(IRT(IR_FLOAD, IRT_PGC), tr, IRFL_FUNC_PC);
      emitir(IRTG(IR_EQ, IRT_PGC), trpt, lj_ir_kptr(J, proto_bc(pt)));
      (void)lj_ir_kgc(J, obj2gco(pt), IRT_PROTO);  /* Prevent GC of proto. */
      return tr;
    }
  } else {
    /* Don't specialize to non-monomorphic builtins. */
    switch (fn->c.ffid) {
    case FF_coroutine_wrap_aux:
    case FF_string_gmatch_aux:
      /* NYI: io_file_iter doesn't have an ffid, yet. */
      {  /* Specialize to the ffid. */
	TRef trid = emitir(IRT(IR_FLOAD, IRT_U8), tr, IRFL_FUNC_FFID);
	emitir(IRTGI(IR_EQ), trid, lj_ir_kint(J, fn->c.ffid));
      }
      return tr;
    default:
      /* NYI: don't specialize to non-monomorphic C functions. */
      break;
    }
  }
  /* Otherwise specialize to the function (closure) value itself. */
  kfunc = lj_ir_kfunc(J, fn);
  emitir(IRTG(IR_EQ, IRT_FUNC), tr, kfunc);
  return kfunc;
}

#if LJ_TARGET_ARM64 && defined(LUAJIT_MT_ARM64_JIT_EXPERIMENTAL)
/* Recorder-side source check for the bounded CALL -> CALLM argument window.
** Result identity and values remain the independent admission gates' job. */
static int rec_arm64_leaf_callm_pair(const GCproto *pt,
					     const BCIns *producer,
					     MSize nresults)
{
	uintptr_t pc = (uintptr_t)producer, lo, hi;
	BCIns call, next;
	if (!pt || !producer || nresults < 1u ||
	    nresults > LJ_TRACE_ARM64_LUA_LEAF_MAX_RESULTS) return 0;
	lo = (uintptr_t)proto_bc(pt);
	hi = (uintptr_t)(proto_bc(pt)+pt->sizebc);
	if (pc < lo || pc >= hi || pc-lo >= pt->sizebc*sizeof(BCIns) ||
	    hi-pc < 2u*sizeof(BCIns)) return 0;
	call = (BCIns)la_load32_acq((const uint32_t *)producer);
	next = (BCIns)la_load32_acq((const uint32_t *)(producer+1));
	return bc_op(call) == BC_CALL && bc_b(call) == 0u && bc_c(call) > 0u &&
	       bc_op(next) == BC_CALLM && bc_b(next) == 2u && bc_c(next) == 0u &&
	       bc_a(call) == bc_a(next)+1u+LJ_FR2 &&
	       (MSize)bc_a(call)+nresults <= pt->framesize+
	         (bc_c(call) == 1u ? LJ_FR2 : 0u) &&
	       (MSize)bc_a(next)+1u+LJ_FR2+nresults <= pt->framesize+
	         (bc_c(call) == 1u ? LJ_FR2 : 0u) &&
	       1u+LJ_FR2+(MSize)bc_a(call)+nresults < LJ_MAX_JSLOTS;
}

static int rec_arm64_leaf_callm_consumer(const GCproto *pt,
					 const BCIns *consumer, MSize nresults)
{
	uintptr_t pc = (uintptr_t)consumer, lo, hi;
	if (!pt || !consumer || nresults < 1u ||
	    nresults > LJ_TRACE_ARM64_LUA_LEAF_MAX_RESULTS) return 0;
	lo = (uintptr_t)proto_bc(pt);
	hi = (uintptr_t)(proto_bc(pt)+pt->sizebc);
	if (pc < lo || pc >= hi || pc-lo < sizeof(BCIns)) return 0;
	return rec_arm64_leaf_callm_pair(pt,
		(const BCIns *)(pc-sizeof(BCIns)), nresults);
}
#endif

/* Record call setup. */
static void rec_call_setup(jit_State *J, BCReg func, ptrdiff_t nargs)
{
  RecordIndex ix;
  TValue *functv = &J->L->base[func];
  TRef kfunc, *fbase = &J->base[func];
  ptrdiff_t i;
#if LJ_HASJIT_FFI_CALLXS
  int shared_cdata_call = 0;
#endif
  (void)getslot(J, func); /* Ensure func has a reference. */
  for (i = 1; i <= nargs; i++)
    (void)getslot(J, func+LJ_FR2+i);  /* Ensure all args have a reference. */
  if (!tref_isfunc(fbase[0])) {  /* Resolve __call metamethod. */
    ix.tab = fbase[0];
    copyTV(J->L, &ix.tabv, functv);
#if LJ_HASJIT_FFI_CALLXS
    shared_cdata_call = tref_iscdata(ix.tab) &&
	lj_record_mt_runtime_shared(J2G(J), J->L);
#endif
    if (!lj_record_mm_lookup(J, &ix, MM_call) || !tref_isfunc(ix.mobj))
      lj_trace_err(J, LJ_TRERR_NOMM);
    for (i = ++nargs; i > LJ_FR2; i--)  /* Shift arguments up. */
      fbase[i+LJ_FR2] = fbase[i+LJ_FR2-1];
    fbase[2] = fbase[0];
    fbase[0] = ix.mobj;  /* Replace function. */
    functv = &ix.mobjv;
  }
#if LJ_TARGET_ARM64 && defined(LUAJIT_MT_ARM64_JIT_EXPERIMENTAL)
  if (isluafunc(funcV(functv)) && lj_trace_arm64_lua_leaf(funcV(functv))) {
    const GCproto *leaf = funcproto(funcV(functv));
    MSize nresults = lj_trace_arm64_lua_leaf_nresults(funcV(functv));
    int iterator = bc_op(J->cur.startins) == BC_ITERL;
    int tail_root = bc_op(J->cur.startins) == BC_FUNCF &&
                    J->framedepth == 0 && bc_op(*J->pc) == BC_CALLT;
    int tail_forward = !tail_root && J->fn && isluafunc(J->fn) &&
      J->pt == funcproto(J->fn) && bc_op(*J->pc) == BC_CALLMT &&
      bc_b(*J->pc) == 0u && bc_c(*J->pc) == 0u &&
      func == bc_a(*J->pc) && nargs >= 0 &&
      lj_trace_arm64_lua_leaf_forward_call(
        J->fn, isluafunc(funcV(functv)) ? funcV(functv) : NULL,
        (MSize)nargs) &&
      J->maxslot == (MSize)func+1u+LJ_FR2+(MSize)nargs;
    int open_producer = !tail_root && bc_op(*J->pc) == BC_CALL &&
      bc_b(*J->pc) == 0u &&
      nresults <= LJ_TRACE_ARM64_LUA_LEAF_MAX_RESULTS &&
      rec_arm64_leaf_callm_pair(J->pt, J->pc, nresults);
    int open_consumer = !tail_root && bc_op(*J->pc) == BC_CALLM &&
      bc_b(*J->pc) == 2u && bc_c(*J->pc) == 0u &&
      rec_arm64_leaf_callm_consumer(J->pt, J->pc, (MSize)nargs);
    LJArm64IteratorSource iter;
    if (iterator && (J->framedepth || nargs != 2 || nresults != 1u ||
        leaf->numparams != 2u || (leaf->flags & PROTO_VARARG) ||
        !lj_asm_arm64_iterl_tuple(J->pt, trace_startpc_acq(&J->cur),
                                J->cur.startins, J->cur.startins, 1, &iter) ||
        J->pc != proto_bc(J->pt)+iter.call_pc || *J->pc != iter.callins ||
        func != iter.base))
      lj_trace_err(J, LJ_TRERR_NYIBC);
    /* Preserve the incoming arguments for identity guards and child exits.
    ** LOOP must copy this map with the same substitutions as the child. */
    if ((!iterator && bc_op(J->cur.startins) != BC_FORL &&
	 (bc_op(J->cur.startins) != BC_FUNCF || J->framedepth != 0)) ||
	J->framedepth > (tail_forward ? 2 : 1) ||
        (!iterator && bc_op(*J->pc) != BC_CALL && !open_consumer &&
         !tail_root && !tail_forward) || !nresults ||
        (tail_root || tail_forward ?
           (nresults != 1u || bc_b(*J->pc) != 0u) :
         (open_producer ? bc_b(*J->pc) != 0u :
          (!open_consumer && bc_b(*J->pc) != nresults+1u))) ||
        (nresults > 1u && J->framedepth != 0) ||
        (nresults > LJ_TRACE_ARM64_LUA_LEAF_MAX_RESULTS ||
         (nresults > 2u && !open_producer)) ||
        (!open_consumer && !tail_forward &&
         (!bc_c(*J->pc) || bc_c(*J->pc) != nargs+1)) ||
        (tail_root ? (MSize)bc_a(*J->pc)+1u+LJ_FR2 > J->pt->framesize :
        (tail_forward ?
         (MSize)bc_a(*J->pc)+1u+LJ_FR2+(MSize)nargs > J->maxslot :
        (open_consumer ? (MSize)bc_a(*J->pc)+nargs+1u+LJ_FR2 :
         (MSize)bc_a(*J->pc)+bc_c(*J->pc)+LJ_FR2) >
          J->pt->framesize+(open_consumer && J->pc > proto_bc(J->pt) &&
            bc_c((BCIns)la_load32_acq((const uint32_t *)(J->pc-1u))) == 1u ?
            LJ_FR2 : 0u))) ||
        (open_consumer && (nargs < 1 ||
         (MSize)nargs > LJ_TRACE_ARM64_LUA_LEAF_MAX_RESULTS ||
         nresults != 1u)) ||
        (open_producer ? (MSize)bc_a(*J->pc)+nresults >
         J->pt->framesize+(bc_c(*J->pc) == 1u ? LJ_FR2 : 0u) :
         (!tail_root && !tail_forward && !open_consumer &&
          (MSize)bc_a(*J->pc)+bc_b(*J->pc)-1u+LJ_FR2 >
	       J->pt->framesize)))
      lj_trace_err(J, LJ_TRERR_NYIBC);
    lj_snap_add(J);
    J->mergesnap = 0;
  }
  {
    uint32_t ffid = lj_func_ffid_acq(funcV(functv));
    int math_unary = ffid == FF_math_floor || ffid == FF_math_ceil ||
                     ffid == FF_math_sqrt || ffid == FF_math_abs;
    int math_minmax = ffid == FF_math_min || ffid == FF_math_max;
    if (math_unary || math_minmax) {
      BCIns call = (BCIns)la_load32_acq((const uint32_t *)J->pc);
      unsigned callargs;
      if (bc_op(call) == BC_CALL && bc_c(call) != 0)
        callargs = bc_c(call)-1u;
      else if (bc_op(call) == BC_CALLM)
        callargs = bc_c(call)+1u;
      else
        lj_trace_err(J, LJ_TRERR_NYIFFU);
      /* Keep the exact scalar argument and caller return available if a
      ** checked floor/ceil narrowing exits back through the original CALL. */
      if (!J->pt || (bc_op(J->cur.startins) != BC_LOOP &&
                      bc_op(J->cur.startins) != BC_FORL) ||
          J->framedepth != 0 ||
          (math_unary && (nargs != 1 || callargs != 1)) ||
          (math_minmax && (nargs < 1 || callargs != nargs)) ||
          bc_b(call) > 2)
        lj_trace_err(J, LJ_TRERR_NYIFFU);
      lj_snap_add(J);
      J->mergesnap = 0;
    }
  }
  if (lj_func_ffid_acq(funcV(functv)) == FF_rawset) {
    /* A refused rooted raw store must replay this exact caller CALL with all
    ** three arguments. Preserve this snapshot before installing the C frame. */
    if (!J->pt || J->framedepth != 0 || nargs != 3 ||
        bc_op(*J->pc) != BC_CALL || bc_c(*J->pc) != 4 ||
        (bc_b(*J->pc) != 1 && bc_b(*J->pc) != 2))
      lj_trace_err(J, LJ_TRERR_NYIFFU);
    lj_snap_add(J);
    J->mergesnap = 0;
  }
#endif
  kfunc = rec_call_specialize(J, funcV(functv), fbase[0]);
  fbase[0] = kfunc;
  fbase[1] = TREF_FRAME;
  J->maxslot = (BCReg)nargs;
#if LJ_HASJIT_FFI_CALLXS
  if (shared_cdata_call) {
    GCfunc *sampled = funcV(functv);
    J->pending_cdata_call_pc = J->pc;
    J->pending_cdata_call_pt = J->pt;
    J->pending_cdata_call_func = func;
    if (isluafunc(sampled) && !tref_isk(kfunc)) {
      J->pending_cdata_call_target = (uintptr_t)(void *)funcproto(sampled);
      J->pending_cdata_call_kind = JIT_CDATA_CALL_PROTO;
    } else if (!isluafunc(sampled) &&
               (sampled->c.ffid == FF_coroutine_wrap_aux ||
                sampled->c.ffid == FF_string_gmatch_aux)) {
      J->pending_cdata_call_target = sampled->c.ffid;
      J->pending_cdata_call_kind = JIT_CDATA_CALL_FFID;
    } else {
      J->pending_cdata_call_target = (uintptr_t)(void *)sampled;
      J->pending_cdata_call_kind = JIT_CDATA_CALL_EXACT;
    }
  }
#endif
}

/* Record call. */
void lj_record_call(jit_State *J, BCReg func, ptrdiff_t nargs)
{
  rec_call_setup(J, func, nargs);
  /* Bump frame. */
  J->framedepth++;
  J->base += func+1+LJ_FR2;
  J->baseslot += func+1+LJ_FR2;
  if (J->baseslot + J->maxslot >= LJ_MAX_JSLOTS)
    lj_trace_err(J, LJ_TRERR_STACKOV);
}

/* Record tail call. */
void lj_record_tailcall(jit_State *J, BCReg func, ptrdiff_t nargs)
{
  rec_call_setup(J, func, nargs);
  if (frame_isvarg(J->L->base - 1)) {
    BCReg cbase = (BCReg)frame_delta(J->L->base - 1);
    if (--J->framedepth < 0)
      lj_trace_err(J, LJ_TRERR_NYIRETL);
    J->baseslot -= (BCReg)cbase;
    J->base -= cbase;
    func += cbase;
  }
  /* Move func + args down. */
  if (LJ_FR2 && J->baseslot == 2)
    J->base[func+1] = TREF_FRAME;
  memmove(&J->base[-1-LJ_FR2], &J->base[func], sizeof(TRef)*(J->maxslot+1+LJ_FR2));
  /* Note: the new TREF_FRAME is now at J->base[-1] (even for slot #0). */
  /* Tailcalls can form a loop, so count towards the loop unroll limit. */
  if (++J->tailcalled > J->loopunroll)
    lj_trace_err(J, LJ_TRERR_LUNROLL);
}

/* Check unroll limits for down-recursion. */
static int check_downrec_unroll(jit_State *J, GCproto *pt)
{
  IRRef ptref;
  for (ptref = J->chain[IR_KGC]; ptref; ptref = IR(ptref)->prev)
    if (ir_kgc(IR(ptref)) == obj2gco(pt)) {
      int count = 0;
      IRRef ref;
      for (ref = J->chain[IR_RETF]; ref; ref = IR(ref)->prev)
	if (IR(ref)->op1 == ptref)
	  count++;
      if (count) {
	if (J->pc == J->startpc) {
	if (count + J->tailcalled > J->record_param[JIT_P_recunroll])
	    return 1;
	} else {
	  lj_trace_err(J, LJ_TRERR_DOWNREC);
	}
      }
    }
  return 0;
}

static TRef rec_cat(jit_State *J, BCReg baseslot, BCReg topslot);

#if LJ_TARGET_ARM64 && defined(LUAJIT_MT_ARM64_JIT_EXPERIMENTAL)
/* Capture the exact represented child-return boundary while the owner still
** has both the child source frame and the parent CALL frame in hand. The
** record is token-private and remains non-authoritative until source and
** allocated-IR validators independently recheck it. */
static void rec_arm64_child_return_capture(jit_State *J, BCReg rbase,
    ptrdiff_t gotresults, TRef child_result, TRef caller_result)
{
  LJArm64ChildReturnCert c;
  GCtrace *parent;
  GCfunc *childfn, *callerfn;
  GCproto *childpt, *callerpt;
  const TValue *frame, *caller, *funcslot;
  const BCIns *callpc, *returnpc;
  BCIns call, ret;
  BCReg cbase;
  MSize child_nargs;

  memset(&c, 0, sizeof(c));
  if (J == NULL || J->parent == 0 || J->framedepth != 1 || J->retdepth != 0 ||
      gotresults != 1 || !isluafunc(J->fn) || J->pt == NULL ||
      !lj_trace_arm64_lua_leaf(J->fn) ||
      lj_trace_arm64_lua_leaf_nresults(J->fn) != 1u ||
      bc_op((BCIns)la_load32_acq((const uint32_t *)J->pc)) != BC_RET1 ||
      bc_a((BCIns)la_load32_acq((const uint32_t *)J->pc)) != rbase ||
      !tref_isnumber(child_result) || !tref_isnumber(caller_result) ||
      J->cur.startins != BCINS_AD(BC_JMP, 0, 0) ||
      trace_startptgco_acq(&J->cur) != obj2gco(J->pt) ||
      J->pc < proto_bc(J->pt) || J->pc >= proto_bc(J->pt)+J->pt->sizebc ||
      trace_startpc_acq(&J->cur) < proto_bc(J->pt) ||
      trace_startpc_acq(&J->cur) >= proto_bc(J->pt)+J->pt->sizebc)
    return;
  parent = rec_traceref_live(J, J->parent);
  if (parent == NULL || !trace_runnable_acq(parent, J->parent) ||
      trace_root_acq(parent) != 0 ||
      trace_startptgco_acq(parent) == NULL ||
      !(callerpt = gco2pt(trace_startptgco_acq(parent))) ||
      bc_op(trace_startins_acq(parent)) != BC_FORL ||
      trace_root_acq(&J->cur) != J->parent)
    return;
  childfn = J->fn;
  childpt = J->pt;
  if (callerpt == childpt)
    return;
  ret = (BCIns)la_load32_acq((const uint32_t *)J->pc);
  frame = J->L->base-1;
  if (!frame_islua(frame)) return;
  returnpc = frame_pc(frame);
  if (returnpc <= proto_bc(callerpt) ||
      returnpc >= proto_bc(callerpt)+callerpt->sizebc)
    return;
  callpc = returnpc-1u;
  if (callpc < proto_bc(callerpt) ||
      callpc >= proto_bc(callerpt)+callerpt->sizebc)
    return;
  call = (BCIns)la_load32_acq((const uint32_t *)callpc);
  if (bc_op(call) != BC_CALL || bc_b(call) != 2u || bc_c(call) != 2u ||
      childpt->numparams > (MSize)bc_c(call)-1u)
    return;
  cbase = bc_a(call);
  caller = frame-(cbase+1u+LJ_FR2);
  callerfn = frame_func(caller);
  child_nargs = (MSize)bc_c(call)-1u;
  if (!isluafunc(callerfn) || funcproto(callerfn) != callerpt ||
      (MSize)cbase+(MSize)bc_b(call)-1u+1u+LJ_FR2 > callerpt->framesize ||
      (MSize)cbase+1u+LJ_FR2+child_nargs > callerpt->framesize)
    return;
  /* CALL.A names the function in the caller's register window. `caller` is
  ** the caller frame descriptor, so skip its one frame slot, not the extra
  ** FR2 return-PC slot in the callee argument window. */
  funcslot = caller+cbase+1u;
  if (!tvisfunc(funcslot) || funcV(funcslot) != childfn)
    return;
  if (J->L->base != caller+1u+cbase+1u+LJ_FR2)
    return;
  c.childpt = childpt;
  c.callerpt = callerpt;
  c.childfn = childfn;
  c.callerfn = callerfn;
  c.child_startpc = trace_startpc_acq(&J->cur);
  c.child_retpc = J->pc;
  c.caller_callpc = callpc;
  c.caller_returnpc = returnpc;
  c.parent_generation = la_load64_acq(&parent->arm64_generation);
  c.split_nins = J->cur.nins;
  c.child_result = tref_ref(child_result);
  c.caller_result = tref_ref(caller_result);
  c.parentno = J->parent;
  c.traceno = trace_traceno_acq(&J->cur);
  c.exitno = J->exitno;
  c.caller_result_slot = cbase;
  c.child_baseslot = J->baseslot;
  c.nresults = 1;
  if (c.parent_generation == 0 || c.traceno == 0 ||
      c.traceno == c.parentno || c.split_nins <= REF_FIRST ||
      c.split_nins >= REF_DROP || c.child_result >= c.split_nins ||
      c.caller_result >= c.split_nins ||
      c.child_result != c.caller_result ||
      bc_op(ret) != BC_RET1 || bc_a(ret) != rbase)
    return;
  c.valid = 1;
  J->arm64_child_return = c;
#ifdef LJ_TRACE_TEST_HELPERS
  lj_trace_test_arm64_child_return_note(&c);
#endif
}
#endif

/* Record return. */
void lj_record_ret(jit_State *J, BCReg rbase, ptrdiff_t gotresults)
{
  TValue *frame = J->L->base - 1;
#if LJ_TARGET_ARM64 && defined(LUAJIT_MT_ARM64_JIT_EXPERIMENTAL)
  TRef child_result = TREF_NIL;
  /* Any later return supersedes the single-transition witness. */
  memset(&J->arm64_child_return, 0, sizeof(J->arm64_child_return));
#endif
  ptrdiff_t i;
  BCReg baseadj = 0;
  for (i = 0; i < gotresults; i++) {
    TRef result = getslot(J, rbase+(BCReg)i);
#if LJ_TARGET_ARM64 && defined(LUAJIT_MT_ARM64_JIT_EXPERIMENTAL)
    if (i == 0) child_result = result;
#else
    UNUSED(result);
#endif
  }  /* Ensure all results have a reference. */
  while (frame_ispcall(frame)) {  /* Immediately resolve pcall() returns. */
    BCReg cbase = (BCReg)frame_delta(frame);
    if (--J->framedepth <= 0)
      lj_trace_err(J, LJ_TRERR_NYIRETL);
    lj_assertJ(J->baseslot > 1+LJ_FR2, "bad baseslot for return");
    gotresults++;
    baseadj += cbase;
    rbase += cbase;
    J->baseslot -= (BCReg)cbase;
    J->base -= cbase;
    J->base[--rbase] = TREF_TRUE;  /* Prepend true to results. */
    frame = frame_prevd(frame);
    J->needsnap = 1;  /* Stop catching on-trace errors. */
  }
  /* Return to lower frame via interpreter for unhandled cases. */
  if (J->framedepth == 0 && J->pt && bc_isret(bc_op(bc_load_acq(J->pc))) &&
       (!frame_islua(frame) ||
	(J->parent == 0 && J->exitno == 0 &&
	 !bc_isret(bc_op(J->cur.startins))))) {
    /* NYI: specialize to frame type and return directly, not via RET*. */
    for (i = 0; i < (ptrdiff_t)rbase; i++)
      J->base[i] = 0;  /* Purge dead slots. */
    J->maxslot = rbase + (BCReg)gotresults;
    lj_record_stop(J, LJ_TRLINK_RETURN, 0);  /* Return to interpreter. */
    return;
  }
  if (frame_isvarg(frame)) {
    BCReg cbase = (BCReg)frame_delta(frame);
    if (--J->framedepth < 0)  /* NYI: return of vararg func to lower frame. */
      lj_trace_err(J, LJ_TRERR_NYIRETL);
    lj_assertJ(J->baseslot > 1+LJ_FR2, "bad baseslot for return");
    baseadj += cbase;
    rbase += cbase;
    J->baseslot -= (BCReg)cbase;
    J->base -= cbase;
    frame = frame_prevd(frame);
  }
  if (frame_islua(frame)) {  /* Return to Lua frame. */
    BCIns callins = *(frame_pc(frame)-1);
    ptrdiff_t nresults = bc_b(callins) ? (ptrdiff_t)bc_b(callins)-1 :gotresults;
    BCReg cbase = bc_a(callins);
    GCproto *pt = funcproto(frame_func(frame - (cbase+1+LJ_FR2)));
    if ((proto_flags_acq(pt) & PROTO_NOJIT))
      lj_trace_err(J, LJ_TRERR_CJITOFF);
    if (J->framedepth == 0 && J->pt && frame == J->L->base - 1) {
      if (!J->cur.root && check_downrec_unroll(J, pt)) {
	J->maxslot = (BCReg)(rbase + gotresults);
	lj_snap_purge(J);
	lj_record_stop(J, LJ_TRLINK_DOWNREC, J->cur.traceno);  /* Down-rec. */
	return;
      }
      lj_snap_add(J);
    }
    for (i = 0; i < nresults; i++)  /* Adjust results. */
      J->base[i-1-LJ_FR2] = i < gotresults ? J->base[rbase+i] : TREF_NIL;
    J->maxslot = cbase+(BCReg)nresults;
    if (J->framedepth > 0) {  /* Return to a frame that is part of the trace. */
#if LJ_TARGET_ARM64 && defined(LUAJIT_MT_ARM64_JIT_EXPERIMENTAL)
      rec_arm64_child_return_capture(J, rbase, gotresults, child_result,
                                     J->base[-1-LJ_FR2]);
#endif
      J->framedepth--;
      lj_assertJ(J->baseslot > cbase+1+LJ_FR2, "bad baseslot for return");
      J->baseslot -= cbase+1+LJ_FR2;
      J->base -= cbase+1+LJ_FR2;
    } else if (J->parent == 0 && J->exitno == 0 &&
	       !bc_isret(bc_op(J->cur.startins))) {
      /* Return to lower frame would leave the loop in a root trace. */
      lj_trace_err(J, LJ_TRERR_LLEAVE);
    } else if (J->needsnap) {  /* Tailcalled to ff with side-effects. */
      lj_trace_err(J, LJ_TRERR_NYIRETL);  /* No way to insert snapshot here. */
    } else if (1 + pt->framesize >= LJ_MAX_JSLOTS ||
	       J->baseslot + J->maxslot >= LJ_MAX_JSLOTS) {
      lj_trace_err(J, LJ_TRERR_STACKOV);
    } else {  /* Return to lower frame. Guard for the target we return to. */
      TRef trpt = lj_ir_kgc(J, obj2gco(pt), IRT_PROTO);
      TRef trpc = lj_ir_kptr(J, (void *)frame_pc(frame));
      emitir(IRTG(IR_RETF, IRT_PGC), trpt, trpc);
      J->retdepth++;
      J->needsnap = 1;
      J->scev.idx = REF_NIL;
      lj_assertJ(J->baseslot == 1+LJ_FR2, "bad baseslot for return");
      /* Shift result slots up and clear the slots of the new frame below. */
      memmove(J->base + cbase, J->base-1-LJ_FR2, sizeof(TRef)*nresults);
      memset(J->base-1-LJ_FR2, 0, sizeof(TRef)*(cbase+1+LJ_FR2));
    }
  } else if (frame_iscont(frame)) {  /* Return to continuation frame. */
    ASMFunction cont = frame_contf(frame);
    BCReg cbase = (BCReg)frame_delta(frame);
    if ((J->framedepth -= 2) < 0)
      lj_trace_err(J, LJ_TRERR_NYIRETL);
    J->baseslot -= (BCReg)cbase;
    J->base -= cbase;
    J->maxslot = cbase-(2<<LJ_FR2);
    if (cont == lj_cont_ra) {
      /* Copy result to destination slot. */
      BCReg dst = bc_a(bc_load_acq(frame_contpc(frame)-1));
      J->base[dst] = gotresults ? J->base[cbase+rbase] : TREF_NIL;
      if (dst >= J->maxslot) {
	J->maxslot = dst+1;
      }
    } else if (cont == lj_cont_nop) {
      /* Nothing to do here. */
    } else if (cont == lj_cont_cat) {
      BCReg bslot = bc_b(bc_load_acq(frame_contpc(frame)-1));
      TRef tr = gotresults ? J->base[cbase+rbase] : TREF_NIL;
      if (bslot != J->maxslot) {  /* Concatenate the remainder. */
	/* Simulate lower frame and result. */
	TValue *b = J->L->base - baseadj, save;
	/* Can't handle MM_concat + CALLT + fast func side-effects. */
	if (J->postproc != LJ_POST_NONE)
	  lj_trace_err(J, LJ_TRERR_NYIRETL);
	J->base[J->maxslot] = tr;
	copyTV(J->L, &save, b-(2<<LJ_FR2));
	if (gotresults)
	  copyTV(J->L, b-(2<<LJ_FR2), b+rbase);
	else
	  setnilV(b-(2<<LJ_FR2));
	J->L->base = b - cbase;
	tr = rec_cat(J, bslot, cbase-(2<<LJ_FR2));
	b = J->L->base + cbase;  /* Undo. */
	J->L->base = b + baseadj;
	copyTV(J->L, b-(2<<LJ_FR2), &save);
      }
      if (tr >= 0xffffff00) {
	lj_err_throw(J->L, -(int32_t)tr);  /* Propagate errors. */
      } else if (tr) {  /* Store final result. */
	BCReg dst = bc_a(bc_load_acq(frame_contpc(frame)-1));
	J->base[dst] = tr;
	if (dst >= J->maxslot) {
	  J->maxslot = dst+1;
	}
      }  /* Otherwise continue with another __concat call. */
    } else {
      /* Result type already specialized. */
      lj_assertJ(cont == lj_cont_condf || cont == lj_cont_condt,
		 "bad continuation type");
    }
  } else {
    lj_trace_err(J, LJ_TRERR_NYIRETL);  /* NYI: handle return to C frame. */
  }
  lj_assertJ(J->baseslot >= 1+LJ_FR2, "bad baseslot for return");
}

/* -- Metamethod handling ------------------------------------------------- */

/* Prepare to record call to metamethod. */
static BCReg rec_mm_prep(jit_State *J, ASMFunction cont)
{
  BCReg s, top = cont == lj_cont_cat ? J->maxslot : curr_proto(J->L)->framesize;
  J->base[top] = lj_ir_k64(J, IR_KNUM, u64ptr(contptr(cont)));
  J->base[top+1] = TREF_CONT;
  J->framedepth++;
  for (s = J->maxslot; s < top; s++)
    J->base[s] = 0;  /* Clear frame gap to avoid resurrecting previous refs. */
  return top+1+LJ_FR2;
}

static TRef rec_tmpref(jit_State *J, TRef tr);
static IRType rec_idx_mt_shared_sample(jit_State *J, RecordIndex *ix,
				       TValue *snap, TRef *constp,
				       int *nil_no_meta);
static TRef rec_idx_mt_shared_load(jit_State *J, RecordIndex *ix, IRType t,
				 int bounded, int nil_no_meta);
#if LJ_HASJIT_FFI_CALLXS
static int rec_mm_cdata_call_shared(jit_State *J, RecordIndex *ix, GCtab *mt);
#endif

#if LJ_HASFFI
/* Either compare with a live trace constant or hand the method to a
** recorder-owned root. A transient lookup failure never waits or polls. */
static int rec_cdata_method_try(lua_State *L, GCstr *name, GCfunc *expected,
			       TValue *root)
{
  global_State *g = G(L);
  LJGC2Lease mtlease, methodlease;
  GCtab *mt;
  TValue mtv, method;
  int matches = 0;
  int retained = 0;
  if (!lj_gc2_smr_read_try(g))
    return 0;
  mt = lj_basemt_it_acq(g, LJ_TCDATA);
  if (mt) {
    setgcVraw(&mtv, obj2gco(mt), LJ_TTAB);
    if (lj_gc2_tv_lease_acquire(g, &mtv, &mtlease) == LJ_GC2_TV_EDGE_VALID) {
      if (lj_tab_getstr_held_try(g, mt, name, &method) ==
	    LJ_TAB_GC_LOOKUP_FOUND &&
	  tvisfunc(&method) && lj_basemt_it_acq(g, LJ_TCDATA) == mt) {
	if (!root) {
	  /* The constant keeps the expected object alive. Compare raw
	  ** identities without dereferencing the sampled function. */
	  matches = gcval(&method) == obj2gco(expected);
	} else if (LJ_GC2_INTERNAL_ALLOCATOR_ONLY &&
		   lj_gc2_tv_lease_acquire(g, &method, &methodlease) ==
		     LJ_GC2_TV_EDGE_VALID) {
	  copyTVrel(L, root, &method);
	  retained = matches = 1;
	}
      }
      lj_gc2_lease_release(&mtlease);
    }
  }
  lj_gc2_smr_read_leave(g);
  if (retained) {
    lj_gc_pubroot(L, root);
    lj_gc2_lease_release(&methodlease);
  }
  return matches;
}

int lj_record_cdata_method_matches(lua_State *L, GCstr *name, GCfunc *expected)
{
  return rec_cdata_method_try(L, name, expected, NULL);
}

/* Only the built-in arithmetic on two predefined boxed integers is
** supported here. Custom methods and cdata references keep the generic VM
** path, even when they would produce the same result at record time. */
static int rec_mm_cdata_boxed_arith(jit_State *J, RecordIndex *ix, MMS mm)
{
  lua_State *L = J->L;
  TGState *tg = L2TG(L);
  GCstr *name;
  TValue *root;
  TRef func, matches;
  CTypeID lhs, rhs;
  uint32_t index;
  if (!LJ_GC2_INTERNAL_ALLOCATOR_ONLY || mm < MM_add || mm > MM_mul ||
      !tref_iscdata(ix->tab) || !tref_iscdata(ix->key))
    return 0;
  lhs = cdataV(&ix->tabv)->ctypeid;
  rhs = cdataV(&ix->keyv)->ctypeid;
  if ((lhs != CTID_INT64 && lhs != CTID_UINT64) ||
      (rhs != CTID_INT64 && rhs != CTID_UINT64) ||
      !lj_record_mt_runtime_shared(J2G(J), L))
    return 0;
  /* Only use existing anchor capacity. A cold allocation could otherwise
  ** assist GC during an incomplete metamethod recording step. */
  index = lj_tg_root_anchor_top_acq(tg);
  if (index >= LJ_ROOT_SCAN_LIMIT || !lj_tg_root_anchor_slot_acq(tg, index))
    lj_trace_err(J, LJ_TRERR_RECERR);
  name = mmname_str(J2G(J), mm);
  root = lj_tg_root_anchor_push(L, tg, niltv(L), &index);
  if (!rec_cdata_method_try(L, name, NULL, root) ||
      lj_func_ffid_acq(funcV(root)) != FF_ffi_meta___add + mm - MM_add) {
    lj_tg_root_anchor_pop(tg, index);
    lj_trace_err(J, LJ_TRERR_RECERR);
  }
  func = lj_ir_kfunc(J, funcV(root));
  copyTV(L, &ix->mobjv, root);
  lj_tg_root_anchor_pop(tg, index);
  matches = lj_ir_call(J, IRCALL_lj_record_cdata_method_matches,
		       lj_ir_kstr(J, name), func);
  emitir(IRTGI(IR_NE), matches, lj_ir_kint(J, 0));
  ix->mobj = func;
  return 1;
}
#endif

/* Record metamethod lookup. */
int lj_record_mm_lookup(jit_State *J, RecordIndex *ix, MMS mm)
{
  RecordIndex mix;
  GCtab *mt;
  TValue motv2;
  /*
  ** The stock recorder samples a receiver's metatable pointer before it emits
  ** the corresponding FLOAD guard. In active MT, a peer may replace that edge
  ** and GC2 may reclaim the old target between those two operations. Keep the
  ** operation interpreted until the trace ABI has a rooted receiver-to-meta
  ** lookup helper; an acquire-load alone is not lifetime authority. Cdata
  ** __call alone takes a rooted table helper below and guards both its base
  ** metatable and current function identity. The FFI and target gates still
  ** bound the operation emitted after it.
  */
  if (lj_record_mt_runtime_shared(J2G(J), J->L)
#if LJ_HASJIT_FFI_CALLXS
      && !(mm == MM_call && tref_iscdata(ix->tab))
#endif
     )
    lj_trace_err_info(J, LJ_TRERR_NYIBC);
  if (tref_istab(ix->tab)) {
    mt = lj_tab_metatable_acq(tabV(&ix->tabv));
    mix.tab = emitir(IRT(IR_FLOAD, IRT_TAB), ix->tab, IRFL_TAB_META);
  } else if (tref_isudata(ix->tab)) {
    int udtype = lj_udata_udtype_acq(udataV(&ix->tabv));
    mt = lj_udata_metatable_acq(udataV(&ix->tabv));
    mix.tab = emitir(IRT(IR_FLOAD, IRT_TAB), ix->tab, IRFL_UDATA_META);
    /* Retain the receiver specialization needed by special userdata recorders.
    ** Their metatables and methods can still change through ordinary Lua table
    ** writes and debug.setmetatable(), so use the common guarded lookup below. */
    if (udtype != UDTYPE_USERDATA) {
      if (LJ_HASFFI && udtype == UDTYPE_FFI_CLIB) {
	/* Specialize to the C library namespace object. */
	emitir(IRTG(IR_EQ, IRT_PGC), ix->tab, lj_ir_kptr(J, udataV(&ix->tabv)));
      } else {
	/* Specialize to the type of userdata. */
	TRef tr = emitir(IRT(IR_FLOAD, IRT_U8), ix->tab, IRFL_UDATA_UDTYPE);
	emitir(IRTGI(IR_EQ), tr, lj_ir_kint(J, udtype));
      }
    }
  } else {
    /* Specialize to base metatable. Must flush mcode in lua_setmetatable(). */
    mt = lj_basemt_obj_acq(J2G(J), &ix->tabv);
    if (mt == NULL) {
      ix->mt = TREF_NIL;
      return 0;  /* No metamethod. */
    }
    /* Resolve mutable cdata __call through the rooted shared-table path. */
    if (LJ_HASFFI && tref_iscdata(ix->tab)) {
#if LJ_HASJIT_FFI_CALLXS
#if LJ_TARGET_ARM64
	if (mm == MM_call)
	  return rec_mm_cdata_call_shared(J, ix, mt);
#else
	if (mm == MM_call && lj_record_mt_runtime_shared(J2G(J), J->L))
	  return rec_mm_cdata_call_shared(J, ix, mt);
#endif
#endif
    }
    /* Cdata uses the same method guards: its base table's entries can change
    ** without replacing the base root or flushing existing native traces. */
    ix->mt = mix.tab = lj_ir_ggfload(J, IRT_TAB,
      GG_OFS(g.gcroot[GCROOT_BASEMT+itypemap(&ix->tabv)]));
    goto nocheck;
  }
  ix->mt = mt ? mix.tab : TREF_NIL;
  emitir(IRTG(mt ? IR_NE : IR_EQ, IRT_TAB), mix.tab, lj_ir_knull(J, IRT_TAB));
nocheck:
  if (mt) {
    GCstr *mmstr = mmname_str(J2G(J), mm);
    cTValue *mo = lj_tab_getstr(mt, mmstr);
    int isnil = 1;
    if (mo) {
      lj_tv_load_acq(&motv2, mo);
      if (!tvisnil(&motv2)) {
	copyTV(J->L, &ix->mobjv, &motv2);
	isnil = 0;
      }
    }
    ix->mtv = mt;
    settabV(J->L, &mix.tabv, mt);
    setstrV(J->L, &mix.keyv, mmstr);
    mix.key = lj_ir_kstr(J, mmstr);
    mix.val = 0;
    mix.idxchain = 0;
    if (mm == MM_metatable && isnil && lj_record_mt_shared_tab(J, mix.tab)) {
      /*
      ** setmetatable() only needs to guard absence of __metatable. Keep the
      ** broader previous-nil __index/__newindex active-MT fences intact, but
      ** let this raw metatable guard use the helper-backed stable-miss path.
      */
      ix->mobj = rec_idx_mt_shared_load(J, &mix, IRT_NIL, 0, 0);
      return 0;
    }
    ix->mobj = lj_record_idx(J, &mix);
    return !tref_isnil(ix->mobj);  /* 1 if metamethod found, 0 if not. */
  }
  return 0;  /* No metamethod. */
}

/* Record call to arithmetic metamethod. */
static TRef rec_mm_arith(jit_State *J, RecordIndex *ix, MMS mm)
{
  int boxed_arith = 0;
#if LJ_HASFFI
  boxed_arith = rec_mm_cdata_boxed_arith(J, ix, mm);
#endif
  /* Set up metamethod call first to save ix->tab and ix->tabv. */
  BCReg func = rec_mm_prep(J, mm == MM_concat ? lj_cont_cat : lj_cont_ra);
  TRef *base = J->base + func;
  TValue *basev = J->L->base + func;
  base[1+LJ_FR2] = ix->tab; base[2+LJ_FR2] = ix->key;
  copyTV(J->L, basev+1+LJ_FR2, &ix->tabv);
  copyTV(J->L, basev+2+LJ_FR2, &ix->keyv);
  if (boxed_arith)
    goto ok;
  if (!lj_record_mm_lookup(J, ix, mm)) {  /* Lookup mm on 1st operand. */
    if (mm != MM_unm) {
      ix->tab = ix->key;
      copyTV(J->L, &ix->tabv, &ix->keyv);
      if (lj_record_mm_lookup(J, ix, mm))  /* Lookup mm on 2nd operand. */
	goto ok;
    }
    lj_trace_err(J, LJ_TRERR_NOMM);
  }
ok:
  base[0] = ix->mobj;
  base[1] = 0;
  copyTV(J->L, basev+0, &ix->mobjv);
  lj_state_stack_pubrange(J->L, J->L);
  lj_record_call(J, func, 2);
  return 0;  /* No result yet. */
}

/* Record call to __len metamethod. */
static TRef rec_mm_len(jit_State *J, TRef tr, TValue *tv)
{
  RecordIndex ix;
  ix.tab = tr;
  copyTV(J->L, &ix.tabv, tv);
  if (lj_record_mm_lookup(J, &ix, MM_len)) {
    BCReg func = rec_mm_prep(J, lj_cont_ra);
    TRef *base = J->base + func;
    TValue *basev = J->L->base + func;
    base[0] = ix.mobj; copyTV(J->L, basev+0, &ix.mobjv);
    base += LJ_FR2;
    basev += LJ_FR2;
    base[1] = tr; copyTV(J->L, basev+1, tv);
#if LJ_52
    base[2] = tr; copyTV(J->L, basev+2, tv);
#else
    base[2] = TREF_NIL; setnilV(basev+2);
#endif
    lj_state_stack_pubrange(J->L, J->L);
    lj_record_call(J, func, 2);
  } else {
    if (LJ_52 && tref_istab(tr))
      return lj_record_tab_len(J, tr);
    lj_trace_err(J, LJ_TRERR_NOMM);
  }
  return 0;  /* No result yet. */
}

/* Call a comparison metamethod. */
static void rec_mm_callcomp(jit_State *J, RecordIndex *ix, int op)
{
  BCReg func = rec_mm_prep(J, (op&1) ? lj_cont_condf : lj_cont_condt);
  TRef *base = J->base + func + LJ_FR2;
  TValue *tv = J->L->base + func + LJ_FR2;
  base[-LJ_FR2] = ix->mobj; base[1] = ix->val; base[2] = ix->key;
  copyTV(J->L, tv-LJ_FR2, &ix->mobjv);
  copyTV(J->L, tv+1, &ix->valv);
  copyTV(J->L, tv+2, &ix->keyv);
  lj_state_stack_pubrange(J->L, J->L);
  lj_record_call(J, func, 2);
}

/* Record call to equality comparison metamethod (for tab and udata only). */
static void rec_mm_equal(jit_State *J, RecordIndex *ix, int op)
{
  ix->tab = ix->val;
  copyTV(J->L, &ix->tabv, &ix->valv);
  if (lj_record_mm_lookup(J, ix, MM_eq)) {  /* Lookup mm on 1st operand. */
    cTValue *bv;
    TRef mo1 = ix->mobj;
    TValue mo1v;
    copyTV(J->L, &mo1v, &ix->mobjv);
    /* Avoid the 2nd lookup and the objcmp if the metatables are equal. */
    bv = &ix->keyv;
    if (tvistab(bv) && lj_tab_metatable_acq(tabV(bv)) == ix->mtv) {
      TRef mt2 = emitir(IRT(IR_FLOAD, IRT_TAB), ix->key, IRFL_TAB_META);
      emitir(IRTG(IR_EQ, IRT_TAB), mt2, ix->mt);
    } else if (tvisudata(bv) &&
	       lj_udata_metatable_acq(udataV(bv)) == ix->mtv) {
      TRef mt2 = emitir(IRT(IR_FLOAD, IRT_TAB), ix->key, IRFL_UDATA_META);
      emitir(IRTG(IR_EQ, IRT_TAB), mt2, ix->mt);
    } else {  /* Lookup metamethod on 2nd operand and compare both. */
      ix->tab = ix->key;
      copyTV(J->L, &ix->tabv, bv);
      if (!lj_record_mm_lookup(J, ix, MM_eq) ||
	  lj_record_objcmp(J, mo1, ix->mobj, &mo1v, &ix->mobjv))
	return;
    }
    rec_mm_callcomp(J, ix, op);
  }
}

/* Record call to ordered comparison metamethods (for arbitrary objects). */
static void rec_mm_comp(jit_State *J, RecordIndex *ix, int op)
{
  ix->tab = ix->val;
  copyTV(J->L, &ix->tabv, &ix->valv);
  while (1) {
    MMS mm = (op & 2) ? MM_le : MM_lt;  /* Try __le + __lt or only __lt. */
#if LJ_52
    if (!lj_record_mm_lookup(J, ix, mm)) {  /* Lookup mm on 1st operand. */
      ix->tab = ix->key;
      copyTV(J->L, &ix->tabv, &ix->keyv);
      if (!lj_record_mm_lookup(J, ix, mm))  /* Lookup mm on 2nd operand. */
	goto nomatch;
    }
    rec_mm_callcomp(J, ix, op);
    return;
#else
    if (lj_record_mm_lookup(J, ix, mm)) {  /* Lookup mm on 1st operand. */
      cTValue *bv;
      TRef mo1 = ix->mobj;
      TValue mo1v;
      copyTV(J->L, &mo1v, &ix->mobjv);
      /* Avoid the 2nd lookup and the objcmp if the metatables are equal. */
      bv = &ix->keyv;
      if (tvistab(bv) && lj_tab_metatable_acq(tabV(bv)) == ix->mtv) {
	TRef mt2 = emitir(IRT(IR_FLOAD, IRT_TAB), ix->key, IRFL_TAB_META);
	emitir(IRTG(IR_EQ, IRT_TAB), mt2, ix->mt);
      } else if (tvisudata(bv) &&
		 lj_udata_metatable_acq(udataV(bv)) == ix->mtv) {
	TRef mt2 = emitir(IRT(IR_FLOAD, IRT_TAB), ix->key, IRFL_UDATA_META);
	emitir(IRTG(IR_EQ, IRT_TAB), mt2, ix->mt);
      } else {  /* Lookup metamethod on 2nd operand and compare both. */
	ix->tab = ix->key;
	copyTV(J->L, &ix->tabv, bv);
	if (!lj_record_mm_lookup(J, ix, mm) ||
	    lj_record_objcmp(J, mo1, ix->mobj, &mo1v, &ix->mobjv))
	  goto nomatch;
      }
      rec_mm_callcomp(J, ix, op);
      return;
    }
#endif
  nomatch:
    /* Lookup failed. Retry with  __lt and swapped operands. */
    if (!(op & 2)) break;  /* Already at __lt. Interpreter will throw. */
    ix->tab = ix->key; ix->key = ix->val; ix->val = ix->tab;
    copyTV(J->L, &ix->tabv, &ix->keyv);
    copyTV(J->L, &ix->keyv, &ix->valv);
    copyTV(J->L, &ix->valv, &ix->tabv);
    op ^= 3;
  }
}

#if LJ_HASFFI
/* Setup call to cdata comparison metamethod. */
static void rec_mm_comp_cdata(jit_State *J, RecordIndex *ix, int op, MMS mm)
{
  lj_snap_add(J);
  if (tref_iscdata(ix->val)) {
    ix->tab = ix->val;
    copyTV(J->L, &ix->tabv, &ix->valv);
  } else {
    lj_assertJ(tref_iscdata(ix->key), "cdata expected");
    ix->tab = ix->key;
    copyTV(J->L, &ix->tabv, &ix->keyv);
  }
  lj_record_mm_lookup(J, ix, mm);
  rec_mm_callcomp(J, ix, op);
}
#endif

/* -- Indexed access ------------------------------------------------------ */

#ifdef LUAJIT_ENABLE_TABLE_BUMP
/* Bump table allocations in bytecode when they grow during recording. */
static IRRef rec_rbchash_ref_acq(RBCHashEntry *rbc)
{
  return (IRRef)la_load32_acq(&rbc->ref);
}

static const BCIns *rec_rbchash_pc_acq(RBCHashEntry *rbc)
{
  return mref_acq(rbc->pc, const BCIns);
}

static GCproto *rec_rbchash_pt_acq(RBCHashEntry *rbc)
{
  GCobj *o = gcref_acq(rbc->pt);
  return o ? gco2pt(o) : NULL;
}

static void rec_rbchash_publish(jit_State *J, TRef tr, const BCIns *pc)
{
  RBCHashEntry *rbc = &J->rbchash[(tr & (RBCHASH_SLOTS-1))];
  setmrefrel(rbc->pc, pc);
  setgcrefrel(rbc->pt, obj2gco(J->pt));
  la_store32_rel(&rbc->ref, tref_ref(tr));  /* Recorder table-bump cache. */
}

static LJ_AINLINE void rec_template_wait(lua_State *L)
{
  /*
  ** Optional table-bump template markers retry after table resize forwarding
  ** or a slot CAS loss. The recorder owns a current Lua state, so keep that TG
  ** native and safepoint-visible without coarse timer parking.
  */
  (void)lj_thr_retry_yield(L);
}

static void rec_template_mark_nil(jit_State *J, GCtab *tpl, cTValue *key)
{
  TValue marker, old, *dst;
  settabV(J->L, &marker, tpl);
  for (;;) {
    int rc;
    dst = lj_tab_set(J->L, tpl, key);
    rc = lj_tab_trysetnil_cas_keyed(J->L, tpl, dst, key, &marker, &old);
    if (rc == LJ_TAB_STORE_CAS_OK || rc == LJ_TAB_STORE_CAS_EXISTS)
      return;
    /* Template marker saw stale/FORWARD slot. */
    rec_template_wait(J->L);
  }
}

static void rec_idx_bump(jit_State *J, RecordIndex *ix)
{
  RBCHashEntry *rbc = &J->rbchash[(ix->tab & (RBCHASH_SLOTS-1))];
  global_State *g = J2G(J);
  if (lj_record_mt_runtime_shared(g, J->L))
    return;
  if (tref_ref(ix->tab) == rec_rbchash_ref_acq(rbc)) {
    const BCIns *pc = rec_rbchash_pc_acq(rbc);
    GCtab *tb = tabV(&ix->tabv);
    uint32_t nhbits;
    MSize tb_hmask;
    IRIns *ir;
    TValue *array;
    if (!tvisnil(&ix->keyv))
      (void)lj_tab_set(J->L, tb, &ix->keyv);  /* Grow table right now. */
    (void)lj_tab_node_snapshot_acq(tb, &tb_hmask);
    nhbits = tb_hmask > 0 ? lj_fls((uint32_t)tb_hmask)+1 : 0;
    ir = IR(tref_ref(ix->tab));
    if (ir->o == IR_TNEW) {
      uint32_t ah = bc_d(bc_load_acq(pc));
      uint32_t asize = ah & 0x7ff, hbits = ah >> 11;
      uint32_t tb_asize =
	(uint32_t)lj_tab_array_snapshot_acq(tb, &array);
      if (nhbits > hbits) hbits = nhbits;
      if (tb_asize > asize) {
	asize = tb_asize <= 0x7ff ? tb_asize : 0x7ff;
      }
      if ((asize | (hbits<<11)) != ah) {  /* Has the size changed? */
	/* Patch bytecode, but continue recording (for more patching). */
	bc_publish_d(pc, (BCReg)(asize | (hbits<<11)));
	/* Patching TNEW operands is only safe if the trace is aborted. */
	ir->op1 = asize; ir->op2 = hbits;
	J->retryrec = 1;  /* Abort the trace at the end of recording. */
      }
    } else if (ir->o == IR_TDUP) {
      GCproto *rbcpt = rec_rbchash_pt_acq(rbc);
      GCtab *tpl;
      lj_assertJ(rbcpt != NULL, "missing table-bump prototype");
      if (LJ_UNLIKELY(rbcpt == NULL))
	return;
      tpl = gco2tab(proto_kgc(rbcpt, ~(ptrdiff_t)bc_d(bc_load_acq(pc))));
      uint32_t tb_asize =
	(uint32_t)lj_tab_array_snapshot_acq(tb, &array);
      uint32_t tpl_asize =
	(uint32_t)lj_tab_array_snapshot_acq(tpl, &array);
      MSize tpl_hmask;
      Node *node = lj_tab_node_snapshot_acq(tpl, &tpl_hmask);
      /* Grow template table, but preserve keys with nil values. */
      if ((tb_asize > tpl_asize && (1u << nhbits)-1 == tpl_hmask) ||
	  (tb_asize == tpl_asize && (1u << nhbits)-1 > tpl_hmask)) {
	MSize hmask = tpl_hmask;
	uint32_t i, asize;
	TValue *array;
	/* rec_template_mark_nil() can yield while resolving a raced table slot.
	** Copy one key, discard the raw generation, then restart from the current
	** root after the call. Already marked values make this loop finite. */
	for (;;) {
	  TValue key;
	  int found = 0;
	  node = lj_tab_node_snapshot_acq(tpl, &hmask);
	  for (i = 0; i <= hmask; i++) {
	    TValue val;
	    lj_tv_load_acq(&key, &node[i].key);
	    lj_tv_load_acq(&val, &node[i].val);
	    if (!tvisnil(&key) && tvisnil(&val)) {
	      found = 1;
	      break;
	    }
	  }
	  if (!found)
	    break;
	  rec_template_mark_nil(J, tpl, &key);
	}
	if (!tvisnil(&ix->keyv) && tref_isk(ix->key)) {
	  rec_template_mark_nil(J, tpl, &ix->keyv);
	}
	lj_gc_pubtab(J->L, tpl);
	lj_tab_resize(J->L, tpl, tb_asize, nhbits);
	node = lj_tab_node_snapshot_acq(tpl, &hmask);
	for (i = 0; i <= hmask; i++) {
	  TValue val;
	  lj_tv_load_acq(&val, &node[i].val);
	  /* This is safe, since template tables only hold immutable values. */
	  if (tvistab(&val))
	    lj_tab_storenil(J->L, &node[i].val);
	}
	/* The shape of the table may have changed. Clean up array part, too. */
	asize = (uint32_t)lj_tab_array_snapshot_acq(tpl, &array);
	for (i = 0; i < asize; i++) {
	  TValue val;
	  lj_tv_load_acq(&val, &array[i]);
	  if (tvistab(&val))
	    lj_tab_storenil(J->L, &array[i]);
	}
	J->retryrec = 1;  /* Abort the trace at the end of recording. */
      }
    }
  }
}
#endif

/* Record bounds-check. */
static void rec_idx_abc(jit_State *J, TRef asizeref, TRef ikey, uint32_t asize)
{
  /* Try to emit invariant bounds checks. */
  if ((J->record_flags & (JIT_F_OPT_LOOP|JIT_F_OPT_ABC)) ==
      (JIT_F_OPT_LOOP|JIT_F_OPT_ABC)) {
    IRRef ref = tref_ref(ikey);
    IRIns *ir = IR(ref);
    int32_t ofs = 0;
    IRRef ofsref = 0;
    /* Handle constant offsets. */
    if (ir->o == IR_ADD && irref_isk(ir->op2)) {
      ofsref = ir->op2;
      ofs = IR(ofsref)->i;
      ref = ir->op1;
      ir = IR(ref);
    }
    /* Got scalar evolution analysis results for this reference? */
    if (ref == J->scev.idx) {
      int32_t stop;
      lj_assertJ(irt_isint(J->scev.t) && ir->o == IR_SLOAD,
		 "only int SCEV supported");
      stop = numberVint(&(J->L->base - J->baseslot)[ir->op1 + FORL_STOP]);
      /* Runtime value for stop of loop is within bounds? */
      if ((uint64_t)stop + ofs < (uint64_t)asize) {
	/* Emit invariant bounds check for stop. */
	uint32_t abc = IRTG(IR_ABC, tref_isk(asizeref) ? IRT_U32 : IRT_P32);
	emitir(abc, asizeref, ofs == 0 ? J->scev.stop :
	       emitir(IRTI(IR_ADD), J->scev.stop, ofsref));
	/* Emit invariant bounds check for start, if not const or negative. */
	if (!(J->scev.dir && J->scev.start &&
	      (int64_t)IR(J->scev.start)->i + ofs >= 0))
	  emitir(abc, asizeref, ikey);
	return;
      }
    }
  }
  emitir(IRTGI(IR_ABC), asizeref, ikey);  /* Emit regular bounds check. */
}

#if LJ_HAS_X64_MT_JIT_HELPERS
static int rec_idx_tab_direct_array(jit_State *J, TRef tab)
{
  /* Pre-MT traces cannot race a secondary table resize, and first activation
  ** flushes all existing traces before secondary Lua code can run. After
  ** mt_entering or mt_active is visible, no TNEW/TDUP result is presumed local:
  ** it may have escaped through a peer-visible edge earlier in the same trace.
  ** Restore a local-table exemption only with explicit escape tracking.
  */
  UNUSED(tab);
  return !lj_record_mt_runtime_shared(J2G(J), J->L);
}
#endif

/* A recorder allocation is not proven thread-local until escape tracking can
** show that no earlier store/call published it. This predicate is only a
** fail-closed fence; it must never restore the old direct-access exemption. */
static int rec_idx_tab_unproven_alloc(jit_State *J, TRef tab)
{
  IRIns *ir;
  if (tref_ref(tab) < REF_FIRST)
    return 0;
  ir = IR(tref_ref(tab));
  return ir->o == IR_TNEW || ir->o == IR_TDUP;
}

int lj_record_mt_shared_tab(jit_State *J, TRef tab)
{
  UNUSED(tab);
  return lj_record_mt_runtime_shared(J2G(J), J->L);
}

static int rec_idx_mt_shared_tabop(jit_State *J, RecordIndex *ix)
{
  return lj_record_mt_shared_tab(J, ix->tab);
}

static TRef rec_tmpref_mode(jit_State *J, TRef tr, int mode);

/* Sample one active-MT lookup through the same enumerated roots used by mcode. */
static IRType rec_idx_mt_shared_sample(jit_State *J, RecordIndex *ix,
				       TValue *snap, TRef *constp,
				       int *nil_no_meta)
{
  /* Protected-call rollback checkpoints L2TG(J->L). Anchor the recorder
  ** inputs in that same authoritative owner TG instead of relying on the
  ** normally-equivalent TLS fallback returned through J2TG(J). */
  TGState *tg = L2TG(J->L);
  TValue *parentout, *keyroot;
  uint32_t parentidx, keyidx;
  int invalid;
#ifdef LUA_USE_ASSERT
  uint32_t anchorbase = lj_tg_root_anchor_top_acq(tg);
  uint64_t scratch1 = tg->tmptv.u64;
  uint64_t scratch2 = tg->tmptv2.u64;
  uint64_t scratch3 = tg->tmptv3.u64;
#endif
  /*
  ** ix carries recorder snapshots, not roots enumerated by GC2. Materialize
  ** both inputs in dedicated root anchors before a helper retry can safepoint.
  ** tmptv/tmptv2 are not available here: besides ordinary TValues, tmptv may
  ** encode a raw comparison-fixup PC, so saving it in a C local and restoring
  ** it after a safepoint would not retain a possible GC value. The rooted
  ** lookup/lease/wait call graph does not write either scratch word; keep the
  ** assert below as a regression invariant. The parent root is also the result
  ** root, matching the generated ABI.
  **
  ** Every local recorder-abort edge below either precedes the first push or
  ** explicitly pops in reverse order. If the lookup itself throws STOPREQ,
  ** lj_trace_ins()'s enclosing lj_vm_cpcall() restores the root-anchor top to
  ** its pre-trace_state checkpoint before propagating the external error.
  */
  if (LJ_UNLIKELY(!lj_tg_root_anchor_reserve_nothrow(J->L, tg)))
    lj_trace_err_info(J, LJ_TRERR_NYIBC);
  parentout = lj_tg_root_anchor_push(J->L, tg, &ix->tabv, &parentidx);
  if (LJ_UNLIKELY(!lj_tg_root_anchor_reserve_nothrow(J->L, tg))) {
    lj_tg_root_anchor_pop(tg, parentidx);
    lj_trace_err_info(J, LJ_TRERR_NYIBC);
  }
  keyroot = lj_tg_root_anchor_push(J->L, tg, &ix->keyv, &keyidx);
  lj_assertJ(parentout != NULL && keyroot != NULL,
	     "missing active-MT recorder lookup roots");
  lj_gc_pubroot(J->L, parentout);
  lj_gc_pubroot(J->L, keyroot);
  if (nil_no_meta != NULL)
    *nil_no_meta = 0;
#if LJ_TARGET_ARM64 && defined(LUAJIT_MT_ARM64_JIT_EXPERIMENTAL)
  /* Probe before the parent anchor becomes the result. Only this positive
  ** certificate permits a nil read or ordinary absent store to bypass
  ** mutable metamethod sampling. */
  if (nil_no_meta != NULL &&
      lj_tab_getnil_nometa_rooted_try(J->L, parentout, keyroot, parentout))
    *nil_no_meta = 1;
  else
#endif
    (void)lj_tab_gettv_rooted(J->L, parentout, keyroot, parentout);
  /* Inspect while the result is still an enumerated root. The local copy is
  ** only a scalar type-selection snapshot and is never dereferenced later.
  */
  lj_tv_load_acq(snap, parentout);
  invalid = tvistabinternal(snap) || !lj_tv_gcref_type_match(snap);
  if (constp != NULL) {
    *constp = invalid ? 0 : lj_record_constify(J, parentout);
    invalid |= *constp == 0;
  }
  lj_tg_root_anchor_pop(tg, keyidx);
  lj_tg_root_anchor_pop(tg, parentidx);
  lj_assertJ(tg->tmptv.u64 == scratch1 && tg->tmptv2.u64 == scratch2 &&
             tg->tmptv3.u64 == scratch3,
	     "rooted recorder lookup clobbered VM comparison scratch");
  lj_assertJ(lj_tg_root_anchor_top_acq(tg) == anchorbase,
	     "rooted recorder lookup leaked a root anchor");
  if (LJ_UNLIKELY(invalid))
    lj_trace_err_info(J, LJ_TRERR_NYIBC);
  return itype2irt(snap);
}

static TRef rec_idx_mt_shared_load(jit_State *J, RecordIndex *ix, IRType t,
				 int bounded, int nil_no_meta)
{
  TRef res;
  TRef parentout = rec_tmpref_mode(J, ix->tab,
				   IRTMPREF_IN1|IRTMPREF_OUT1);
  TRef key = rec_tmpref_mode(J, ix->key, IRTMPREF_IN2);
  UNUSED(bounded);
  UNUSED(nil_no_meta);
#if LJ_TARGET_ARM64 && defined(LUAJIT_MT_ARM64_JIT_EXPERIMENTAL)
  if (bounded && ((t == IRT_NIL && nil_no_meta) ||
      t == IRT_NUM || t == IRT_INT ||
      t == IRT_TRUE || t == IRT_FALSE ||
      t == IRT_STR || t == IRT_TAB || t == IRT_FUNC || t == IRT_THREAD ||
      t == IRT_UDATA || t == IRT_CDATA || t == IRT_LIGHTUD)) {
    /* A bounded read attempt never waits. Its false result side-exits before
    ** the rooted output is consumed. GC hits publish the result before their
    ** lease ends; the JIT phase lease then spans every later native use until
    ** an exit restores the snapshot into the Lua stack. */
    IRCallID helper = t == IRT_NIL ? IRCALL_lj_tab_getnil_nometa_rooted_try :
      (t == IRT_NUM || t == IRT_INT ||
                      t == IRT_TRUE || t == IRT_FALSE) &&
      (tref_isstr(ix->key) || tref_isnumber(ix->key) ||
       tref_istrue(ix->key) || tref_isfalse(ix->key)) ?
      IRCALL_lj_tab_getscalar_rooted_try : IRCALL_lj_tab_gettv_rooted_hit_try;
    TRef found = lj_ir_call(J, helper,
			    parentout, key, parentout);
    J->mergesnap = 0;
    emitir(IRTGI(IR_NE), found, lj_ir_kint(J, 0));
    lj_snap_add(J);  /* Type exits after a successful read must not replay. */
    J->mergesnap = 1;
    return lj_record_vload(J, parentout, 0, t);
  }

#endif
  res = lj_ir_call(J, IRCALL_lj_tab_gettv_rooted,
			 parentout, key, parentout);
  /*
  ** The helper has side effects and copies a raced shared-table value into its
  ** temporary result. Its following VLOAD guard belongs after those side effects,
  ** but IR_CALLS only schedules the normal side-effect snapshot for the next
  ** bytecode boundary. Add the guard snapshot here so a result-type exit resumes
  ** from the post-helper Lua state, not from an older replay point.
  */
  J->mergesnap = 0;
  lj_snap_add(J);
  J->mergesnap = 1;
  return lj_record_vload(J, res, 0, t);
}

/* Resolve the mutable cdata __call entry through enumerated roots. The base
** metatable replacement path flushes traces; retain the sampled table as a
** trace constant and guard its global root before the helper reads its slot. */
#if LJ_HASJIT_FFI_CALLXS
#if defined(LJ_TRACE_TEST_HELPERS) && defined(LJ_GC2_TEST_HELPERS)
static uint32_t record_test_cdata_call_capture_armed;
static uint32_t record_test_cdata_call_capture_entries;
static uint32_t record_test_cdata_call_capture_samples;
static uint32_t record_test_cdata_call_capture_consumed;

void lj_record_test_arm_cdata_call_capture(void)
{
  la_store32_rel(&record_test_cdata_call_capture_entries, 0);
  la_store32_rel(&record_test_cdata_call_capture_samples, 0);
  la_store32_rel(&record_test_cdata_call_capture_consumed, 0);
  la_store32_rel(&record_test_cdata_call_capture_armed, 1);
}

void lj_record_test_abort_cdata_call_capture(void)
{
  la_store32_rel(&record_test_cdata_call_capture_armed, 0);
  lj_meta_test_mt_capture_abort();
}

uint32_t lj_record_test_cdata_call_capture_entries(void)
{
  return la_load32_acq(&record_test_cdata_call_capture_entries);
}

uint32_t lj_record_test_cdata_call_capture_samples(void)
{
  return la_load32_acq(&record_test_cdata_call_capture_samples);
}

uint32_t lj_record_test_cdata_call_capture_consumed(void)
{
  return la_load32_acq(&record_test_cdata_call_capture_consumed);
}

uint32_t lj_record_test_cdata_call_capture_armed(void)
{
  return la_load32_acq(&record_test_cdata_call_capture_armed);
}
#endif

static int rec_mm_cdata_call_shared(jit_State *J, RecordIndex *ix, GCtab *mt)
{
  RecordIndex mix;
  TValue snap;
  GCstr *mmstr;
  TRef kfunc, kmt, mtref, mobj;
  IRType type;
#if defined(LJ_TRACE_TEST_HELPERS) && defined(LJ_GC2_TEST_HELPERS)
  (void)la_add32_acqrel(&record_test_cdata_call_capture_entries, 1);
#endif
  if (mt == NULL)
    return 0;
  mmstr = mmname_str(J2G(J), MM_call);
  kmt = lj_ir_ktab(J, mt);
  mtref = lj_ir_ggfload(J, IRT_TAB,
    GG_OFS(g.gcroot[GCROOT_BASEMT+itypemap(&ix->tabv)]));
  emitir(IRTG(IR_EQ, IRT_TAB), mtref, kmt);
  mix.tab = kmt;
  settabV(J->L, &mix.tabv, mt);
  mix.key = lj_ir_kstr(J, mmstr);
  setstrV(J->L, &mix.keyv, mmstr);
  mix.val = 0;
  mix.idxchain = 0;
  type = rec_idx_mt_shared_sample(J, &mix, &snap, &kfunc, NULL);
#if defined(LJ_TRACE_TEST_HELPERS) && defined(LJ_GC2_TEST_HELPERS)
  if (type == IRT_FUNC && tvisfunc(&snap))
    (void)la_add32_acqrel(&record_test_cdata_call_capture_samples, 1);
#endif
  if (type != IRT_FUNC || !tvisfunc(&snap))
    return 0;
#if defined(LJ_TRACE_TEST_HELPERS) && defined(LJ_GC2_TEST_HELPERS)
  {
    uint32_t expect = 1;
    /* Deterministically pause the subsequent VM-side __call selection after
    ** this recorder sample. The existing metatable-capture test gate lets a
    ** peer perform an ordinary shared rawset at that exact interpreter seam. */
    if (la_cas32(&record_test_cdata_call_capture_armed, &expect, 0,
		 LA_ACQ_REL, LA_ACQ)) {
      (void)la_add32_acqrel(&record_test_cdata_call_capture_consumed, 1);
      lj_meta_test_mt_capture_pause(gcV(&ix->tabv));
    }
  }
#endif
  /* CALLXS retains its separately certified lookup/result snapshot grammar. */
  mobj = rec_idx_mt_shared_load(J, &mix, IRT_FUNC, 0, 0);
  lj_assertJ(tref_isfunc(kfunc), "missing rooted cdata __call function");
  UNUSED(kfunc);
  ix->mt = kmt;
  ix->mtv = mt;
  copyTV(J->L, &ix->mobjv, &snap);
  ix->mobj = mobj;
  return 1;
}
#endif

#if LJ_HAS_X64_MT_JIT_HELPERS
static int rec_idx_tab_array_has_hdr(const GCtab *t, const TValue *array)
{
  int8_t colo;
  if (array == NULL)
    return 0;
#if LJ_MAX_COLOSIZE != 0
  colo = lj_tab_colo_acq(t);
  if (colo > 0)
    return 0;
  if (colo < 0) {
    const TValue *coloarray = (const TValue *)(const void *)
      ((const char *)(const void *)t + sizeof(GCtab));
    if (array == coloarray)
      return 0;
  }
#else
  UNUSED(t);
#endif
  return 1;
}

static TRef rec_idx_array_hdr_asize(jit_State *J, TRef arrayref)
{
  TRef hdrref = emitir(IRT(IR_ADD, IRT_PGC), arrayref,
		       lj_ir_kintpgc(J, -(int32_t)sizeof(TabArrayHdr)));
  return emitir(IRTI(IR_XLOAD), hdrref, IRXLOAD_POLLBOUND);
}

static void rec_idx_array_hdr_guards(jit_State *J, TRef tab, TRef arrayref)
{
  emitir(IRTG(IR_NE, IRT_PGC), arrayref, lj_ir_kptr(J, NULL));
#if LJ_MAX_COLOSIZE != 0
  {
    TRef coloref = emitir(IRT(IR_ADD, IRT_PGC), tab,
			  lj_ir_kintpgc(J, sizeof(GCtab)));
    emitir(IRTG(IR_NE, IRT_PGC), arrayref, coloref);
  }
#else
  UNUSED(tab);
#endif
}

static TRef rec_idx_array_asize_ref(jit_State *J, GCtab *t, TRef tab,
				    TValue *record_array, int direct_array)
{
  if (!direct_array && rec_idx_tab_array_has_hdr(t, record_array)) {
    TRef arrayref = emitir(IRT(IR_FLOAD, IRT_PGC), tab, IRFL_TAB_ARRAY);
    /* Shared separated non-array bounds use TabArrayHdr.asize. */
    rec_idx_array_hdr_guards(J, tab, arrayref);
    return rec_idx_array_hdr_asize(J, arrayref);
  }
  return emitir(IRTI(IR_FLOAD), tab, IRFL_TAB_ASIZE);
}
#endif

/* Record indexed key lookup. */
static TRef rec_idx_key(jit_State *J, RecordIndex *ix, IRRef *rbref,
			IRType1 *rbguard)
{
  TRef key;
  GCtab *t = tabV(&ix->tabv);
  MSize hrefk_hmask;
  Node *hrefk_node;
  ix->oldv = lj_tab_get(J->L, t, &ix->keyv);  /* Lookup previous value. */
  /* lj_tab_get() may yield and service a handshake while retrying a raced
  ** generation. Acquire the recorder's raw hash snapshot only afterwards. */
  hrefk_node = lj_tab_node_snapshot_acq(t, &hrefk_hmask);
  *rbref = 0;
  rbguard->irt = 0;

  /* Integer keys are looked up in the array part first. */
  key = ix->key;
  if (tref_isnumber(key)) {
    int32_t k;
    if (tvisint(&ix->keyv)) {
      k = intV(&ix->keyv);
    } else {
      int64_t i64;
      if (!lj_num2int_check(numV(&ix->keyv), i64, k)) k = LJ_MAX_ASIZE;
    }
    if ((MSize)k < LJ_MAX_ASIZE) {  /* Potential array key? */
      TRef ikey = lj_opt_narrow_index(J, key);
      TRef asizeref;
      TValue *record_array;
      MSize asize = lj_tab_array_snapshot_acq(t, &record_array);
#if LJ_HAS_X64_MT_JIT_HELPERS
      int direct_array = rec_idx_tab_direct_array(J, ix->tab);
#else
      UNUSED(record_array);
#endif
      if ((MSize)k < asize) {  /* Currently an array key? */
	TRef arrayref;
#if LJ_HAS_X64_MT_JIT_HELPERS
	arrayref = emitir(IRT(IR_FLOAD, IRT_PGC), ix->tab, IRFL_TAB_ARRAY);
	if (!direct_array && rec_idx_tab_array_has_hdr(t, record_array)) {
	  /* Shared separated AREF pairs slots with TabArrayHdr.asize. */
	  rec_idx_array_hdr_guards(J, ix->tab, arrayref);
	  asizeref = rec_idx_array_hdr_asize(J, arrayref);
	  rec_idx_abc(J, asizeref, ikey, asize);
	} else {
#endif
	  asizeref = emitir(IRTI(IR_FLOAD), ix->tab, IRFL_TAB_ASIZE);
	  rec_idx_abc(J, asizeref, ikey, asize);
#if LJ_HAS_X64_MT_JIT_HELPERS
	  if (!direct_array) {
	    TRef arrayref2 = emitir(IRT(IR_FLOAD, IRT_PGC), ix->tab,
				    IRFL_TAB_ARRAY);
	    /* Shared AREF guards TAB_ARRAY pair stability. */
	    emitir(IRTG(IR_EQ, IRT_PGC), arrayref2, arrayref);
	  }
	}
#else
	arrayref = emitir(IRT(IR_FLOAD, IRT_PGC), ix->tab, IRFL_TAB_ARRAY);
#endif
	return emitir(IRT(IR_AREF, IRT_PGC), arrayref, ikey);
      } else {  /* Currently not in array (may be an array extension)? */
#if LJ_HAS_X64_MT_JIT_HELPERS
	asizeref = rec_idx_array_asize_ref(J, t, ix->tab, record_array,
					   direct_array);
#else
	asizeref = emitir(IRTI(IR_FLOAD), ix->tab, IRFL_TAB_ASIZE);
#endif
	emitir(IRTGI(IR_ULE), asizeref, ikey);  /* Inv. bounds check. */
	if (k == 0 && tref_isk(key))
	  key = lj_ir_knum_zero(J);  /* Canonicalize 0 or +-0.0 to +0.0. */
	/* And continue with the hash lookup. */
      }
    } else if (!tref_isk(key)) {
      /* We can rule out const numbers which failed the integerness test
      ** above. But all other numbers are potential array keys.
      */
      TValue *record_array;
      MSize asize = lj_tab_array_snapshot_acq(t, &record_array);
      if (asize == 0) {  /* True sparse tables have an empty array part. */
	/* Guard that the array part stays empty. */
	TRef tmp;
#if LJ_HAS_X64_MT_JIT_HELPERS
	int direct_array = rec_idx_tab_direct_array(J, ix->tab);
	tmp = rec_idx_array_asize_ref(J, t, ix->tab, record_array,
				      direct_array);
#else
	UNUSED(record_array);
	tmp = emitir(IRTI(IR_FLOAD), ix->tab, IRFL_TAB_ASIZE);
#endif
	emitir(IRTGI(IR_EQ), tmp, lj_ir_kint(J, 0));
      } else {
	lj_trace_err(J, LJ_TRERR_NYITMIX);
      }
    }
  }

#if LJ_HAS_X64_MT_JIT_HELPERS
  /* Empty-hash misses fall through to HREF so x64 uses TabNodeHdr.hmask. */
#else
  if (hrefk_hmask == 0) {  /* Shortcut for empty hash part. */
    /* Guard that the hash part stays empty. */
    TRef tmp = emitir(IRTI(IR_FLOAD), ix->tab, IRFL_TAB_HMASK);
    emitir(IRTGI(IR_EQ), tmp, lj_ir_kint(J, 0));
    return lj_ir_kkptr(J, niltvg(J2G(J)));
  }
#endif
  /* Otherwise the key is located in the hash part. */
  if (tref_isinteger(key))  /* Hash keys are based on numbers, not ints. */
    key = emitir(IRTN(IR_CONV), key, IRCONV_NUM_INT);
  if (tref_isk(key)) {
    /* Optimize lookup of constant hash keys. */
    MSize cur_hmask;
    Node *cur_node = lj_tab_node_snapshot_acq(t, &cur_hmask);
    if (hrefk_node == cur_node &&
	hrefk_hmask == cur_hmask) {
      uintptr_t oldvaddr = (uintptr_t)(const void *)ix->oldv;
      uintptr_t nodeaddr = (uintptr_t)(const void *)&hrefk_node[0].val;
      GCSize hslot = oldvaddr >= nodeaddr ? (GCSize)(oldvaddr-nodeaddr) :
		     ~(GCSize)0;
      if (hslot <= hrefk_hmask*(GCSize)sizeof(Node) &&
	  hslot <= 65535*(GCSize)sizeof(Node)) {
	TRef node, kslot;
#if !LJ_HAS_X64_MT_JIT_HELPERS
	TRef hm;
#endif
	*rbref = J->cur.nins;  /* Mark possible rollback point. */
	*rbguard = J->guardemit;
#if !LJ_HAS_X64_MT_JIT_HELPERS
	hm = emitir(IRTI(IR_FLOAD), ix->tab, IRFL_TAB_HMASK);
	emitir(IRTGI(IR_EQ), hm, lj_ir_kint(J, (int32_t)hrefk_hmask));
#endif
	node = emitir(IRT(IR_FLOAD, IRT_PGC), ix->tab, IRFL_TAB_NODE);
	/* x64 HREFK guards the constant slot against the loaded node header,
	** avoiding the GCtab.hmask mirror as a correctness source. */
	kslot = lj_ir_kslot(J, key, (IRRef)(hslot / sizeof(Node)));
	return emitir(IRTG(IR_HREFK, IRT_PGC), node, kslot);
      }
    }
  }
  /* Fall back to a regular hash lookup. */
  return emitir(IRT(IR_HREF, IRT_PGC), ix->tab, key);
}

/* Determine whether a key is NOT one of the fast metamethod names. */
static int nommstr(jit_State *J, TRef key)
{
  if (tref_isstr(key)) {
    if (tref_isk(key)) {
      GCstr *str = ir_kstr(IR(tref_ref(key)));
      uint32_t mm;
      for (mm = 0; mm <= MM_FAST; mm++)
	if (mmname_str(J2G(J), mm) == str)
	  return 0;  /* MUST be one the fast metamethod names. */
    } else {
      return 0;  /* Variable string key MAY be a metamethod name. */
    }
  }
  return 1;  /* CANNOT be a metamethod name. */
}

static IRRef rec_idx_poll_alias_limit(jit_State *J)
{
  IRRef lim = J->chain[IR_LOOP];
  if (J->chain[IR_XBAR] > lim) lim = J->chain[IR_XBAR];
  if (J->chain[IR_XPOLL] > lim) lim = J->chain[IR_XPOLL];
  return lim;
}

static int rec_idx_no_call_since(jit_State *J, IRRef lim)
{
  IROp op;
  for (op = IR_CALLN; op <= IR_CALLXS; op++)
    if (J->chain[op] > lim)
      return 0;
  return 1;
}

static TRef rec_idx_fwd_latest_store(jit_State *J, RecordIndex *ix)
{
  IRRef astore = J->chain[IR_ASTORE];
  IRRef hstore = J->chain[IR_HSTORE];
  IRRef ref = astore > hstore ? astore : hstore;
  IRRef lim = rec_idx_poll_alias_limit(J);
  IRIns *store, *xr;
  IRRef tab, key, xtab, xkey;
  IRType t;

  if (ref <= lim || !rec_idx_no_call_since(J, ref))
    return 0;
  store = IR(ref);
  if (irt_isnil(store->t))
    return 0;
  xr = IR(store->op1);
  if (xr->o == IR_AREF || xr->o == IR_HREFK) {
    xtab = IR(xr->op1)->op1;
    xkey = xr->op2;
  } else if (xr->o == IR_HREF || xr->o == IR_NEWREF) {
    xtab = xr->op1;
    xkey = xr->op2;
  } else {
    return 0;
  }
  tab = tref_ref(ix->tab);
  key = tref_ref(xr->o == IR_AREF && tref_isnumber(ix->key) ?
		 lj_opt_narrow_index(J, ix->key) : ix->key);
  if (IR(xkey)->o == IR_KSLOT) xkey = IR(xkey)->op1;
  if (IR(key)->o == IR_KSLOT) key = IR(key)->op1;
  if (xtab != tab || xkey != key)
    return 0;
  t = irt_t(IR(store->op2)->t);
  return irtype_ispri(t) ? TREF_PRI(t) : TREF(store->op2, t);
}

/* Record indexed load/store. */
TRef lj_record_idx(jit_State *J, RecordIndex *ix)
{
  TRef xref;
  IROp xrefop, loadop;
  IRRef rbref;
  IRType1 rbguard;
  cTValue *oldv;
  cTValue *oldtv;
  TValue oldsnap;
  int mt_shared_store = 0;

  while (!tref_istab(ix->tab)) { /* Handle non-table lookup. */
    /* Never call raw lj_record_idx() on non-table. */
    lj_assertJ(ix->idxchain != 0, "bad usage");
    if (!lj_record_mm_lookup(J, ix, ix->val ? MM_newindex : MM_index))
      lj_trace_err(J, LJ_TRERR_NOMM);
  handlemm:
    if (tref_isfunc(ix->mobj)) {  /* Handle metamethod call. */
      BCReg func = rec_mm_prep(J, ix->val ? lj_cont_nop : lj_cont_ra);
      TRef *base = J->base + func + LJ_FR2;
      TValue *tv = J->L->base + func + LJ_FR2;
      base[-LJ_FR2] = ix->mobj; base[1] = ix->tab; base[2] = ix->key;
      setfuncV(J->L, tv-LJ_FR2, funcV(&ix->mobjv));
      copyTV(J->L, tv+1, &ix->tabv);
      copyTV(J->L, tv+2, &ix->keyv);
      if (ix->val) {
	base[3] = ix->val;
	copyTV(J->L, tv+3, &ix->valv);
	lj_state_stack_pubrange(J->L, J->L);
	lj_record_call(J, func, 3);  /* mobj(tab, key, val) */
	return 0;
      } else {
	lj_state_stack_pubrange(J->L, J->L);
	lj_record_call(J, func, 2);  /* res = mobj(tab, key) */
	return 0;  /* No result yet. */
      }
    }
#if LJ_HASBUFFER
    /* The index table of buffer objects is treated as immutable. */
    if (ix->mt == TREF_NIL && !ix->val &&
	tref_isudata(ix->tab) &&
	lj_udata_udtype_acq(udataV(&ix->tabv)) == UDTYPE_BUFFER &&
	tref_istab(ix->mobj) && tref_isstr(ix->key) && tref_isk(ix->key)) {
      cTValue *val = lj_tab_getstr(tabV(&ix->mobjv), strV(&ix->keyv));
      if (val) {
	TValue valv;
	TRef tr;
	lj_tv_load_acq(&valv, val);
	tr = lj_record_constify(J, &valv);
	if (tr) return tr;  /* Specialize to the value, i.e. a method. */
      }
    }
#endif
    /* Otherwise retry lookup with metaobject. */
    ix->tab = ix->mobj;
    copyTV(J->L, &ix->tabv, &ix->mobjv);
    if (--ix->idxchain == 0)
      lj_trace_err(J, LJ_TRERR_IDXLOOP);
  }

  /* First catch nil and NaN keys for tables. */
  if (tvisnil(&ix->keyv) || (tvisnum(&ix->keyv) && tvisnan(&ix->keyv))) {
    if (ix->val)  /* Better fail early. */
      lj_trace_err(J, LJ_TRERR_STORENN);
    if (tref_isk(ix->key)
#if LJ_TARGET_ARM64 && defined(LUAJIT_MT_ARM64_JIT_EXPERIMENTAL)
	/* The bounded active-MT path below must still guard __index absence. */
	&& !rec_idx_mt_shared_tabop(J, ix)
#endif
       ) {
      if (ix->idxchain && lj_record_mm_lookup(J, ix, MM_index))
	goto handlemm;
      return TREF_NIL;
    }
  }

  if (ix->val == 0) {
    TRef res = rec_idx_fwd_latest_store(J, ix);
    if (res)
      return res;
    if (rec_idx_mt_shared_tabop(J, ix)) {
      TValue oldsnap;
      int nil_no_meta;
      IRType t = rec_idx_mt_shared_sample(J, ix, &oldsnap, NULL, &nil_no_meta);
      /*
      ** Sample through the same rooted protocol used by generated code. The
      ** recorder uses this copy only to choose the VLOAD guard type; it must
      ** never retain a raw slot from a generation which a peer can retire.
      */
      if (tvisnil(&oldsnap) && !nil_no_meta && ix->idxchain &&
	  lj_record_mm_lookup(J, ix, MM_index))
	goto handlemm;
      return rec_idx_mt_shared_load(J, ix, t, 1, nil_no_meta);
    }
  } else {
    mt_shared_store = rec_idx_mt_shared_tabop(J, ix);
    if (mt_shared_store) {
      int keybarrier = tref_isgcv(ix->key) && !tref_isnil(ix->val);
      int nil_no_meta = 0;
      if (rec_idx_tab_unproven_alloc(J, ix->tab))
	lj_trace_err_info(J, LJ_TRERR_NYIBC);
      (void)rec_idx_mt_shared_sample(J, ix, &oldsnap, NULL,
	(tref_isnil(ix->val) || ix->idxchain) ? &nil_no_meta : NULL);
      /*
      ** Active-MT stores must not record raw HREF/AREF/NEWREF probes: a
      ** concurrent resize can retire that generation before generated code
      ** reaches the store. Sample from enumerated TG roots only to pick the
      ** semantic store class, then route the runtime operation through helpers
      ** that re-lookup the key and own resize/forwarding retries. A previous-nil
      ** metamethod-sensitive store fails closed in lj_record_mm_lookup().
      */
      if (tref_isnil(ix->val)) {
	/* Preserve the existing fail-closed metamethod rule when recording an
	** absent sample. Existing-key nil deletion is raw Lua semantics even when
	** __newindex exists; the runtime helper re-resolves and handles a key that
	** becomes absent after recording by declining unless the current meta is
	** NULL. */
	if (tvisnil(&oldsnap) && !nil_no_meta && ix->idxchain &&
	    lj_record_mm_lookup(J, ix, MM_newindex))
	  goto handlemm;
	TRef parent = rec_tmpref_mode(J, ix->tab, IRTMPREF_IN1);
	TRef key = rec_tmpref_mode(J, ix->key, IRTMPREF_IN2);
	TRef ok = lj_ir_call(J, IRCALL_lj_tab_storenil_rooted,
			     parent, key);
	emitir(IRTGI(IR_NE), ok, lj_ir_kint(J, 0));
	J->needsnap = 1;
	return 0;
      }
      if (tvisnil(&oldsnap)
#if LJ_TARGET_ARM64 && defined(LUAJIT_MT_ARM64_JIT_EXPERIMENTAL)
          || !ix->idxchain
#endif
          ) {
#if LJ_TARGET_ARM64 && defined(LUAJIT_MT_ARM64_JIT_EXPERIMENTAL)
	/* Raw stores need no metamethod certificate; ordinary indexed stores use
	** only a positive rooted NULL-meta sample. Both helpers re-resolve the
	** key and generation before publishing any insertion. */
	if ((!ix->idxchain || nil_no_meta) && !tref_isnil(ix->val) &&
	    (tref_isnumber(ix->val) || tref_istrue(ix->val) ||
	     tref_isfalse(ix->val) || tref_isgcv(ix->val) ||
	     tref_islightud(ix->val))) {
	  TRef parent = rec_tmpref_mode(J, ix->tab, IRTMPREF_IN1);
	  TRef key = rec_tmpref_mode(J, ix->key, IRTMPREF_IN2);
	  TRef value;
	  if (!LJ_DUALNUM && tref_isinteger(ix->val))
	    ix->val = emitir(IRTN(IR_CONV), ix->val, IRCONV_NUM_INT);
	  value = rec_tmpref_mode(J, ix->val, IRTMPREF_IN3);
	  IRCallID helper = ix->idxchain ? IRCALL_lj_tab_storenew_rooted :
					     IRCALL_lj_tab_storeraw_rooted;
	  TRef ok = lj_ir_call(J, helper,
			       parent, key, value);
	  emitir(IRTGI(IR_NE), ok, lj_ir_kint(J, 0));
	  J->needsnap = 1;
	  return 0;
	}
#endif
	if (ix->idxchain && lj_record_mm_lookup(J, ix, MM_newindex))
	  goto handlemm;
	/* Retain the pre-existing fallback for values outside this helper's
	** deliberately bounded ordinary TValue domain. */
	if (!tref_isnil(ix->val)) {
	  TRef key = rec_tmpref_mode(J, ix->key,
				     IRTMPREF_IN1|IRTMPREF_IN2);
	  TRef src;
	  if (!LJ_DUALNUM && tref_isinteger(ix->val))
	    ix->val = emitir(IRTN(IR_CONV), ix->val, IRCONV_NUM_INT);
	  src = rec_tmpref(J, ix->val);
	  (void)lj_ir_call(J, IRCALL_lj_tab_storetv_forjit_newref,
			   ix->tab, lj_ir_kptr(J, NULL), src, key);
	  if (tref_isgcv(ix->val))
	    emitir(IRT(IR_TBAR, IRT_NIL), ix->tab, REF_NIL);
	  else if (keybarrier)
	    emitir(IRT(IR_TBAR, IRT_NIL), ix->tab, ix->key);
	  /* Clearing nomm without first sampling a mutable metatable edge is
	  ** conservative and semantically harmless for tables with no metatable. */
	  if (!nommstr(J, ix->key)) {
	    TRef fref = emitir(IRT(IR_FREF, IRT_PGC), ix->tab, IRFL_TAB_NOMM);
	    emitir(IRT(IR_FSTORE, IRT_U8), fref, lj_ir_kint(J, 0));
	  }
	}
	J->needsnap = 1;
	return 0;
      } else {
#if LJ_TARGET_ARM64 && defined(LUAJIT_MT_ARM64_JIT_EXPERIMENTAL)
	if (tref_isnumber(ix->val) || tref_istrue(ix->val) ||
	    tref_isfalse(ix->val)) {
	  TRef parent, key, value, ok;
	  IRCallID helper;
	  if (tref_isnumber(ix->val)) {
	    value = tref_isinteger(ix->val) ?
	      emitir(IRTN(IR_CONV), ix->val, IRCONV_NUM_INT) : ix->val;
	    helper = IRCALL_lj_tab_storenum_rooted;
	  } else {
	    value = lj_ir_kint(J, tref_istrue(ix->val));
	    helper = IRCALL_lj_tab_storebool_rooted;
	  }
	  parent = rec_tmpref_mode(J, ix->tab, IRTMPREF_IN1);
	  key = rec_tmpref_mode(J, ix->key, IRTMPREF_IN2);
	  ok = lj_ir_call(J, helper, parent, key, value);
	  emitir(IRTGI(IR_NE), ok, lj_ir_kint(J, 0));
	  J->needsnap = 1;
	  return 0;
	}
	if (tref_isgcv(ix->val) || tref_islightud(ix->val)) {
	  TRef parent = rec_tmpref_mode(J, ix->tab, IRTMPREF_IN1);
	  TRef key = rec_tmpref_mode(J, ix->key, IRTMPREF_IN2);
	  TRef value = rec_tmpref_mode(J, ix->val, IRTMPREF_IN3);
	  TRef ok = lj_ir_call(J, IRCALL_lj_tab_storegc_rooted,
			      parent, key, value);
	  emitir(IRTGI(IR_NE), ok, lj_ir_kint(J, 0));
	  J->needsnap = 1;
	  return 0;
	}
#endif
	TRef key = rec_tmpref_mode(J, ix->key, IRTMPREF_IN1|IRTMPREF_IN2);
	TRef src;
	TRef ok;
	if (!LJ_DUALNUM && tref_isinteger(ix->val))
	  ix->val = emitir(IRTN(IR_CONV), ix->val, IRCONV_NUM_INT);
	src = rec_tmpref(J, ix->val);
	ok = lj_ir_call(J, IRCALL_lj_tab_storetv_existing_forjit,
			ix->tab, key, src);
	emitir(IRTGI(IR_NE), ok, lj_ir_kint(J, 0));
	if (tref_isgcv(ix->val))
	  emitir(IRT(IR_TBAR, IRT_NIL), ix->tab, REF_NIL);
	else if (keybarrier)
	  emitir(IRT(IR_TBAR, IRT_NIL), ix->tab, ix->key);
	if (!nommstr(J, ix->key)) {
	  TRef fref = emitir(IRT(IR_FREF, IRT_PGC), ix->tab, IRFL_TAB_NOMM);
	  emitir(IRT(IR_FSTORE, IRT_U8), fref, lj_ir_kint(J, 0));
	}
	J->needsnap = 1;
	return 0;
      }
    }
  }

  /* Record the key lookup. */
  xref = rec_idx_key(J, ix, &rbref, &rbguard);
  xrefop = IR(tref_ref(xref))->o;
  loadop = xrefop == IR_AREF ? IR_ALOAD : IR_HLOAD;
  /* The lj_meta_tset() inconsistency is gone, but better play safe. */
  oldv = xrefop == IR_KKPTR ? (cTValue *)ir_kptr(IR(tref_ref(xref))) : ix->oldv;
  oldtv = oldv;
  if (mt_shared_store) {
    lj_tv_load_acq(&oldsnap, oldv);
    /*
    ** Store recording also uses the sampled old value for barriers and typed
    ** checks. Do not let transient table sentinels or stale GC payloads shape
    ** helper-backed store IR.
    */
    if (tvistabinternal(&oldsnap) || !lj_tv_gcref_type_match(&oldsnap))
      lj_trace_err_info(J, LJ_TRERR_NYIBC);
    oldtv = &oldsnap;
  }

  if (ix->val == 0) {  /* Indexed load */
    IRType t = itype2irt(oldv);
    TRef res;
    if (oldv == niltvg(J2G(J))) {
      emitir(IRTG(IR_EQ, IRT_PGC), xref, lj_ir_kkptr(J, niltvg(J2G(J))));
      res = TREF_NIL;
    } else {
      res = emitir(IRTG(loadop, t), xref, 0);
    }
    if (tref_ref(res) < rbref) {  /* HREFK + load forwarded? */
      lj_ir_rollback(J, rbref);  /* Rollback to eliminate hmask guard. */
      J->guardemit = rbguard;
    }
    if (t == IRT_NIL && ix->idxchain && lj_record_mm_lookup(J, ix, MM_index))
      goto handlemm;
    if (irtype_ispri(t)) res = TREF_PRI(t);  /* Canonicalize primitives. */
    return res;
  } else {  /* Indexed store. */
    GCtab *mt = lj_tab_metatable_acq(tabV(&ix->tabv));
    int keybarrier = tref_isgcv(ix->key) && !tref_isnil(ix->val);
    if (mt_shared_store && !tvisnil(oldtv)) {
      TRef key = rec_tmpref_mode(J, ix->key, IRTMPREF_IN1|IRTMPREF_IN2);
      TRef src;
      TRef ok;
      if (!LJ_DUALNUM && tref_isinteger(ix->val))
	ix->val = emitir(IRTN(IR_CONV), ix->val, IRCONV_NUM_INT);
      src = rec_tmpref(J, ix->val);
      /*
      ** Existing-key stores in active MT must not carry a recorded hash/array
      ** slot into machine code: concurrent resize can retire that generation
      ** before the trace reaches the store. Re-lookup the key in the helper and
      ** guard that it still names a non-nil slot; nil/new-key and metamethod
      ** semantics continue through the normal NEWREF/MM paths below.
      */
      ok = lj_ir_call(J, IRCALL_lj_tab_storetv_existing_forjit,
		      ix->tab, key, src);
      emitir(IRTGI(IR_NE), ok, lj_ir_kint(J, 0));
      if (tref_isgcv(ix->val))
	emitir(IRT(IR_TBAR, IRT_NIL), ix->tab, REF_NIL);
      else if (keybarrier)
	emitir(IRT(IR_TBAR, IRT_NIL), ix->tab, ix->key);
      if (!nommstr(J, ix->key)) {
	TRef fref = emitir(IRT(IR_FREF, IRT_PGC), ix->tab, IRFL_TAB_NOMM);
	emitir(IRT(IR_FSTORE, IRT_U8), fref, lj_ir_kint(J, 0));
      }
      J->needsnap = 1;
      return 0;
    }
    if (mt_shared_store && ix->idxchain && mt && tvisnil(oldtv)) {
	TValue motv;
	cTValue *mo = lj_tab_getstr(mt, mmname_str(J2G(J), MM_newindex));
	if (mo) {
	  lj_tv_load_acq(&motv, mo);
	  if (!tvisnil(&motv))
	    lj_trace_err_info(J, LJ_TRERR_NYIBC);
	}
    }
#if LJ_HAS_X64_MT_JIT_HELPERS
    /* Numeric NEWREF/HSTORE uses the generic returned-slot helper. */
    /* Previous-nil in-bounds ASTORE/HSTORE uses the helper bridge. */
#else
    if (loadop == IR_HLOAD)
      lj_trace_err_info(J, LJ_TRERR_NYIBC);  /* No raw hash HSTORE. */
    if (loadop == IR_ALOAD)
      lj_trace_err_info(J, LJ_TRERR_NYIBC);  /* No raw array ASTORE. */
#endif
    if (tref_ref(xref) < rbref) {  /* HREFK forwarded? */
      lj_ir_rollback(J, rbref);  /* Rollback to eliminate hmask guard. */
      J->guardemit = rbguard;
    }
    if (tvisnil(oldtv)) {  /* Previous value was nil? */
      /* Need to duplicate the hasmm check for the early guards. */
      int hasmm = 0;
      if (ix->idxchain && mt) {
	TValue motv;
	cTValue *mo = lj_tab_getstr(mt, mmname_str(J2G(J), MM_newindex));
	if (mo) {
	  lj_tv_load_acq(&motv, mo);
	  hasmm = !tvisnil(&motv);
	}
      }
      if (hasmm)
	emitir(IRTG(loadop, IRT_NIL), xref, 0);  /* Guard for nil value. */
      else if (xrefop == IR_HREF)
	emitir(IRTG(oldv == niltvg(J2G(J)) ? IR_EQ : IR_NE, IRT_PGC),
	       xref, lj_ir_kkptr(J, niltvg(J2G(J))));
      if (ix->idxchain && lj_record_mm_lookup(J, ix, MM_newindex)) {
	if (!hasmm)
	  lj_trace_err_info(J, LJ_TRERR_NYIBC);
	goto handlemm;
      }
      if (hasmm)
	lj_trace_err_info(J, LJ_TRERR_NYIBC);
      if (oldv == niltvg(J2G(J))) {  /* Need to insert a new key. */
	TRef key = ix->key;
	if (tref_isinteger(key)) {  /* NEWREF needs a TValue as a key. */
	  key = emitir(IRTN(IR_CONV), key, IRCONV_NUM_INT);
	} else if (tref_isnum(key)) {
	  if (tref_isk(key)) {
	    if (tvismzero(&ix->keyv))
	      key = lj_ir_knum_zero(J);  /* Canonicalize -0.0 to +0.0. */
	  } else {
	    emitir(IRTG(IR_EQ, IRT_NUM), key, key);  /* Check for !NaN. */
	  }
	}
	xref = emitir(IRT(IR_NEWREF, IRT_PGC), ix->tab, key);
	keybarrier = 0;  /* NEWREF already takes care of the key barrier. */
#ifdef LUAJIT_ENABLE_TABLE_BUMP
	if ((J->record_flags & JIT_F_OPT_SINK))  /* Avoid a separate flag. */
	  rec_idx_bump(J, ix);
#endif
      }
    } else if (!lj_opt_fwd_wasnonnil(J, loadop, tref_ref(xref))) {
      /* Cannot derive that the previous value was non-nil, must do checks. */
      if (xrefop == IR_HREF) {  /* Guard against store to niltv. */
	emitir(IRTG(IR_NE, IRT_PGC), xref, lj_ir_kkptr(J, niltvg(J2G(J))));
	/* The runtime guard proves this is an existing non-nil slot. For
	** strong keys, the key edge was established by the original insertion.
	** Weak-key tables must not get a synthetic strong edge from a numeric
	** update.
	*/
	keybarrier = 0;
      }
      if (ix->idxchain) {  /* Metamethod lookup required? */
	/* A check for NULL metatable is cheaper (hoistable) than a load. */
	if (!mt) {
	  TRef mtref = emitir(IRT(IR_FLOAD, IRT_TAB), ix->tab, IRFL_TAB_META);
	  emitir(IRTG(IR_EQ, IRT_TAB), mtref, lj_ir_knull(J, IRT_TAB));
	} else {
	  IRType t = itype2irt(oldtv);
	  emitir(IRTG(loadop, t), xref, 0);  /* Guard for non-nil value. */
	}
      }
    } else {
      keybarrier = 0;  /* Previous non-nil value kept the key alive. */
    }
    /* Convert int to number before storing. */
    if (!LJ_DUALNUM && tref_isinteger(ix->val))
      ix->val = emitir(IRTN(IR_CONV), ix->val, IRCONV_NUM_INT);
    emitir(IRT(loadop+IRDELTA_L2S, tref_type(ix->val)), xref, ix->val);
    if (tref_isgcv(ix->val))
      emitir(IRT(IR_TBAR, IRT_NIL), ix->tab, REF_NIL);
    else if (keybarrier)
      emitir(IRT(IR_TBAR, IRT_NIL), ix->tab, ix->key);
    /*
    ** Invalidate the negative metamethod cache only when the recorded table
    ** has a metatable. If mt is NULL, the trace already guards tab.meta==NULL;
    ** installing a metatable exits this trace and the runtime publication path
    ** clears nomm before the metatable can be observed.
    */
    if (mt && !nommstr(J, ix->key)) {
      TRef fref = emitir(IRT(IR_FREF, IRT_PGC), ix->tab, IRFL_TAB_NOMM);
      emitir(IRT(IR_FSTORE, IRT_U8), fref, lj_ir_kint(J, 0));
    }
    J->needsnap = 1;
    return 0;
  }
}

/* Determine result type of table traversal. */
static IRType rec_next_types(GCtab *t, uint32_t idx)
{
  TValue out[2];
  /*
  ** Predict from the same copied cursor-helper snapshot used by the VM slow
  ** path. Raw array/hash scans can observe KEYLOCK/FORWARD or retiring table
  ** generations that generated code must never bake into key/value guards.
  */
  int32_t next = lj_tab_vmnext_forward(t, idx, out);
  if (next > 0)
    return itype2irt(&out[1]) + (itype2irt(&out[0]) << 8);
  return IRT_NIL + (IRT_NIL << 8);
}

/* Record a table traversal step aka next(). */
int lj_record_next(jit_State *J, RecordIndex *ix)
{
  IRType t, tkey, tval;
  TRef trvk;
  if (lj_record_mt_shared_tab(J, ix->tab)) {
    /*
    ** Shared active-MT traversal must not be traced until generated code can
    ** guard the table generation/version it is walking. BC_ITERN carries the
    ** hidden LJ_KEYINDEX cursor across iterations, and direct next() still
    ** lets side exits carry traversal results through arbitrary Lua code.
    */
    lj_trace_err_info(J, LJ_TRERR_NYIBC);
  }
  t = rec_next_types(tabV(&ix->tabv), ix->keyv.u32.lo);
  tkey = (t & 0xff); tval = (t >> 8);
  trvk = lj_ir_call(J, IRCALL_lj_vm_next, ix->tab, ix->key);
  if (ix->mobj || tkey == IRT_NIL) {
    TRef idx = emitir(IRTI(IR_HIOP), trvk, trvk);
    /* Always check for invalid key from next() for nil result. */
    if (!ix->mobj) emitir(IRTGI(IR_NE), idx, lj_ir_kint(J, -1));
    ix->mobj = idx;
  }
  ix->key = lj_record_vload(J, trvk, 1, tkey);
  if (tkey == IRT_NIL || ix->idxchain) {  /* Omit value type check. */
    ix->val = TREF_NIL;
    return 1;
  } else {  /* Need value. */
    ix->val = lj_record_vload(J, trvk, 0, tval);
    return 2;
  }
}

static void rec_tsetm(jit_State *J, BCReg ra, BCReg rn, int32_t i)
{
  RecordIndex ix;
  cTValue *basev = J->L->base;
  GCtab *t = tabV(&basev[ra-1]);
  settabV(J->L, &ix.tabv, t);
  ix.tab = getslot(J, ra-1);
  ix.idxchain = 0;
#ifdef LUAJIT_ENABLE_TABLE_BUMP
  if ((J->record_flags & JIT_F_OPT_SINK)) {
    TValue *array;
    MSize asize = lj_tab_array_snapshot_acq(t, &array);
    if (asize < (MSize)(i+rn-ra))
      lj_tab_reasize(J->L, t, i+rn-ra);
    setnilV(&ix.keyv);
    rec_idx_bump(J, &ix);
  }
#endif
  for (; ra < rn; i++, ra++) {
    setintV(&ix.keyv, i);
    ix.key = lj_ir_kint(J, i);
    copyTV(J->L, &ix.valv, &basev[ra]);
    ix.val = getslot(J, ra);
    lj_record_idx(J, &ix);
  }
}

/* -- Upvalue access ------------------------------------------------------ */

#if LJ_HASFFI
static int rec_cdata_constify(jit_State *J, GCcdata *cd)
{
  CTState *cts = ctype_ctsG(J2G(J));
  CTInfo info;
  CTSize size;
  int ok = lj_ctype_info_predefined(cts, cd->ctypeid, &info, &size, NULL,
				    NULL);
  if (ok <= 0)
    ok = lj_ctype_info_snapshot(cts, cd->ctypeid, &info, &size, NULL, NULL);
  if (ok < 0)
    return 0;
  return ok && (!ctype_hassize(info) || size <= 16);
}
#endif

/* Check whether upvalue is immutable and ok to constify. */
static int rec_upvalue_constify(jit_State *J, GCupval *uvp)
{
  if (lj_uv_immutable(uvp)) {
    cTValue *o = uvval(uvp);
    /* Don't constify objects that may retain large amounts of memory. */
#if LJ_HASFFI
    if (tviscdata(o)) {
      GCcdata *cd = cdataV(o);
      if (!cdataisv(cd) &&
	  !(lj_obj_gcflags(obj2gco(cd)) & LJ_GC_CDATA_FIN))
	return rec_cdata_constify(J, cd);
      return 0;
    }
#else
    UNUSED(J);
#endif
    if (!(tvistab(o) || tvisudata(o) || tvisthread(o)))
      return 1;
  }
  return 0;
}

#if LJ_HAS_X64_MT_JIT_HELPERS || \
    (LJ_TARGET_ARM64 && defined(LUAJIT_MT_ARM64_JIT_EXPERIMENTAL))
/* Sample a shared cell through an enumerated closure root. Do not keep a raw
** uvptr or payload across recorder allocation, or borrow the VM's comparison
** scratch words. A refused attempt abandons recording without waiting. */
static IRType rec_upvalue_rooted_sample(jit_State *J, uint32_t uv)
{
  TGState *tg = L2TG(J->L);
  TValue fnv, value;
  TValue *root;
  uint32_t index;
  int ok;
#ifdef LUA_USE_ASSERT
  uint32_t top = lj_tg_root_anchor_top_acq(tg);
  uint64_t scratch1 = tg->tmptv.u64, scratch2 = tg->tmptv2.u64;
  uint64_t scratch3 = tg->tmptv3.u64;
#endif
  if (!lj_tg_root_anchor_reserve_nothrow(J->L, tg))
    lj_trace_err_info(J, LJ_TRERR_NYIBC);
  setfuncV(J->L, &fnv, J->fn);
  root = lj_tg_root_anchor_push(J->L, tg, &fnv, &index);
  lj_gc_pubroot(J->L, root);
  ok = lj_func_getuv_rooted_try(J->L, root, uv, root);
  lj_tv_load_acq(&value, root);
  lj_tg_root_anchor_pop(tg, index);
  lj_assertJ(lj_tg_root_anchor_top_acq(tg) == top &&
             tg->tmptv.u64 == scratch1 && tg->tmptv2.u64 == scratch2 &&
             tg->tmptv3.u64 == scratch3,
             "rooted upvalue sample changed recorder roots/scratch");
  if (!ok)
    lj_trace_err_info(J, LJ_TRERR_NYIBC);
  return itype2irt(&value);
}

static TRef rec_upvalue_rooted(jit_State *J, uint32_t uv, TRef val)
{
  TRef fn, root, index, status;
  BCIns curins = bc_load_acq(J->pc);
  IRType type;
#if LJ_TARGET_ARM64
  if (J->parent || J->framedepth > 2 || J->retdepth ||
      (J->framedepth == 0 && J->baseslot != 1+LJ_FR2) ||
      (J->framedepth != 0 && (val || bc_op(curins) != BC_UGET)))
    lj_trace_err_info(J, LJ_TRERR_NYIBC);
#else
  if (J->retdepth || (val && J->parent) ||
      (!J->parent && (J->framedepth || J->baseslot != 1+LJ_FR2)))
    lj_trace_err_info(J, LJ_TRERR_NYIBC);
#endif
  /* Snapshot replay supplies the closure for a represented Lua frame. At
  ** the base frame, getcurrf can also load its readonly physical stack slot.
  ** A readonly base load cannot recover an unrepresented inlined frame. */
  fn = J->base[-1-LJ_FR2];
  if (fn ? !tref_isfunc(fn) : J->baseslot != 1+LJ_FR2)
    lj_trace_err_info(J, LJ_TRERR_NYIBC);
  fn = getcurrf(J);
  type = rec_upvalue_rooted_sample(J, uv);
  if (val && bc_op(curins) == BC_USETN) {
    TValue literal;
    /* Preserve the proto's exact numeric TValue. Operand decoding may have
    ** canonicalized an integral double to IR_KINT. */
    lj_tv_load_acq(&literal, proto_knumtv(J->pt, bc_d(curins)));
    val = tvisint(&literal) ? lj_ir_kint(J, intV(&literal)) :
                             lj_ir_knum_u64(J, tv_rawload(&literal));
  }
  /* Refusal must resume this exact UGET/USET with its current source slots.
  ** Input SLOADs precede this snapshot; their ordinary type guards still use
  ** the earlier interpreter state. */
  J->mergesnap = 0;
  lj_snap_add(J);
  root = rec_tmpref_mode(J, fn,
                        val ? IRTMPREF_IN1 : IRTMPREF_IN1|IRTMPREF_OUT1);
  index = lj_ir_kint(J, (int32_t)uv);
  if (val) {
    TRef value = rec_tmpref_mode(J, val, IRTMPREF_IN2);
    status = lj_ir_call(J, IRCALL_lj_func_storeuv_rooted_try, root, index, value);
  } else {
    status = lj_ir_call(J, IRCALL_lj_func_getuv_rooted_try, root, index, root);
  }
  emitir(IRTGI(IR_NE), status, lj_ir_kint(J, 0));
  J->mergesnap = 0;
  if (val) {
    const BCIns *pc = J->pc;
    J->pc = pc+1;
    lj_snap_add(J);
    J->pc = pc;
    /* A successful write is already committed. Preserve this exact next-PC
    ** state even if the following bytecode emits no IR, and do not link a
    ** side trace until that boundary has its own certificate. */
    J->cur.snap[J->cur.nsnap-1].count = SNAPCOUNT_DONE;
    J->needsnap = 0;
    return 0;
  }
  lj_snap_add(J);
  J->mergesnap = 1;
  return lj_record_vload(J, root, 0, type);
}
#endif

#if LJ_TARGET_ARM64 && defined(LUAJIT_MT_ARM64_JIT_EXPERIMENTAL)
/* Normalize closed root-context UGETs through the enumerated rooted path even
** before a peer TG exists. This does not admit raw UREFC on ARM64: the helper
** re-reads the current cell, while type/source admission remains responsible
** for deciding which uses of that value can be compiled. */
static int rec_upvalue_rooted_nopeer(jit_State *J, uint32_t uv,
				     GCupval *uvp, TRef val)
{
  return !val && !J->parent && J->framedepth == 0 && J->retdepth == 0 &&
         bc_op(*J->pc) == BC_UGET && uv < J->pt->sizeuv && uvp &&
         uvp->closed;
}
#endif

/* Record upvalue load/store. */
static TRef rec_upvalue(jit_State *J, uint32_t uv, TRef val)
{
  GCupval *uvp;
  TRef fn;
  IRRef uref;
  RecFnew1NumUV fnew1num;
  int needbarrier = 0;
#if LJ_HAS_X64_MT_JIT_HELPERS || \
    (LJ_TARGET_ARM64 && defined(LUAJIT_MT_ARM64_JIT_EXPERIMENTAL))
  if (lj_record_mt_runtime_shared(J2G(J), J->L))
    return rec_upvalue_rooted(J, uv, val);
#endif
  uvp = func_uv_acq(&J->fn->l, uv);
#if LJ_TARGET_ARM64 && defined(LUAJIT_MT_ARM64_JIT_EXPERIMENTAL)
  if (rec_upvalue_rooted_nopeer(J, uv, uvp, val))
    return rec_upvalue_rooted(J, uv, val);
#endif
  fn = getcurrf(J);
  if (val == 0 && proto_celluv(J->pt) &&
      (proto_uv(J->pt)[uv] & PROTO_UV_LOCAL) && tvisfunc(uvval(uvp)))
    goto noconstify;
  if (val == 0 && lj_uv_immutable(uvp) && tvisfunc(uvval(uvp)) &&
      funcV(uvval(uvp)) == J->fn)
    return fn;
  if (rec_upvalue_constify(J, uvp)) {  /* Try to constify immutable upvalue. */
    TRef tr, kfunc;
    lj_assertJ(val == 0, "bad usage");
    if (!tref_isk(fn)) {  /* Late specialization of current function. */
      if (proto_flags_acq(J->pt) >= PROTO_CLC_POLY)
	goto noconstify;
      kfunc = lj_ir_kfunc(J, J->fn);
      emitir(IRTG(IR_EQ, IRT_FUNC), fn, kfunc);
      J->base[-2] = kfunc;
      fn = kfunc;
    }
    tr = lj_record_constify(J, uvval(uvp));
    if (tr)
      return tr;
  }
noconstify:
  /* Note: this effectively limits LJ_MAX_UPVAL to 127. */
  if (rec_fnew1num_current_uv(J, uv, uvp, &fnew1num)) {
    /* The helper has already created the real GCfunc/GCupval pair and promoted
    ** the parent stack slot to that cell. Before any child call boundary and
    ** before any earlier USTORE in the child, the first load can use the
    ** helper's numeric argument directly. Other immediate child accesses still
    ** use the ordinary heap cell, but the helper guarantees a closed upvalue for
    ** this prototype, so the dynamic closedness guard is redundant. Stores still
    ** write the heap cell, preserving side exits, escaped closures and debug
    ** visibility.
    */
    if (val == 0 && !rec_fnew1num_ustore_after(J, fnew1num.callref))
      return fnew1num.value;
    uv = fnew1num.uv;
    uref = tref_ref(emitir(IRT(IR_UREFC, IRT_PGC), fn, uv));
    needbarrier = 1;
    goto have_uref;
  }
  uv = (uv << 8) | (hashrot(uvp->dhash, uvp->dhash + HASH_BIAS) & 0xff);
  if (!uvp->closed) {
    /* In current stack? */
    if (uvval(uvp) >= tvref(J->L->stack) &&
	uvval(uvp) < tvref(J->L->maxstack)) {
      int32_t slot = (int32_t)(uvval(uvp) - (J->L->base - J->baseslot));
      if (slot >= 0) {  /* Aliases an SSA slot? */
	uref = tref_ref(emitir(IRT(IR_UREFO, IRT_PGC), fn, uv));
	emitir(IRTG(IR_EQ, IRT_PGC),
	       REF_BASE,
	       emitir(IRT(IR_ADD, IRT_PGC), uref,
		      lj_ir_kintpgc(J, (slot - 1 - LJ_FR2) * -8)));
	slot -= (int32_t)J->baseslot;  /* Note: slot number may be negative! */
	if (val == 0) {
	  return getslot(J, slot);
	} else {
	  J->base[slot] = val;
	  if (slot >= (int32_t)J->maxslot) J->maxslot = (BCReg)(slot+1);
	  return 0;
	}
      }
    }
    /* IR_UREFO+IRT_IGC is not checked for open-ness at runtime.
    ** Always marked as a guard, since it might get promoted to IRT_PGC later.
    */
    uref = emitir(IRTG(IR_UREFO, tref_isgcv(val) ? IRT_PGC : IRT_IGC), fn, uv);
    uref = tref_ref(uref);
    emitir(IRTG(IR_UGT, IRT_PGC),
	   emitir(IRT(IR_SUB, IRT_PGC), uref, REF_BASE),
	   lj_ir_kintpgc(J, (J->baseslot + J->maxslot) * 8));
  } else {
    /* If fn is constant, then so is the GCupval*, and the upvalue cannot
    ** transition back to open, so no guard is required in this case.
    */
    IRType t = (tref_isk(fn) ? 0 : IRT_GUARD) | IRT_PGC;
    uref = tref_ref(emitir(IRT(IR_UREFC, t), fn, uv));
    needbarrier = 1;
  }
have_uref:
  if (val == 0) {  /* Upvalue load */
    IRType t = itype2irt(uvval(uvp));
    TRef res = emitir(IRTG(IR_ULOAD, t), uref, 0);
    if (irtype_ispri(t)) res = TREF_PRI(t);  /* Canonicalize primitive refs. */
    return res;
  } else {  /* Upvalue store. */
    /* Convert int to number before storing. */
    if (!LJ_DUALNUM && tref_isinteger(val))
      val = emitir(IRTN(IR_CONV), val, IRCONV_NUM_INT);
    emitir(IRT(IR_USTORE, tref_type(val)), uref, val);
    if (needbarrier && tref_isgcv(val))
      emitir(IRT(IR_OBAR, IRT_NIL), uref, val);
    J->needsnap = 1;
    return 0;
  }
}

/* Find the latest traced CNEW helper for this cell slot in the current BASE. */
static TRef rec_celluv_cnewref(jit_State *J, BCReg slotno)
{
  IRRef ref, chain, best = 0;
  int32_t ofs = ((int32_t)J->baseslot - 1 - LJ_FR2) * 8;
  IRRef kofs = ofs ? tref_ref(lj_ir_kintpgc(J, ofs)) : 0;
  for (chain = 0; chain < 2; chain++) {
    IRIns *ir;
    ref = J->chain[chain == 0 ? IR_CALLA : IR_CALLS];
    for (; ref > J->chain[IR_RETF]; ref = ir->prev) {
      IRIns *arg;
      ir = IR(ref);
      if (ir->op2 != IRCALL_lj_func_newuvcell_forjit || ir->op1 < REF_FIRST)
	continue;
      arg = IR(ir->op1);
      /* Compare the frame expression structurally: equivalent ADDs need not
      ** have one reference when CSE is disabled. */
      if (arg->o == IR_CARG && irref_isk(arg->op2)) {
	IRIns *slot = IR(arg->op2);
	if (ofs) {
	  IRIns *base;
	  if (arg->op1 < REF_FIRST)
	    continue;
	  base = IR(arg->op1);
	  if (base->o != IR_ADD || base->op1 != REF_BASE || base->op2 != kofs)
	    continue;
	} else if (arg->op1 != REF_BASE) {
	  continue;
	}
	if (slot->o == IR_KINT && slot->i == (int32_t)slotno)
	  best = ref > best ? ref : best;
      }
    }
  }
  return best ? TREF(best, IRT_PGC) : 0;
}

#ifdef LJ_TRACE_TEST_HELPERS
TRef lj_record_test_celluv_cnewref(jit_State *J, BCReg slotno)
{
  return rec_celluv_cnewref(J, slotno);
}
#endif

static int rec_celluv_iscellref(TRef tr)
{
  return tref_istype(tr, IRT_P32) || tref_istype(tr, IRT_PGC);
}

/* Emit TMPREF for a value helper argument. */
static TRef rec_tmpref_mode(jit_State *J, TRef tr, int mode)
{
  if (!LJ_DUALNUM && tref_isinteger(tr))
    tr = emitir(IRTN(IR_CONV), tr, IRCONV_NUM_INT);
  return emitir(IRT(IR_TMPREF, IRT_PGC), tr, mode);
}

static TRef rec_tmpref(jit_State *J, TRef tr)
{
  return rec_tmpref_mode(J, tr, IRTMPREF_IN1);
}

/*
** Preserve stock ALEN lowering until the universe has actually entered MT.
** Thereafter a table vector may be replaced while a trace is running, so keep
** the table in a generated-frame TValue root and make one bounded snapshot
** attempt. A retry guard exits before consuming a length and lets the
** interpreter retry the bytecode; the try helper itself never waits.
*/
TRef lj_record_tab_len(jit_State *J, TRef tab)
{
  if (lj_record_mt_shared_tab(J, tab)) {
    TRef tabroot = rec_tmpref_mode(J, tab, IRTMPREF_IN1);
#if LJ_HAS_X64_MT_JIT_HELPERS
    TRef len = lj_ir_call(J, IRCALL_lj_tab_len_forjit_try, tabroot);
#else
    TRef len = lj_ir_call(J, IRCALL_lj_tab_len_rooted_try, tabroot);
#endif
    emitir(IRTGI(IR_NE), len, lj_ir_kint(J, LJ_TAB_LEN_RETRY));
    return len;
  }
  return emitir(IRTI(IR_ALEN), tab, TREF_NIL);
}

/* No later lexical capture is reachable through these scan boundaries. */
static int rec_celluv_scan_stop(BCOp op)
{
  return op == BC_FORL || op == BC_ITERL || op == BC_LOOP || op == BC_UCLO ||
         bc_isret_or_tail(op);
}

/* Look ahead in the current loop body for FNEW promotion of a captured slot. */
static int rec_celluv_will_promote(jit_State *J, BCReg slotno)
{
  const BCIns *pc = J->pc;
  const BCIns *end = proto_bc(J->pt) + J->pt->sizebc;
  BCReg cnewslot = ~(BCReg)0;
  for (; pc < end; pc++) {
    BCIns ins = bc_load_acq(pc);
    BCOp op = bc_op(ins);
    if (op == BC_CNEW) {
      cnewslot = bc_a(ins);
    } else if (op == BC_FNEW) {
      GCproto *pt = gco2pt(proto_kgc(J->pt, ~(ptrdiff_t)bc_d(ins)));
      MSize i, n = pt->sizeuv;
      if (!proto_celluv(pt))
	continue;
      for (i = 0; i < n; i++) {
	uint32_t v = proto_uv(pt)[i];
	if ((v & PROTO_UV_LOCAL) &&
	    (BCReg)(v & 0xff) == slotno && slotno != cnewslot)
	  return 1;
      }
    } else if (rec_celluv_scan_stop(op)) {
      break;
    }
  }
  return 0;
}

static TRef rec_celluv_promote_slot(jit_State *J, BCReg slotno)
{
  TRef slotref, tmp;
  if (slotno >= curr_proto(J->L)->framesize)
    lj_trace_err_info(J, LJ_TRERR_NYIBC);
  if (slotno >= J->maxslot)
    J->maxslot = (BCReg)(slotno + 1);
  /* Make the input an explicit SSA dependency. A loop-unrolled promotion
  ** must consume its current carried value, not an old physical stack cell. */
  slotref = getslot(J, slotno);
  if (!rec_celluv_iscellref(slotref)) {
    tmp = rec_tmpref(J, slotref);
    slotref = lj_ir_call(J, IRCALL_lj_func_promoteuv_forjit, rec_celluv_base(J),
			 lj_ir_kint(J, (int32_t)slotno), tmp);
    J->base[slotno] = slotref;
  }
  return slotref;
}

/* A destination write before FNEW overwrites a pending raw/local cell slot.
** Promoting before that write only creates a discarded cell; FNEW will sync and
** promote the current traced value when it reaches the capture.
*/
static int rec_celluv_slot_defined_before(jit_State *J, const BCIns *limit,
					  BCReg slotno)
{
  const BCIns *pc = J->pc;
  for (; pc < limit; pc++) {
    BCIns ins = bc_load_acq(pc);
    BCOp op = bc_op(ins);
    if (op == BC_KNIL) {
      if (bc_a(ins) <= slotno && slotno <= bc_d(ins))
	return 1;
    } else if (bcmode_a(op) == BCMdst && bc_a(ins) == slotno) {
      return 1;
    } else if ((op == BC_CALL || op == BC_CALLM ||
                op == BC_ITERC || op == BC_ITERN) && slotno >= bc_a(ins)) {
      /* Callees may clobber all temporary slots above their result base. */
      return 1;
    } else if (op == BC_VARG && slotno >= bc_a(ins) &&
               (!bc_b(ins) || slotno < bc_a(ins)+bc_b(ins)-1)) {
      return 1;
    } else if ((op == BC_FORI || op == BC_FORL) &&
               slotno >= bc_a(ins) && slotno < bc_a(ins)+4) {
      return 1;
    } else if ((op == BC_ITERL || op == BC_ISNEXT) &&
               slotno+1 == bc_a(ins)) {
      return 1;
    }
  }
  return 0;
}

#ifdef LJ_TRACE_TEST_HELPERS
int lj_record_test_celluv_will_promote(jit_State *J, BCReg slotno)
{
  return rec_celluv_will_promote(J, slotno);
}

int lj_record_test_celluv_defined_before(jit_State *J, const BCIns *limit,
                                        BCReg slotno)
{
  return rec_celluv_slot_defined_before(J, limit, slotno);
}
#endif

static void rec_celluv_promote_pending(jit_State *J)
{
  const BCIns *pc = J->pc;
  const BCIns *end = proto_bc(J->pt) + J->pt->sizebc;
  BCReg cnewslot = ~(BCReg)0;
  for (; pc < end; pc++) {
    BCIns ins = bc_load_acq(pc);
    BCOp op = bc_op(ins);
    if (op == BC_CNEW) {
      cnewslot = bc_a(ins);
    } else if (op == BC_FNEW) {
      GCproto *pt = gco2pt(proto_kgc(J->pt, ~(ptrdiff_t)bc_d(ins)));
      MSize i, n = pt->sizeuv;
      if (!proto_celluv(pt))
	continue;
      for (i = 0; i < n; i++) {
	uint32_t v = proto_uv(pt)[i];
	BCReg slot = (BCReg)(v & 0xff);
	if ((v & PROTO_UV_LOCAL) &&
	    slot != cnewslot && !rec_celluv_slot_defined_before(J, pc, slot))
	  rec_celluv_promote_slot(J, slot);
      }
    } else if (rec_celluv_scan_stop(op)) {
      break;
    }
  }
}

/* Prepare raw local-cell sources needed from the trace-entry frame.
**
** A non-negative root_nargs selects the pre-IFUNCF hot-call pass.  At that
** boundary the VM has not cleared missing fixed parameters yet, so only
** demand-loaded missing CGET sources may be inspected, and they must be
** reconciled with guarded NIL SLOADs.  A negative root_nargs selects the
** ordinary materialization pass after root setup (or snapshot replay).
*/
static int rec_celluv_prepare_cget_sources(jit_State *J,
					   ptrdiff_t root_nargs)
{
  const BCIns *pc, *end;
  BCReg framesize;
  uint8_t defined[LJ_MAX_JSLOTS];
  int materialized = 0;
  if (J->pt == NULL)
    return 0;
  if (root_nargs >= (ptrdiff_t)J->pt->numparams)
    return 0;  /* Fully supplied FUNCF roots need no pre-prologue scan. */
  pc = J->pc;
  end = proto_bc(J->pt) + J->pt->sizebc;
  framesize = J->pt->framesize;
  memset(defined, 0, sizeof(defined));
  while (pc < end) {
    BCIns ins = bc_load_acq(pc++);
    BCOp op = bc_op(ins);
    if (op == BC_CGET) {
      BCReg slot = bc_d(ins);
      if (slot < framesize && !defined[slot]) {
	/* A side trace inherits maxslot from the parent exit snapshot. The
	** parent path may have shrunk below a raw local-cell source used only by
	** this branch. Keep every source discovered by this entry pass inside
	** the side trace's snapshot extent, including sources already replayed
	** from the parent. Otherwise a later guard exit can resume the
	** interpreter without the canonical CGET source slot.
	*/
	if (slot >= J->maxslot)
	  J->maxslot = (BCReg)(slot + 1);
	if (J->base[slot] == 0) {
	  if (root_nargs >= 0) {
	    if ((ptrdiff_t)slot >= root_nargs && slot < J->pt->numparams) {
	      (void)sloadt(J, (int32_t)slot, IRT_GUARD|IRT_NIL,
			   IRSLOAD_TYPECHECK);
	      J->base[slot] = TREF_NIL;
	      materialized = 1;
	    }
	  } else {
	    (void)getslot(J, slot);
	    materialized = 1;
	  }
	}
      }
    }
    /*
    ** Only preserve CGET sources that are live at the current trace entry.
    ** A source recreated by an earlier straight-line definition, e.g. CNEW
    ** before CGET in a loop body, must not become a false loop-carried value.
    */
    if (op == BC_KNIL) {
      if (bc_a(ins) < framesize) {
	BCReg s, last = bc_d(ins);
	if (last >= framesize)
	  last = (BCReg)(framesize - 1);
	for (s = bc_a(ins); s <= last; s++)
	  defined[s] = 1;
      }
    } else if (op == BC_CSET) {
      BCReg slot = bc_a(ins);
      if (slot < framesize)
	defined[slot] = 1;
    } else if (bcmode_a(op) == BCMdst) {
      BCReg slot = bc_a(ins);
      if (slot < framesize)
	defined[slot] = 1;
    }
    /*
    ** Branch exits can resume before a later CGET has copied an argument into
    ** its temporary destination. Preserve raw local-cell sources for the
    ** straight-line region up to the next call/loop boundary.
    */
    if ((op >= BC_CALLM && op <= BC_CALLT) || bc_isret(op) || op == BC_UCLO ||
	op == BC_FORI || op == BC_JFORI || op == BC_FORL || op == BC_LOOP ||
	op == BC_ITERC || op == BC_ITERN || op == BC_ITERL ||
	(op == BC_JMP && bc_j(ins) < 0) ||
	op == BC_JFORL || op == BC_JITERL || op == BC_JLOOP)
      break;
  }
  return materialized;
}

#if LJ_HAS_X64_MT_JIT_HELPERS || \
    (LJ_TARGET_ARM64 && defined(LUAJIT_MT_ARM64_JIT_EXPERIMENTAL))
/* The stack contains the cell identity throughout this root trace. Sample its
** payload through a leased operation and a private enumerated root, without
** carrying the internal cell pointer in native registers or scratch roots. */
static IRType rec_celluv_rooted_sample(jit_State *J, BCReg slotno)
{
  TGState *tg = L2TG(J->L);
  TValue nil, value;
  TValue *root;
  uint32_t index;
  int ok;
#ifdef LUA_USE_ASSERT
  uint32_t top = lj_tg_root_anchor_top_acq(tg);
  uint64_t scratch1 = tg->tmptv.u64, scratch2 = tg->tmptv2.u64;
  uint64_t scratch3 = tg->tmptv3.u64;
#endif
  if (!lj_tg_root_anchor_reserve_nothrow(J->L, tg))
    lj_trace_err_info(J, LJ_TRERR_NYIBC);
  setnilV(&nil);
  root = lj_tg_root_anchor_push(J->L, tg, &nil, &index);
  ok = lj_func_getcell_rooted_try(J->L, J->L->base, slotno, root);
  lj_tv_load_acq(&value, root);
  lj_tg_root_anchor_pop(tg, index);
  lj_assertJ(lj_tg_root_anchor_top_acq(tg) == top &&
             tg->tmptv.u64 == scratch1 && tg->tmptv2.u64 == scratch2 &&
             tg->tmptv3.u64 == scratch3,
             "rooted local-cell sample changed recorder roots/scratch");
  if (!ok)
    lj_trace_err_info(J, LJ_TRERR_NYIBC);
  return itype2irt(&value);
}

/* Recognize cells published in BASE[slot] by a promotion or constructor.
** The generated read can recover that cell through the same stack root. */
static int rec_celluv_rooted_source(jit_State *J, TRef tr, BCReg slot)
{
  IRIns *ir = IR(tref_ref(tr));
  IRRef args[3];
  int nargs;
  if (ir->o == IR_SLOAD)
    return ir->op1 == J->baseslot+slot && ir->op2 == IRSLOAD_TYPECHECK &&
           ir->t.irt == (IRT_P32|IRT_GUARD);
  if (ir->o == IR_CALLS && (ir->op2 == IRCALL_lj_func_promoteuv_forjit ||
			    ir->op2 == IRCALL_lj_func_fnewcell_forjit))
    nargs = 3;
  else if (ir->o == IR_CALLA && ir->op2 == IRCALL_lj_func_newuvcell_forjit)
    nargs = 2;
  else
    return 0;
  return rec_call_argrefs(J, ir->op1, args, nargs) == nargs &&
         args[0] == REF_BASE && irref_isk(args[1]) &&
         IR(args[1])->o == IR_KINT && IR(args[1])->i == (int32_t)slot;
}

static TRef rec_celluv_rooted(jit_State *J, cTValue *slot, TRef slotref,
                              TRef val, BCReg slotno)
{
  TRef root, index, status;
  IRType type;
  if (J->parent || J->framedepth || J->retdepth ||
      J->baseslot != 1+LJ_FR2 || slotno >= J->pt->framesize ||
      itype(slot) != LJ_TUPVAL || tref_ref(slotref) < REF_FIRST ||
      !rec_celluv_rooted_source(J, slotref, slotno))
    lj_trace_err_info(J, LJ_TRERR_NYIBC);
  type = rec_celluv_rooted_sample(J, slotno);
  if (val && !LJ_DUALNUM && tref_isinteger(val))
    val = emitir(IRTN(IR_CONV), val, IRCONV_NUM_INT);
  J->mergesnap = 0;
  lj_snap_add(J);
  root = rec_tmpref_mode(J, val ? val : REF_NIL,
                        val ? IRTMPREF_IN1 : IRTMPREF_IN1|IRTMPREF_OUT1);
  index = lj_ir_kint(J, (int32_t)slotno);
  status = lj_ir_call(J, val ? IRCALL_lj_func_storecell_rooted_try :
                             IRCALL_lj_func_getcell_rooted_try,
                     REF_BASE, index, root);
  emitir(IRTGI(IR_NE), status, lj_ir_kint(J, 0));
  J->mergesnap = 0;
  if (val) {
    const BCIns *pc = J->pc;
    J->pc = pc+1;
    lj_snap_add(J);
    J->pc = pc;
    J->cur.snap[J->cur.nsnap-1].count = SNAPCOUNT_DONE;
    J->needsnap = 0;
    return 0;
  }
  lj_snap_add(J);
  J->mergesnap = 1;
  return lj_record_vload(J, root, 0, type);
}
#endif

/* Record local cell load/store. */
static TRef rec_celluv(jit_State *J, cTValue *slot, TRef slotref, TRef val,
		       BCReg slotno)
{
  GCupval *uvp = NULL;
  IRRef uref;
  uint32_t uh = 0;
#if LJ_HAS_X64_MT_JIT_HELPERS || \
    (LJ_TARGET_ARM64 && defined(LUAJIT_MT_ARM64_JIT_EXPERIMENTAL))
  if (lj_record_mt_runtime_shared(J2G(J), J->L) &&
      (itype(slot) == LJ_TUPVAL || rec_celluv_iscellref(slotref)))
    return rec_celluv_rooted(J, slot, slotref, val, slotno);
#endif
  if (itype(slot) != LJ_TUPVAL && !rec_celluv_iscellref(slotref)) {
    if (rec_celluv_will_promote(J, slotno)) {
      slotref = rec_celluv_promote_slot(J, slotno);
    } else {
      if (val == 0) {
	TRef forref = rec_for_ext_cget(J, slotno, slotref);
	return forref ? forref : slotref;
      }
      J->base[slotno] = val;
      if (slotno >= J->maxslot) J->maxslot = (BCReg)(slotno+1);
      return 0;
    }
  }
  if (itype(slot) == LJ_TUPVAL) {
    uvp = gco2uv(gcV(slot));
    lj_assertJ(uvp->closed && uvval(uvp) == &uvp->tv,
	       "bad local cell upvalue");
    uh = hashrot(uvp->dhash, uvp->dhash + HASH_BIAS) & 0xff;
  }
  {
    TRef cnewref = rec_celluv_cnewref(J, slotno);
    if (cnewref)
      slotref = cnewref;
  }
  uref = tref_ref(emitir(IRT(IR_UREFC, IRT_PGC), slotref, uh));
  if (val == 0) {
    IRType t = uvp ? itype2irt(uvval(uvp)) : itype2irt(slot);
    TRef res = emitir(IRTG(IR_ULOAD, t), uref, 0);
    if (irtype_ispri(t)) res = TREF_PRI(t);
    return res;
  } else {
    if (!LJ_DUALNUM && tref_isinteger(val))
      val = emitir(IRTN(IR_CONV), val, IRCONV_NUM_INT);
    emitir(IRT(IR_USTORE, tref_type(val)), uref, val);
    if (tref_isgcv(val))
      emitir(IRT(IR_OBAR, IRT_NIL), uref, val);
    J->needsnap = 1;
    return 0;
  }
}

/* Check whether traced FNEW can safely use the explicit-base helper and sync
** raw captured locals so runtime promotion snapshots current trace values.
*/
static int rec_fnew_celluv(jit_State *J, GCproto *pt)
{
  MSize i, n = pt->sizeuv;
  for (i = 0; i < n; i++) {
    uint32_t v = proto_uv(pt)[i];
    if ((v & PROTO_UV_LOCAL)) {
      BCReg slot = (BCReg)(v & 0xff);
      cTValue *tv = &J->L->base[slot];
      TRef tr;
      if (!proto_celluv(pt) || slot >= J->maxslot)
	return 0;
      tr = getslot(J, slot);
      if (rec_celluv_iscellref(tr)) {
	/* Already a cell from CNEW or an earlier promotion in this trace. */
      } else if (itype(tv) == LJ_TUPVAL) {
	return 0;
      } else {
	TRef tmp = rec_tmpref(J, tr);
	lj_ir_call(J, IRCALL_lj_func_syncslot_forjit, rec_celluv_base(J),
		   lj_ir_kint(J, (int32_t)slot), tmp);
      }
    }
  }
  /* An inherited cell is taken from the parent closure by the allocator.
  ** This needs no stack-slot synchronization, also for stock bytecode. */
  return 1;
}

static TRef rec_fnew_gc1num(jit_State *J, GCproto *pt)
{
  uint32_t v;
  BCReg slot;
  TRef tr;
  if (pt->sizeuv != 1 || !proto_celluv(pt))
    return 0;
  v = proto_uv(pt)[0];
  if (!(v & PROTO_UV_LOCAL))
    return 0;
  slot = (BCReg)(v & 0xff);
  if (slot >= J->maxslot)
    return 0;
  if (itype(&J->L->base[slot]) == LJ_TUPVAL)
    return 0;
  tr = getslot(J, slot);
  if (rec_celluv_iscellref(tr))
    return 0;
  if (tref_isinteger(tr))
    tr = emitir(IRTN(IR_CONV), tr, IRCONV_NUM_INT);
  if (!tref_isnum(tr))
    return 0;
  J->needsnap = 1;
  return lj_ir_call(J, IRCALL_lj_func_newL_gc1num_forjit, rec_celluv_base(J),
		    lj_ir_kgc(J, obj2gco(pt), IRT_PROTO), getcurrf(J),
		    lj_ir_kint(J, (int32_t)slot), tr);
}

/* A mid-trace SLOAD would be mistaken for a loop-carried entry value by
** loop unrolling. In shared code recover the local from its own frame slot,
** independently of later public changes to the new closure's upvalue link. */
static void rec_fnew_promoted_slots(jit_State *J, GCproto *pt, TRef fn)
{
  MSize i, n = pt->sizeuv;
  for (i = 0; i < n; i++) {
    uint32_t v = proto_uv(pt)[i];
    if ((v & PROTO_UV_LOCAL)) {
      BCReg slot = (BCReg)(v & 0xff);
      if (slot < J->maxslot && !rec_celluv_iscellref(J->base[slot]) &&
	  itype(&J->L->base[slot]) != LJ_TUPVAL) {
	if (LJ_HAS_X64_MT_JIT_HELPERS && lj_record_mt_runtime_shared(J2G(J), J->L)) {
	  J->base[slot] = lj_ir_call(J, IRCALL_lj_func_fnewcell_forjit,
				    rec_celluv_base(J), lj_ir_kint(J, slot), fn);
	} else {
	  TRef uref = emitir(IRT(IR_UREFC, IRT_PGC), fn, i << 8);
	  J->base[slot] = emitir(IRT(IR_SUB, IRT_PGC), uref,
			       lj_ir_kintpgc(J, offsetof(GCupval, tv)));
	}
      }
    }
  }
}

/* Record helper-backed function creation.
** No-upvalue closures need no local-cell synchronization; all other traced
** FNEW paths still require the child prototype's local cell captures to be
** synchronized before the allocation helper can publish the closure.
*/
static TRef rec_fnew(jit_State *J, GCproto *pt)
{
  TRef fn;
  fn = rec_fnew_gc1num(J, pt);
  if (fn) {
    rec_fnew_promoted_slots(J, pt, fn);
    return fn;
  }
  if (pt->sizeuv != 0 && !rec_fnew_celluv(J, pt)) {
    setintV(&J->errinfo, BC_FNEW);
    lj_trace_err_info(J, LJ_TRERR_NYIBC);
  }
  J->needsnap = 1;
  fn = lj_ir_call(J, IRCALL_lj_func_newL_gc_forjit, rec_celluv_base(J),
		  lj_ir_kgc(J, obj2gco(pt), IRT_PROTO), getcurrf(J));
  rec_fnew_promoted_slots(J, pt, fn);
  return fn;
}

/* -- Record calls to Lua functions --------------------------------------- */

/* Check unroll limits for calls. */
static void check_call_unroll(jit_State *J, TraceNo lnk)
{
  cTValue *frame = J->L->base - 1;
  void *pc = mref(frame_func(frame)->l.pc, void);
  int32_t depth = J->framedepth;
  int32_t count = 0;
  if ((proto_flags_acq(J->pt) & PROTO_VARARG)) depth--;  /* Vararg frame still missing. */
  for (; depth > 0; depth--) {  /* Count frames with same prototype. */
    if (frame_iscont(frame)) depth--;
    frame = frame_prev(frame);
    if (mref(frame_func(frame)->l.pc, void) == pc)
      count++;
  }
  if (J->pc == J->startpc) {
    if (count + J->tailcalled > J->record_param[JIT_P_recunroll]) {
      J->pc++;
      if (J->framedepth + J->retdepth == 0)
	lj_record_stop(J, LJ_TRLINK_TAILREC, J->cur.traceno);  /* Tail-rec. */
      else
	lj_record_stop(J, LJ_TRLINK_UPREC, J->cur.traceno);  /* Up-recursion. */
    }
  } else {
    int32_t callunroll = J->record_param[JIT_P_callunroll];
    if (count > callunroll) {
      if (lnk) {  /* Possible tail- or up-recursion. */
	lj_trace_test_note_call_unroll_abort(lnk);
	/*
	** Keep the linked trace body in its slot, as stock LuaJIT does. Recursive
	** recording uses those occupied slots and, for stitched calls, the later
	** trace_abort() self-link to move from transient return traces to the stable
	** up-recursive graph. Immediate slot reuse records the same return trace
	** repeatedly and never reaches that graph.
	*/
	(void)lj_trace_flush_unlink(J, lnk);
	/* Set a small, pseudo-random hotcount for a quick retry of JFUNC*. */
	{
	  lua_State *owner_L = jit_owner_l_acq(J);
	  TGState *owner_tg = hotcount_ownertg(J2G(J), owner_L);
	  if (owner_tg)
	    (void)hotcount_setl(J2G(J), owner_L, J->pc+1,
		lj_prng_u64(&owner_tg->prng) & 15u);
	}
      }
      lj_trace_err(J, LJ_TRERR_CUNROLL);
    }
  }
}

/* Record Lua function setup. */
static void rec_func_setup(jit_State *J)
{
  GCproto *pt = J->pt;
  BCReg s, numparams = pt->numparams;
  if ((proto_flags_acq(pt) & PROTO_NOJIT))
    lj_trace_err(J, LJ_TRERR_CJITOFF);
  if (J->baseslot + pt->framesize >= LJ_MAX_JSLOTS)
    lj_trace_err(J, LJ_TRERR_STACKOV);
  /* Fill up missing parameters with nil. */
  for (s = J->maxslot; s < numparams; s++)
    J->base[s] = TREF_NIL;
  /* The remaining slots should never be read before they are written. */
  J->maxslot = numparams;
}

#define LJ_TRACE_FUNCF_XPOLL_DEPTH	8

static void rec_func_xpoll(jit_State *J)
{
#if (LJ_TARGET_X64 || LJ_TARGET_ARM64) && LJ_GC64
  if (J->framedepth >= LJ_TRACE_FUNCF_XPOLL_DEPTH) {
    /* Bind the guard to the exact inlined-frame continuation, not the prior
    ** caller snapshot. See the terminal XPOLL ordering in lj_record_stop(). */
    lj_snap_add(J);
    emitir_raw(IRTG(IR_XPOLL, IRT_NIL), rec_needs_xpoll(J), 0);
  }
#else
  UNUSED(J);
#endif
}

/* Record Lua vararg function setup. */
static void rec_func_vararg(jit_State *J)
{
  GCproto *pt = J->pt;
  BCReg s, fixargs, vframe = J->maxslot+1+LJ_FR2;
  lj_assertJ((proto_flags_acq(pt) & PROTO_VARARG), "FUNCV in non-vararg function");
  if (J->baseslot + vframe + pt->framesize >= LJ_MAX_JSLOTS)
    lj_trace_err(J, LJ_TRERR_STACKOV);
  J->base[vframe-1-LJ_FR2] = J->base[-1-LJ_FR2];  /* Copy function up. */
  J->base[vframe-1] = TREF_FRAME;
  /* Copy fixarg slots up and set their original slots to nil. */
  fixargs = pt->numparams < J->maxslot ? pt->numparams : J->maxslot;
  for (s = 0; s < fixargs; s++) {
    J->base[vframe+s] = J->base[s];
    J->base[s] = TREF_NIL;
  }
  J->maxslot = fixargs;
  J->framedepth++;
  J->base += vframe;
  J->baseslot += vframe;
}

/* Record entry to a Lua function. */
static void rec_func_lua(jit_State *J)
{
  rec_func_setup(J);
  rec_func_xpoll(J);
  check_call_unroll(J, 0);
}

/* Record entry to an already compiled function. */
static void rec_func_jit(jit_State *J, TraceNo lnk)
{
  GCtrace *T;
  TraceLink linktype;
  rec_func_setup(J);
  T = rec_traceref_live(J, lnk);
  linktype = trace_linktype_acq(T);
  if (linktype == LJ_TRLINK_RETURN) {  /* Trace returns to interpreter? */
    BCIns startins = trace_startins_acq(T);
    rec_func_xpoll(J);
    check_call_unroll(J, lnk);
    /* Temporarily unpatch JFUNC* to continue recording across function. */
    J->patchins = bc_load_acq(J->pc);
    J->patchpc = (BCIns *)J->pc;
    bc_publish(J->patchpc, startins);
    return;
  }
  J->instunroll = 0;  /* Cannot continue across a compiled function. */
  if (J->pc == J->startpc && J->framedepth + J->retdepth == 0)
    lj_record_stop(J, LJ_TRLINK_TAILREC, J->cur.traceno);  /* Extra tail-rec. */
  else
    lj_record_stop(J, LJ_TRLINK_ROOT, lnk);  /* Link to the function. */
}

/* -- Vararg handling ----------------------------------------------------- */

/* Detect y = select(x, ...) idiom. */
static int select_detect(jit_State *J)
{
  BCIns ins = bc_load_acq(J->pc+1);
  if (bc_op(ins) == BC_CALLM && bc_b(ins) == 2 && bc_c(ins) == 1) {
    cTValue *func = &J->L->base[bc_a(ins)];
    if (tvisfunc(func) && funcV(func)->c.ffid == FF_select) {
      TRef kfunc = lj_ir_kfunc(J, funcV(func));
      emitir(IRTG(IR_EQ, IRT_FUNC), getslot(J, bc_a(ins)), kfunc);
      return 1;
    }
  }
  return 0;
}

/* Record vararg instruction. */
static void rec_varg(jit_State *J, BCReg dst, ptrdiff_t nresults)
{
  int32_t numparams = J->pt->numparams;
  ptrdiff_t nvararg = frame_delta(J->L->base-1) - numparams - 1 - LJ_FR2;
  lj_assertJ(frame_isvarg(J->L->base-1), "VARG in non-vararg frame");
  if (LJ_FR2 && dst > J->maxslot)
    J->base[dst-1] = 0;  /* Prevent resurrection of unrelated slot. */
  if (J->framedepth > 0) {  /* Simple case: varargs defined on-trace. */
    ptrdiff_t i;
    if (nvararg < 0) nvararg = 0;
    if (nresults != 1) {
      if (nresults == -1) nresults = nvararg;
      J->maxslot = dst + (BCReg)nresults;
    } else if (dst >= J->maxslot) {
      J->maxslot = dst + 1;
    }
    if (J->baseslot + J->maxslot >= LJ_MAX_JSLOTS)
      lj_trace_err(J, LJ_TRERR_STACKOV);
    for (i = 0; i < nresults; i++)
      J->base[dst+i] = i < nvararg ? getslot(J, i - nvararg - 1 - LJ_FR2) : TREF_NIL;
  } else {  /* Unknown number of varargs passed to trace. */
    TRef fr = emitir(IRTI(IR_SLOAD), LJ_FR2, IRSLOAD_READONLY|IRSLOAD_FRAME);
    int32_t frofs = 8*(1+LJ_FR2+numparams)+FRAME_VARG;
    if (nresults >= 0) {  /* Known fixed number of results. */
      ptrdiff_t i;
      if (nvararg > 0) {
	ptrdiff_t nload = nvararg >= nresults ? nresults : nvararg;
	TRef vbase;
	if (nvararg >= nresults)
	  emitir(IRTGI(IR_GE), fr, lj_ir_kint(J, frofs+8*(int32_t)nresults));
	else
	  emitir(IRTGI(IR_EQ), fr,
		 lj_ir_kint(J, (int32_t)frame_ftsz(J->L->base-1)));
	vbase = emitir(IRT(IR_SUB, IRT_IGC), REF_BASE, fr);
	vbase = emitir(IRT(IR_ADD, IRT_PGC), vbase,
		       lj_ir_kintpgc(J, frofs-8*(1+LJ_FR2)));
	for (i = 0; i < nload; i++) {
	  IRType t = itype2irt(&J->L->base[i-1-LJ_FR2-nvararg]);
	  J->base[dst+i] = lj_record_vload(J, vbase, (MSize)i, t);
	}
      } else {
	emitir(IRTGI(IR_LE), fr, lj_ir_kint(J, frofs));
	nvararg = 0;
      }
      for (i = nvararg; i < nresults; i++)
	J->base[dst+i] = TREF_NIL;
      if (nresults != 1 || dst >= J->maxslot) {
	J->maxslot = dst + (BCReg)nresults;
      }
    } else if (select_detect(J)) {  /* y = select(x, ...) */
      TRef tridx = getslot(J, dst-1);
      TRef tr = TREF_NIL;
      ptrdiff_t idx = lj_ffrecord_select_mode(J, tridx, &J->L->base[dst-1]);
      if (idx < 0) goto nyivarg;
      if (idx != 0 && !tref_isinteger(tridx)) {
	if (tref_isstr(tridx))
	  tridx = emitir(IRTG(IR_STRTO, IRT_NUM), tridx, 0);
	tridx = emitir(IRTGI(IR_CONV), tridx, IRCONV_INT_NUM|IRCONV_INDEX);
      }
      if (idx != 0 && tref_isk(tridx)) {
	emitir(IRTGI(idx <= nvararg ? IR_GE : IR_LT),
	       fr, lj_ir_kint(J, frofs+8*(int32_t)idx));
	frofs -= 8;  /* Bias for 1-based index. */
      } else if (idx <= nvararg) {  /* Compute size. */
	TRef tmp = emitir(IRTI(IR_ADD), fr, lj_ir_kint(J, -frofs));
	if (numparams)
	  emitir(IRTGI(IR_GE), tmp, lj_ir_kint(J, 0));
	tr = emitir(IRTI(IR_BSHR), tmp, lj_ir_kint(J, 3));
	if (idx != 0) {
	  tridx = emitir(IRTI(IR_ADD), tridx, lj_ir_kint(J, -1));
	  rec_idx_abc(J, tr, tridx, (uint32_t)nvararg);
	}
      } else {
	TRef tmp = lj_ir_kint(J, frofs);
	if (idx != 0) {
	  TRef tmp2 = emitir(IRTI(IR_BSHL), tridx, lj_ir_kint(J, 3));
	  tmp = emitir(IRTI(IR_ADD), tmp2, tmp);
	} else {
	  tr = lj_ir_kint(J, 0);
	}
	emitir(IRTGI(IR_LT), fr, tmp);
      }
      if (idx != 0 && idx <= nvararg) {
	IRType t;
	TRef aref, vbase = emitir(IRT(IR_SUB, IRT_IGC), REF_BASE, fr);
	vbase = emitir(IRT(IR_ADD, IRT_PGC), vbase,
		       lj_ir_kintpgc(J, frofs-(8<<LJ_FR2)));
	t = itype2irt(&J->L->base[idx-2-LJ_FR2-nvararg]);
	aref = emitir(IRT(IR_AREF, IRT_PGC), vbase, tridx);
	tr = lj_record_vload(J, aref, 0, t);
      }
      J->base[dst-2-LJ_FR2] = tr;
      J->maxslot = dst-1-LJ_FR2;
      J->bcskip = 2;  /* Skip CALLM + select. */
    } else {
    nyivarg:
      setintV(&J->errinfo, BC_VARG);
      lj_trace_err_info(J, LJ_TRERR_NYIBC);
    }
  }
}

static int rec_bufstr_is_tg_tmpbuf(jit_State *J, IRIns *ir)
{
#if LJ_TARGET_X86ORX64
  IRIns *hdr;
  if (ir->o != IR_BUFSTR)
    return 0;
  hdr = IR(ir->op2);
  return hdr->o == IR_BUFHDR && hdr->op2 == IRBUFHDR_RESET &&
	 IR(hdr->op1)->o == IR_LREF;
#else
  UNUSED(J); UNUSED(ir);
  return 0;
#endif
}

/* -- Record allocations -------------------------------------------------- */

static TRef rec_tnew(jit_State *J, uint32_t ah)
{
  uint32_t asize = ah & 0x7ff;
  uint32_t hbits = ah >> 11;
  TRef tr;
  if (asize == 0x7ff) asize = 0x801;
  tr = emitir(IRTG(IR_TNEW, IRT_TAB), asize, hbits);
#ifdef LUAJIT_ENABLE_TABLE_BUMP
  rec_rbchash_publish(J, tr, J->pc);
#endif
  return tr;
}

/* -- Concatenation ------------------------------------------------------- */

/* Emit BUFHDR for the running thread group's temporary buffer. */
TRef lj_record_bufhdr(jit_State *J)
{
  TRef trl = emitir(IRT(IR_LREF, IRT_THREAD), 0, 0);
#if LJ_TARGET_X86ORX64
  return emitir(IRT(IR_BUFHDR, IRT_PGC), trl, IRBUFHDR_RESET);
#else
  TRef trsb = lj_ir_call(J, IRCALL_lj_buf_tmp_reset, trl);
  return emitir(IRT(IR_BUFHDR, IRT_PGC), trsb, IRBUFHDR_RESET);
#endif
}

typedef struct RecCatDataCP {
  TValue savetv[5+LJ_FR2];
  jit_State *J;
  BCReg baseslot, topslot;
  TRef tr;
} RecCatDataCP;

#if LJ_HASBUFFER
static int rec_cat_isbuf(TRef tr, cTValue *tv)
{
  return tref_isudata(tr) && tvisudata(tv) &&
	 lj_udata_udtype_acq(udataV(tv)) == UDTYPE_BUFFER;
}

static TRef rec_cat_bufstr(jit_State *J, TRef tr)
{
  TRef udtype = emitir(IRT(IR_FLOAD, IRT_U8), tr, IRFL_UDATA_UDTYPE);
  TRef sbx;
  emitir(IRTGI(IR_EQ), udtype, lj_ir_kint(J, UDTYPE_BUFFER));
  sbx = emitir(IRT(IR_ADD, IRT_PTR), tr, lj_ir_kintp(J, sizeof(GCudata)));
  return lj_ir_call(J, IRCALL_lj_bufx_tostr, lj_record_bufhdr(J), sbx);
}

#define rec_cat_compat(tr, tv) \
  (tref_isnumber_str((tr)) || rec_cat_isbuf((tr), (tv)))
#else
#define rec_cat_isbuf(tr, tv)	0
#define rec_cat_compat(tr, tv)	tref_isnumber_str((tr))
#endif

static TValue *rec_mm_concat_cp(lua_State *L, lua_CFunction dummy, void *ud)
{
  RecCatDataCP *rcd = (RecCatDataCP *)ud;
  jit_State *J = rcd->J;
  BCReg baseslot = rcd->baseslot, topslot = rcd->topslot;
  TRef *top = &J->base[topslot];
  BCReg s;
  RecordIndex ix;
  UNUSED(L); UNUSED(dummy);
  lj_assertJ(baseslot < topslot, "bad CAT arg");
  for (s = baseslot; s <= topslot; s++)
    (void)getslot(J, s);  /* Ensure all arguments have a reference. */
  if (rec_cat_compat(top[0], &J->L->base[topslot]) &&
      rec_cat_compat(top[-1], &J->L->base[topslot-1])) {
    TRef tr, hdr, *trp, *xbase, *base = &J->base[baseslot];
    /* First convert numbers to strings. */
    for (trp = top; trp >= base; trp--) {
      if (tref_isnumber(*trp))
	*trp = emitir(IRT(IR_TOSTR, IRT_STR), *trp,
		      tref_isnum(*trp) ? IRTOSTR_NUM : IRTOSTR_INT);
#if LJ_HASBUFFER
      else if (rec_cat_isbuf(*trp, &J->L->base[trp - J->base]))
	*trp = rec_cat_bufstr(J, *trp);
#endif
      else if (!tref_isstr(*trp))
	break;
    }
    xbase = ++trp;
    tr = hdr = lj_record_bufhdr(J);
    do {
      tr = emitir(IRTG(IR_BUFPUT, IRT_PGC), tr, *trp++);
    } while (trp <= top);
    tr = emitir(IRTG(IR_BUFSTR, IRT_STR), tr, hdr);
    J->maxslot = (BCReg)(xbase - J->base);
    if (xbase == base) {
      rcd->tr = tr;  /* Return simple concatenation result. */
      return NULL;
    }
    /* Pass partial result. */
    rcd->topslot = topslot = J->maxslot--;
    /* Save updated range of slots. */
    memcpy(rcd->savetv, &L->base[topslot-1], sizeof(rcd->savetv));
    *xbase = tr;
    top = xbase;
    setstrV(J->L, &ix.keyv, &J2G(J)->strempty);  /* Simulate string result. */
  } else {
    J->maxslot = topslot-1;
    copyTV(J->L, &ix.keyv, &J->L->base[topslot]);
  }
  copyTV(J->L, &ix.tabv, &J->L->base[topslot-1]);
  ix.tab = top[-1];
  ix.key = top[0];
  rec_mm_arith(J, &ix, MM_concat);  /* Call __concat metamethod. */
  rcd->tr = 0;  /* No result yet. */
  return NULL;
}

static TRef rec_cat(jit_State *J, BCReg baseslot, BCReg topslot)
{
  lua_State *L = J->L;
  ptrdiff_t delta = L->top - L->base;
  TValue errobj;
  RecCatDataCP rcd;
  int errcode;
  rcd.J = J;
  rcd.baseslot = baseslot;
  rcd.topslot = topslot;
  /* Save slots. */
  memcpy(rcd.savetv, &L->base[topslot-1], sizeof(rcd.savetv));
  errcode = lj_vm_cpcall(L, NULL, &rcd, rec_mm_concat_cp);
  if (errcode) copyTV(L, &errobj, L->top-1);
  /* Restore slots. */
  memcpy(&L->base[rcd.topslot-1], rcd.savetv, sizeof(rcd.savetv));
  if (errcode) {
    L->top = L->base + delta;
    copyTV(L, L->top++, &errobj);
    return (TRef)(-errcode);
  }
  return rcd.tr;
}

#undef rec_cat_compat
#undef rec_cat_isbuf

/* -- Record bytecode ops ------------------------------------------------- */

/* Prepare for comparison. */
static void rec_comp_prep(jit_State *J)
{
  /* Prevent merging with snapshot #0 (GC exit) since we fixup the PC. */
  if (J->cur.nsnap == 1 && J->cur.snap[0].ref == J->cur.nins)
    emitir_raw(IRT(IR_NOP, IRT_NIL), 0, 0);
  lj_snap_add(J);
}

/* Fixup comparison. */
static void rec_comp_fixup(jit_State *J, const BCIns *pc, int cond)
{
  BCIns jmpins = bc_load_acq(pc+1);
  const BCIns *npc = pc + 2 + (cond ? bc_j(jmpins) : 0);
  SnapShot *snap = &J->cur.snap[J->cur.nsnap-1];
  /* Set PC to opposite target to avoid re-recording the comp. in side trace. */
  SnapEntry *flink = &J->cur.snapmap[snap->mapofs + snap->nent];
  uint64_t pcbase;
  memcpy(&pcbase, flink, sizeof(uint64_t));
  pcbase = (pcbase & 0xff) | (u64ptr(npc) << 8);
  memcpy(flink, &pcbase, sizeof(uint64_t));
  J->needsnap = 1;
  if (bc_a(jmpins) < J->maxslot) J->maxslot = bc_a(jmpins);
  lj_snap_shrink(J);  /* Shrink last snapshot if possible. */
}

static void rec_setdst(jit_State *J, BCReg ra, TRef tr)
{
  if (!tr)
    return;
  J->base[ra] = tr;
  if (ra >= J->maxslot) {
    if (ra > J->maxslot) J->base[ra-1] = 0;
    J->maxslot = ra+1;
  }
}

/* Record the next bytecode instruction (_before_ it's executed). */
void lj_record_ins(jit_State *J)
{
  cTValue *lbase;
  RecordIndex ix;
  const BCIns *pc;
  BCIns ins;
  BCOp op;
  TRef ra, rb, rc;

  /* Perform post-processing action before recording the next instruction. */
  if (LJ_UNLIKELY(J->postproc != LJ_POST_NONE)) {
    switch (J->postproc) {
    case LJ_POST_FIXCOMP:  /* Fixup comparison. */
      pc = (const BCIns *)(uintptr_t)J2TG(J)->tmptv.u64;
      rec_comp_fixup(J, pc, (!tvistruecond(&J2TG(J)->tmptv2) ^
                             (bc_op(bc_load_acq(pc))&1)));
      /* fallthrough */
    case LJ_POST_FIXGUARD:  /* Fixup and emit pending guard. */
    case LJ_POST_FIXGUARDSNAP:  /* Fixup and emit pending guard and snapshot. */
      if (!tvistruecond(&J2TG(J)->tmptv2)) {
	J->fold.ins.o ^= 1;  /* Flip guard to opposite. */
	if (J->postproc == LJ_POST_FIXGUARDSNAP) {
	  SnapShot *snap = &J->cur.snap[J->cur.nsnap-1];
	  J->cur.snapmap[snap->mapofs+snap->nent-1]--;  /* False -> true. */
	}
      }
      lj_opt_fold(J);  /* Emit pending guard. */
      /* fallthrough */
    case LJ_POST_FIXBOOL:
      if (!tvistruecond(&J2TG(J)->tmptv2)) {
	BCReg s;
	TValue *tv = J->L->base;
	for (s = 0; s < J->maxslot; s++)  /* Fixup stack slot (if any). */
	  if (J->base[s] == TREF_TRUE && tvisfalse(&tv[s])) {
	    J->base[s] = TREF_FALSE;
	    break;
	  }
      }
      break;
    case LJ_POST_FIXCONST:
      {
	BCReg s;
	TValue *tv = J->L->base;
	for (s = 0; s < J->maxslot; s++)  /* Constify stack slots (if any). */
	  if (J->base[s] == TREF_NIL && !tvisnil(&tv[s]))
	    J->base[s] = lj_record_constify(J, &tv[s]);
      }
      break;
    case LJ_POST_FFRETRY:  /* Suppress recording of retried fast function. */
      if (bc_op(bc_load_acq(J->pc)) >= BC__MAX)
	return;
      break;
    default: lj_assertJ(0, "bad post-processing mode"); break;
    }
    J->postproc = LJ_POST_NONE;
  }

  /* Need snapshot before recording next bytecode (e.g. after a store). */
  if (J->needsnap) {
    J->needsnap = 0;
    if (J->pt && !bc_isfunc_or_ff(bc_op(bc_load_acq(J->pc)))) lj_snap_purge(J);
    lj_snap_add(J);
    J->mergesnap = 1;
  }

  /* Skip some bytecodes. */
  if (LJ_UNLIKELY(J->bcskip > 0)) {
    J->bcskip--;
    return;
  }

  /* Record only closed loops for root traces. */
  pc = J->pc;
  if (J->framedepth == 0 &&
     (MSize)((char *)pc - (char *)J->bc_min) >= J->bc_extent)
    lj_trace_err(J, LJ_TRERR_LLEAVE);

#ifdef LUA_USE_ASSERT
  rec_check_slots(J);
  rec_check_ir(J);
#endif

#if LJ_HASPROFILE
  rec_profile_ins(J, pc);
#endif

  /* Keep a copy of the runtime values of var/num/str operands. */
#define rav	(&ix.valv)
#define rbv	(&ix.tabv)
#define rcv	(&ix.keyv)

  lbase = J->L->base;
  if (LJ_UNLIKELY(J->root_startins_pending)) {
    /* ITERN is the only root instruction recorded at the start. The TRACE
    ** start callback may have despecialized its shared word after trace_start
    ** captured it, so consume that exact generation once. Later loop trips
    ** observe the then-current bytecode normally. */
    lj_assertJ(pc == J->startpc && bc_op(J->cur.startins) == BC_ITERN,
	       "bad pending root startins");
    ins = J->cur.startins;
    J->root_startins_pending = 0;
  } else {
    ins = bc_load_acq(pc);
  }
  op = bc_op(ins);
  ra = bc_a(ins);
  ix.val = 0;
  switch (bcmode_a(op)) {
  case BCMvar:
    rec_copy_runtime_tv(J, rav, &lbase[ra]); ix.val = ra = getslot(J, ra); break;
  default: break;  /* Handled later. */
  }
  rb = bc_b(ins);
  rc = bc_c(ins);
  switch (bcmode_b(op)) {
  case BCMnone: rb = 0; rc = bc_d(ins); break;  /* Upgrade rc to 'rd'. */
  case BCMvar:
    rec_copy_runtime_tv(J, rbv, &lbase[rb]); ix.tab = rb = getslot(J, rb); break;
  default: break;  /* Handled later. */
  }
  switch (bcmode_c(op)) {
  case BCMvar:
    rec_copy_runtime_tv(J, rcv, &lbase[rc]); ix.key = rc = getslot(J, rc); break;
  case BCMpri: setpriV(rcv, ~rc); ix.key = rc = TREF_PRI(IRT_NIL+rc); break;
  case BCMnum: { cTValue *tv = proto_knumtv(J->pt, rc);
    copyTV(J->L, rcv, tv); ix.key = rc = tvisint(tv) ? lj_ir_kint(J, intV(tv)) :
    tv->u32.hi == LJ_KEYINDEX ? (lj_ir_kint(J, 0) | TREF_KEYINDEX) :
    lj_ir_knumint(J, numV(tv)); } break;
  case BCMstr: { GCstr *s = gco2str(proto_kgc(J->pt, ~(ptrdiff_t)rc));
    setstrV(J->L, rcv, s); ix.key = rc = lj_ir_kstr(J, s); } break;
  default: break;  /* Handled later. */
  }

  switch (op) {

  /* -- Comparison ops ---------------------------------------------------- */

  case BC_ISLT: case BC_ISGE: case BC_ISLE: case BC_ISGT:
#if LJ_HASFFI
    if (tref_iscdata(ra) || tref_iscdata(rc)) {
      rec_mm_comp_cdata(J, &ix, op, ((int)op & 2) ? MM_le : MM_lt);
      break;
    }
#endif
    /* Emit nothing for two numeric or string consts. */
    if (!(tref_isk2(ra,rc) && tref_isnumber_str(ra) && tref_isnumber_str(rc))) {
      IRType ta = tref_isinteger(ra) ? IRT_INT : tref_type(ra);
      IRType tc = tref_isinteger(rc) ? IRT_INT : tref_type(rc);
      int irop;
      if (ta != tc) {
	/* Widen mixed number/int comparisons to number/number comparison. */
	if (ta == IRT_INT && tc == IRT_NUM) {
	  ra = emitir(IRTN(IR_CONV), ra, IRCONV_NUM_INT);
	  ta = IRT_NUM;
	} else if (ta == IRT_NUM && tc == IRT_INT) {
	  rc = emitir(IRTN(IR_CONV), rc, IRCONV_NUM_INT);
	} else if (LJ_52) {
	  ta = IRT_NIL;  /* Force metamethod for different types. */
	} else if (!((ta == IRT_FALSE || ta == IRT_TRUE) &&
		     (tc == IRT_FALSE || tc == IRT_TRUE))) {
	  break;  /* Interpreter will throw for two different types. */
	}
      }
      rec_comp_prep(J);
      irop = (int)op - (int)BC_ISLT + (int)IR_LT;
      if (ta == IRT_NUM) {
	if ((irop & 1)) irop ^= 4;  /* ISGE/ISGT are unordered. */
	if (!lj_ir_numcmp(numberVnum(rav), numberVnum(rcv), (IROp)irop))
	  irop ^= 5;
      } else if (ta == IRT_INT) {
	if (!lj_ir_numcmp(numberVnum(rav), numberVnum(rcv), (IROp)irop))
	  irop ^= 1;
      } else if (ta == IRT_STR) {
	if (!lj_ir_strcmp(strV(rav), strV(rcv), (IROp)irop)) irop ^= 1;
	ra = lj_ir_call(J, IRCALL_lj_str_cmp, ra, rc);
	rc = lj_ir_kint(J, 0);
	ta = IRT_INT;
      } else {
	rec_mm_comp(J, &ix, (int)op);
	break;
      }
      emitir(IRTG(irop, ta), ra, rc);
      rec_comp_fixup(J, J->pc, ((int)op ^ irop) & 1);
    }
    break;

  case BC_ISEQV: case BC_ISNEV:
  case BC_ISEQS: case BC_ISNES:
  case BC_ISEQN: case BC_ISNEN:
  case BC_ISEQP: case BC_ISNEP:
#if LJ_HASFFI
    if (tref_iscdata(ra) || tref_iscdata(rc)) {
      rec_mm_comp_cdata(J, &ix, op, MM_eq);
      break;
    }
#endif
    /* Emit nothing for two non-table, non-udata consts. */
    if (!(tref_isk2(ra, rc) && !(tref_istab(ra) || tref_isudata(ra)))) {
      int diff;
      rec_comp_prep(J);
      diff = lj_record_objcmp(J, ra, rc, rav, rcv);
      if (diff == 2 || !(tref_istab(ra) || tref_isudata(ra)))
	rec_comp_fixup(J, J->pc, ((int)op & 1) == !diff);
      else if (diff == 1)  /* Only check __eq if different, but same type. */
	rec_mm_equal(J, &ix, (int)op);
    }
    break;

  /* -- Unary test and copy ops ------------------------------------------- */

  case BC_ISTC: case BC_ISFC:
    if ((op & 1) == tref_istruecond(rc))
      rc = 0;  /* Don't store if condition is not true. */
    /* fallthrough */
  case BC_IST: case BC_ISF:  /* Type specialization suffices. */
    {
      BCReg top = bc_a(bc_load_acq(pc+1));
      if (top < J->maxslot) J->maxslot = top;  /* Shrink used slots. */
    }
    break;

  case BC_ISTYPE: case BC_ISNUM:
    /* These coercions need to correspond with lj_meta_istype(). */
    if (LJ_DUALNUM && rc == ~LJ_TNUMX+1)
      ra = lj_opt_narrow_toint(J, ra);
    else if (rc == ~LJ_TNUMX+2)
      ra = lj_ir_tonum(J, ra);
    else if (rc == ~LJ_TSTR+1)
      ra = lj_ir_tostr(J, ra);
    /* else: type specialization suffices. */
    J->base[bc_a(ins)] = ra;
    break;

  /* -- Unary ops --------------------------------------------------------- */

  case BC_NOT:
    /* Type specialization already forces const result. */
    rc = tref_istruecond(rc) ? TREF_FALSE : TREF_TRUE;
    break;

  case BC_LEN:
    if (tref_isstr(rc)) {
      IRIns *ir = IR(tref_ref(rc));
      if (rec_bufstr_is_tg_tmpbuf(J, ir))
	rc = lj_ir_call(J, IRCALL_lj_buf_len_tg_forjit, ir->op1);
      else
	rc = emitir(IRTI(IR_FLOAD), rc, IRFL_STR_LEN);
    } else if (!LJ_52 && tref_istab(rc))
      rc = lj_record_tab_len(J, rc);
    else
      rc = rec_mm_len(J, rc, rcv);
    break;

  /* -- Arithmetic ops ---------------------------------------------------- */

  case BC_UNM:
    if (tref_isnumber_str(rc)) {
      rc = lj_opt_narrow_unm(J, rc, rcv);
    } else {
      ix.tab = rc;
      copyTV(J->L, &ix.tabv, rcv);
      rc = rec_mm_arith(J, &ix, MM_unm);
    }
    break;

  case BC_ADDNV: case BC_SUBNV: case BC_MULNV: case BC_DIVNV: case BC_MODNV:
    /* Swap rb/rc and rbv/rcv. rav is temp. */
    ix.tab = rc; ix.key = rc = rb; rb = ix.tab;
    copyTV(J->L, rav, rbv);
    copyTV(J->L, rbv, rcv);
    copyTV(J->L, rcv, rav);
    if (op == BC_MODNV)
      goto recmod;
    /* fallthrough */
  case BC_ADDVN: case BC_SUBVN: case BC_MULVN: case BC_DIVVN:
  case BC_ADDVV: case BC_SUBVV: case BC_MULVV: case BC_DIVVV: {
    MMS mm = bcmode_mm(op);
    if (tref_isnumber_str(rb) && tref_isnumber_str(rc))
      rc = lj_opt_narrow_arith(J, rb, rc, rbv, rcv,
			       (int)mm - (int)MM_add + (int)IR_ADD);
    else
      rc = rec_mm_arith(J, &ix, mm);
    break;
    }

  case BC_MODVN: case BC_MODVV:
  recmod:
    if (tref_isnumber_str(rb) && tref_isnumber_str(rc))
      rc = lj_opt_narrow_mod(J, rb, rc, rbv, rcv);
    else
      rc = rec_mm_arith(J, &ix, MM_mod);
    break;

  case BC_POW:
    if (tref_isnumber_str(rb) && tref_isnumber_str(rc))
      rc = lj_opt_narrow_arith(J, rb, rc, rbv, rcv, IR_POW);
    else
      rc = rec_mm_arith(J, &ix, MM_pow);
    break;

  /* -- Miscellaneous ops ------------------------------------------------- */

  case BC_CAT:
    rc = rec_cat(J, rb, rc);
    if (rc >= 0xffffff00)
      lj_err_throw(J->L, -(int32_t)rc);  /* Propagate errors. */
    break;

  /* -- Constant and move ops --------------------------------------------- */

  case BC_MOV:
    /* Clear gap of method call to avoid resurrecting previous refs. */
    if (ra > J->maxslot) {
      memset(J->base + J->maxslot, 0, (ra - J->maxslot) * sizeof(TRef));
    }
    break;
  case BC_KSTR: case BC_KNUM: case BC_KPRI:
    break;
  case BC_KSHORT:
    rc = lj_ir_kint(J, (int32_t)(int16_t)rc);
    break;
  case BC_KNIL:
    if (LJ_FR2 && ra > J->maxslot)
      J->base[ra-1] = 0;
    while (ra <= rc)
      J->base[ra++] = TREF_NIL;
    if (rc >= J->maxslot) J->maxslot = rc+1;
    break;
#if LJ_HASFFI
  case BC_KCDATA:
    rc = lj_ir_kgc(J, proto_kgc(J->pt, ~(ptrdiff_t)rc), IRT_CDATA);
    break;
#endif

  /* -- Upvalue and function ops ------------------------------------------ */

  case BC_UGET:
    rc = rec_upvalue(J, rc, 0);
    break;
  case BC_USETV: case BC_USETS: case BC_USETN: case BC_USETP:
    rec_upvalue(J, ra, rc);
    break;
  case BC_CNEW:
    rc = lj_ir_call(J, IRCALL_lj_func_newuvcell_forjit, rec_celluv_base(J),
		    lj_ir_kint(J, (int32_t)ra));
    rec_setdst(J, (BCReg)ra, rc);
    break;
  case BC_CGET:
    rc = rec_celluv(J, rcv, rc, 0, bc_d(ins));
    rec_setdst(J, (BCReg)ra, rc);
    /*
    ** CGET writes a Lua register even when the recorder represents it as an
    ** SSA alias. Compiled code does not store the destination slot, so exits
    ** after this bytecode need a snapshot that can reconstruct it.
    */
    J->needsnap = 1;
    break;
  case BC_CSET:
    /*
    ** CSET updates a raw local slot or a closed cell. Keep following exits
    ** aligned with the interpreter-visible local value. A rooted store creates
    ** its exact completed-effect snapshot and clears this request itself.
    */
    J->needsnap = 1;
    rec_celluv(J, rav, ra, rc, bc_a(ins));
    break;
  case BC_FNEW:
    rc = rec_fnew(J, gco2pt(proto_kgc(J->pt, ~(ptrdiff_t)rc)));
    break;

  /* -- Table ops --------------------------------------------------------- */

  case BC_GGET: case BC_GSET:
    /* The function environment edge is mutable shared state. FLOAD cannot
    ** provide lifetime authority for a target captured before the trace starts;
    ** keep globals interpreted until their recorder/runtime path starts from a
    ** rooted function and admits the exact environment incarnation.
    */
    if (lj_record_mt_runtime_shared(J2G(J), J->L))
      lj_trace_err_info(J, LJ_TRERR_NYIBC);
    settabV(J->L, &ix.tabv, lj_func_env_acq(J->fn));
    ix.tab = emitir(IRT(IR_FLOAD, IRT_TAB), getcurrf(J), IRFL_FUNC_ENV);
    ix.idxchain = LJ_MAX_IDXCHAIN;
    rc = lj_record_idx(J, &ix);
    break;

  case BC_TGETB: case BC_TSETB:
    setintV(&ix.keyv, (int32_t)rc);
    ix.key = lj_ir_kint(J, (int32_t)rc);
    /* fallthrough */
  case BC_TGETV: case BC_TGETS: case BC_TSETV: case BC_TSETS:
    ix.idxchain = LJ_MAX_IDXCHAIN;
    rc = lj_record_idx(J, &ix);
    break;
  case BC_TGETR: case BC_TSETR:
    ix.idxchain = 0;
    rc = lj_record_idx(J, &ix);
    break;

  case BC_TSETM:
    rec_tsetm(J, ra, (BCReg)(J->L->top - J->L->base), (int32_t)rcv->u32.lo);
    J->maxslot = ra;  /* The table slot at ra-1 is the highest used slot. */
    break;

  case BC_TNEW:
    rc = rec_tnew(J, rc);
    break;
  case BC_TDUP:
    rc = emitir(IRTG(IR_TDUP, IRT_TAB),
		lj_ir_ktab(J, gco2tab(proto_kgc(J->pt, ~(ptrdiff_t)rc))), 0);
#ifdef LUAJIT_ENABLE_TABLE_BUMP
    rec_rbchash_publish(J, rc, pc);
#endif
    break;

  /* -- Calls and vararg handling ----------------------------------------- */

  case BC_ITERC:
    J->base[ra] = getslot(J, ra-3);
    J->base[ra+1+LJ_FR2] = getslot(J, ra-2);
    J->base[ra+2+LJ_FR2] = getslot(J, ra-1);
    { /* Do the actual copy now because lj_record_call needs the values. */
      TValue *b = &J->L->base[ra];
      copyTV(J->L, b, b-3);
      copyTV(J->L, b+1+LJ_FR2, b-2);
      copyTV(J->L, b+2+LJ_FR2, b-1);
      lj_state_stack_pubrange(J->L, J->L);
    }
    lj_record_call(J, ra, (ptrdiff_t)rc-1);
    break;

  /* L->top is set to L->base+ra+rc+NARGS-1+1. See lj_dispatch_ins(). */
  case BC_CALLM:
    rc = (BCReg)(J->L->top - J->L->base) - ra - LJ_FR2;
    /* fallthrough */
  case BC_CALL:
    lj_record_call(J, ra, (ptrdiff_t)rc-1);
    break;

  case BC_CALLMT:
    rc = (BCReg)(J->L->top - J->L->base) - ra - LJ_FR2;
    /* fallthrough */
  case BC_CALLT:
    lj_record_tailcall(J, ra, (ptrdiff_t)rc-1);
    break;

  case BC_VARG:
    rec_varg(J, ra, (ptrdiff_t)rb-1);
    break;

  /* -- Returns ----------------------------------------------------------- */

  case BC_RETM:
    /* L->top is set to L->base+ra+rc+NRESULTS-1, see lj_dispatch_ins(). */
    rc = (BCReg)(J->L->top - J->L->base) - ra + 1;
    /* fallthrough */
  case BC_RET: case BC_RET0: case BC_RET1:
#if LJ_HASPROFILE
    rec_profile_ret(J);
#endif
    lj_record_ret(J, ra, (ptrdiff_t)rc-1);
    break;

  /* -- Loops and branches ------------------------------------------------ */

  case BC_FORI:
    if (rec_for(J, pc, 0) != LOOPEV_LEAVE)
      J->loopref = J->cur.nins;
    break;
  case BC_JFORI:
    if (rec_for(J, pc, 0) != LOOPEV_LEAVE) {  /* Link to existing loop. */
      BCIns back = bc_load_acq(pc+((ptrdiff_t)rc-BCBIAS_J));
      TraceNo lnk = bc_d(back);
      if (bc_op(back) != BC_JFORL)
	lj_trace_err(J, LJ_TRERR_RETRY);
      (void)rec_traceref_live(J, lnk);
      lj_record_stop(J, LJ_TRLINK_ROOT, lnk);
    }
    /* Continue tracing if the loop is not entered. */
    break;

  case BC_FORL:
    rec_loop_interp(J, pc, rec_for(J, pc+((ptrdiff_t)rc-BCBIAS_J), 1));
    break;
  case BC_ITERL:
    rec_loop_interp(J, pc, rec_iterl(J, *pc));
    break;
  case BC_ITERN:
    rec_loop_interp(J, pc, rec_itern(J, ra, rb));
    break;
  case BC_LOOP:
    rec_loop_interp(J, pc, rec_loop(J, ra, 1));
    break;

  case BC_JFORL:
    {
      GCtrace *T = rec_traceref_live(J, rc);
      BCIns startins = trace_startins_acq(T);
      rec_loop_jit(J, rc, rec_for(J, pc+bc_j(startins), 1));
    }
    break;
  case BC_JITERL:
    {
      GCtrace *T = rec_traceref_live(J, rc);
      BCIns startins = trace_startins_acq(T);
      rec_loop_jit(J, rc, rec_iterl(J, startins));
    }
    break;
  case BC_JLOOP:
    {
      GCtrace *T = rec_traceref_live(J, rc);
      BCIns startins = trace_startins_acq(T);
      rec_loop_jit(J, rc, rec_loop(J, ra,
				   !bc_isret(bc_op(startins)) &&
				   bc_op(startins) != BC_ITERN));
    }
    break;

  case BC_IFORL:
  case BC_IITERL:
  case BC_ILOOP:
  case BC_IFUNCF:
  case BC_IFUNCV:
    lj_trace_err(J, LJ_TRERR_BLACKL);
    break;

  case BC_JMP:
    if (ra < J->maxslot)
      J->maxslot = ra;  /* Shrink used slots. */
    break;

  case BC_ISNEXT:
    rec_isnext(J, ra);
    break;

  /* -- Function headers -------------------------------------------------- */

  case BC_FUNCF:
    rec_func_lua(J);
    break;
  case BC_JFUNCF:
    rec_func_jit(J, rc);
    break;

  case BC_FUNCV:
    rec_func_vararg(J);
    rec_func_lua(J);
    break;
  case BC_JFUNCV:
    /* Cannot happen. No hotcall counting for varag funcs. */
    lj_assertJ(0, "unsupported vararg hotcall");
    break;

  case BC_FUNCC:
  case BC_FUNCCW:
    lj_ffrecord_func(J);
    break;

  case BC_UCLO:
    if (J->pt && proto_cellops(J->pt) && ra == 0)
      break;
    setintV(&J->errinfo, (int32_t)op);
    lj_trace_err_info(J, LJ_TRERR_NYIBC);
    break;

  default:
    if (op >= BC__MAX) {
      lj_ffrecord_func(J);
      break;
    }
    setintV(&J->errinfo, (int32_t)op);
    lj_trace_err_info(J, LJ_TRERR_NYIBC);
    break;
  }

  /* rc == 0 if we have no result yet, e.g. pending __index metamethod call. */
  if (bcmode_a(op) == BCMdst)
    rec_setdst(J, (BCReg)ra, rc);

#undef rav
#undef rbv
#undef rcv

  /* Limit the number of recorded IR instructions and constants. */
  if (J->cur.nins > REF_FIRST+(IRRef)J->record_param[JIT_P_maxrecord] ||
      J->cur.nk < REF_BIAS-(IRRef)J->record_param[JIT_P_maxirconst])
    lj_trace_err(J, LJ_TRERR_TRACEOV);
}

/* -- Recording setup ----------------------------------------------------- */

/* Setup recording for a root trace started by a hot loop. */
static const BCIns *rec_setup_root(jit_State *J, BCIns ins, BCIns root_iterl)
{
  /* Determine the next PC and the bytecode range for the loop. */
  const BCIns *pcj, *pc = J->pc;
  BCReg ra = bc_a(ins);
  switch (bc_op(ins)) {
  case BC_FORL:
    /*
    ** rec_for_loop() initializes the hidden FORL slots and the CGET-visible
    ** FORL_EXT slot before the body is recorded, so root numeric loops over
    ** local-cell protos keep stock snapshot shape in secondary TGs. Side traces
    ** that start after this setup are handled by rec_for_ext_cget().
    */
    J->bc_extent = (MSize)(-bc_j(ins))*sizeof(BCIns);
    pc += 1+bc_j(ins);
    J->bc_min = pc;
    break;
  case BC_ITERL:
    {
      BCIns prev =
	(BCIns)la_load32_acq((const uint32_t *)&pc[-1]);
      if (bc_op(prev) == BC_JLOOP)
	lj_trace_err(J, LJ_TRERR_LINNER);
      if (bc_op(prev) != BC_ITERC)
	lj_trace_err(J, LJ_TRERR_RETRY);
      J->maxslot = ra + bc_b(prev) - 1;
    }
    J->bc_extent = (MSize)(-bc_j(ins))*sizeof(BCIns);
    pc += 1+bc_j(ins);
    {
      BCIns guard =
	(BCIns)la_load32_acq((const uint32_t *)&pc[-1]);
      if ((bc_op(guard) != BC_JMP && bc_op(guard) != BC_ISNEXT) ||
	  bc_a(guard) != ra)
	lj_trace_err(J, LJ_TRERR_RETRY);
    }
    J->bc_min = pc;
    break;
  case BC_ITERN:
    if (bc_op(root_iterl) != BC_ITERL ||
	bc_a(root_iterl) != bc_a(ins))
      lj_trace_err(J, LJ_TRERR_RETRY);
    J->bc_extent = (MSize)(-bc_j(root_iterl))*sizeof(BCIns);
    J->bc_min = pc+2 + bc_j(root_iterl);
    J->maxslot = ra;
    J->root_startins_pending = 1;
    lj_trace_state_store_active(J, LJ_TRACE_RECORD_1ST);
    /* Record the first ITERN, too. */
    break;
  case BC_LOOP:
    /* Only check BC range for real loops, but not for "repeat until true". */
    pcj = pc + bc_j(ins);
    ins = (BCIns)la_load32_acq((const uint32_t *)pcj);
    if (bc_op(ins) == BC_JMP && bc_j(ins) < 0) {
      J->bc_min = pcj+1 + bc_j(ins);
      J->bc_extent = (MSize)(-bc_j(ins))*sizeof(BCIns);
    }
    J->maxslot = ra;
    pc++;
    break;
  case BC_RET:
  case BC_RET0:
  case BC_RET1:
    setintV(&J->errinfo, (int32_t)bc_op(ins));
    lj_trace_err_info(J, LJ_TRERR_NYIBC);
  case BC_FUNCF:
    /* No bytecode range check for root traces started by a hot call. */
    if (J->pt && J->pt->firstline == ~(BCLine)0) {
      setintV(&J->errinfo, (int32_t)bc_op(ins));
      lj_trace_err_info(J, LJ_TRERR_NYIBC);
    }
    if (rec_local_cell_entry_nyi(J))
      lj_trace_err_info(J, LJ_TRERR_NYIBC);
    J->maxslot = J->pt->numparams;
    pc++;
    break;
  case BC_CALLM:
  case BC_CALL:
  case BC_ITERC:
    /* No bytecode range check for stitched traces. */
    pc++;
    break;
  default:
    lj_assertJ(0, "bad root trace start bytecode %d", bc_op(ins));
    break;
  }
  return pc;
}

/* Exact argument count at the pre-IFUNCF FUNCF hot-call boundary. */
static ptrdiff_t rec_func_root_nargs(jit_State *J)
{
  ptrdiff_t nargs = J->L->top - J->L->base;
  lj_assertJ(nargs >= 0, "negative hotcall argument count");
  if (nargs < 0) nargs = 0;
  return nargs;
}

/* Setup for recording a new trace. */
void lj_record_setup(jit_State *J, BCIns root_iterl)
{
  uint32_t i;

  /* jit.opt.start commits each option separately. Sample after the TRACE-start
  ** callback and keep one set of optimizer assumptions through code emission,
  ** including retries. Cache sizes and hot counters remain live controls. */
  J->record_flags = jit_flags_acq(J);
  for (i = 0; i < JIT_P__MAX; i++)
    J->record_param[i] = jit_param_acq(J, i);

#if LJ_TARGET_ARM64
  memset(&J->arm64_child_return, 0, sizeof(J->arm64_child_return));
#endif

#if LJ_HASJIT_FFI_CALLXS
  J->pending_cdata_call_pc = NULL;
  J->pending_cdata_call_pt = NULL;
  J->pending_cdata_call_target = 0;
  J->pending_cdata_call_func = 0;
  J->pending_cdata_call_kind = JIT_CDATA_CALL_NONE;
#endif

  /* Initialize state related to current trace. */
  memset(J->slot, 0, sizeof(J->slot));
  memset(J->chain, 0, sizeof(J->chain));
#ifdef LUAJIT_ENABLE_TABLE_BUMP
  memset(J->rbchash, 0, sizeof(J->rbchash));
#endif
  memset(J->bpropcache, 0, sizeof(J->bpropcache));
  J->scev.idx = REF_NIL;
  setmref(J->scev.pc, NULL);

  J->baseslot = 1+LJ_FR2;  /* Invoking function is at base[-1-LJ_FR2]. */
  J->base = J->slot + J->baseslot;
  J->maxslot = 0;
  J->framedepth = 0;
  J->retdepth = 0;

  J->instunroll = J->record_param[JIT_P_instunroll];
  J->loopunroll = J->record_param[JIT_P_loopunroll];
  J->tailcalled = 0;
  J->loopref = 0;
  J->root_startins_pending = 0;

  J->bc_min = NULL;  /* Means no limit. */
  J->bc_extent = ~(MSize)0;

  /* Emit instructions for fixed references. Also triggers initial IR alloc. */
  emitir_raw(IRT(IR_BASE, IRT_PGC), J->parent, J->exitno);
  for (i = 0; i <= 2; i++) {
    IRIns *ir = IR(REF_NIL-i);
    ir->i = 0;
    ir->t.irt = (uint8_t)(IRT_NIL+i);
    ir->o = IR_KPRI;
    ir->prev = 0;
  }
  J->cur.nk = REF_TRUE;

  J->startpc = J->pc;
  setmref(J->cur.startpc, J->pc);
  if (lj_record_mt_runtime_shared(J2G(J), J->L) &&
      rec_proto_table_compound_shift(J->pt)) {
    /*
    ** Builtin table.remove/table.move are Lua compound shift loops. In shared
    ** MT they copy many table slots while other threads can retire and publish
    ** array/hash generations. The interpreter re-enters the table helpers for
    ** every element move; generated code does not yet carry one generation
    ** proof spanning the whole compound shift and every exit snapshot. Keep the
    ** builtin shift loop interpreted in shared MT, even if user code explicitly
    ** re-enables JIT for the builtin.
    */
    lj_trace_err_info(J, LJ_TRERR_NYIBC);
  }
  if (J->parent) {  /* Side trace. */
    GCtrace *T = rec_traceref_live(J, J->parent);
    SnapShot *snap = trace_snap_acq(T);
    TraceNo root = trace_root_acq(T);
    root = root ? root : J->parent;
    J->cur.root = (uint16_t)root;
    J->cur.startins = BCINS_AD(BC_JMP, 0, 0);
    /* Check whether we could at least potentially form an extra loop. */
    if (J->exitno == 0 && snap_nent_acq(&snap[0]) == 0) {
      /* We can narrow a FORL for some side traces, too. */
      BCIns init = J->pc > proto_bc(J->pt) ? bc_load_acq(J->pc-1) : 0;
      if (bc_op(init) == BC_JFORI &&
	  bc_d(bc_load_acq(J->pc-1+bc_j(init))) == root) {
	lj_snap_add(J);
	rec_for_loop(J, J->pc-1, &J->scev, 1);
	goto sidecheck;
      }
    }
#if LJ_TARGET_ARM64
	/* Keep the real selected continuation for ARM64 side tracing. The side
	** segment links back to its parent; clearing this would destroy inherited
	** snapshot ownership before the scalar proof runs. */
	if (J->parent != 0 && !lj_trace_arm64_first_side_loop_valid(
	      J, J->L, J->parent, J->exitno, J->pc, J->pc,
	      LJ_TRACE_ARM64_SIDE_CONTEXT_OWNER))
	  J->startpc = NULL;
#else
	if (J->exitno != 0 || snap_nent_acq(&snap[J->exitno]) != 0)
	  J->startpc = NULL;
#endif
    lj_snap_replay(J, T);
    if (rec_celluv_prepare_cget_sources(J, -1))
      lj_snap_add(J);
  sidecheck:
    if ((trace_nchild_acq(rec_traceref_live(J, J->cur.root)) >=
	 (MSize)J->record_param[JIT_P_maxside] ||
	 snap_count_acq(&snap[J->exitno]) >=
	 (uint32_t)J->record_param[JIT_P_hotexit] +
	 (uint32_t)J->record_param[JIT_P_tryside])) {
      BCIns next = bc_load_acq(J->pc);
      if (bc_op(next) == BC_JLOOP) {
	GCtrace *T = rec_traceref_live(J, bc_d(next));
	BCIns startins = trace_startins_acq(T);
	if (bc_op(startins) == BC_ITERN)
	  rec_itern(J, bc_a(startins), bc_b(startins));
      }
      lj_record_stop(J, LJ_TRLINK_INTERP, 0);
    }
  } else {  /* Root trace. */
    ptrdiff_t root_nargs = -1;
    J->cur.root = 0;
    lj_assertJ(J->cur.startins != 0, "missing captured root startins");
    J->pc = rec_setup_root(J, J->cur.startins, root_iterl);
    /* Note: the loop instruction itself is recorded at the end and not
    ** at the start! So snapshot #0 needs to point to the *next* instruction.
    ** The one exception is BC_ITERN, which sets LJ_TRACE_RECORD_1ST.
    */
    lj_snap_add(J);
    if (bc_op(J->cur.startins) == BC_FUNCF) {
      root_nargs = rec_func_root_nargs(J);
      /* Snapshot #0 must precede the missing-argument guards: a later call
      ** supplying a real value exits without restoring NIL over that value.
      ** Run this demand pass before promotion helpers so a failing guard has
      ** no speculative local-cell allocation to leave behind.
      */
      (void)rec_celluv_prepare_cget_sources(J, root_nargs);
    }
    if (bc_op(J->cur.startins) == BC_FORL)
      rec_for_loop(J, J->pc-1, &J->scev, 1);
    else if (bc_op(J->cur.startins) == BC_ITERC)
      J->startpc = NULL;
    rec_celluv_promote_pending(J);
    if (rec_celluv_prepare_cget_sources(J, -1))
      lj_snap_add(J);
    if (1 + J->pt->framesize >= LJ_MAX_JSLOTS)
      lj_trace_err(J, LJ_TRERR_STACKOV);
  }
#if LJ_HASPROFILE
  J->prev_pt = NULL;
  J->prev_line = -1;
#endif
#ifdef LUAJIT_ENABLE_CHECKHOOK
  /* Regularly check for instruction/line hooks from compiled code and
  ** exit to the interpreter if the hooks are set.
  **
  ** This is a compile-time option and disabled by default, since the
  ** hook checks may be quite expensive in tight loops.
  **
  ** Note this is only useful if hooks are *not* set most of the time.
  ** Use this only if you want to *asynchronously* interrupt the execution.
  **
  ** You can set the instruction hook via lua_sethook() with a count of 1
  ** from a signal handler or another native thread. Please have a look
  ** at the first few functions in luajit.c for an example (Ctrl-C handler).
  */
  {
    TRef tr = emitir(IRT(IR_XLOAD, IRT_U8),
		     lj_ir_kptr(J, &hookmask_field(J2G(J))), IRXLOAD_VOLATILE);
    tr = emitir(IRTI(IR_BAND), tr, lj_ir_kint(J, (LUA_MASKLINE|LUA_MASKCOUNT)));
    emitir(IRTGI(IR_EQ), tr, lj_ir_kint(J, 0));
  }
#endif
}

#undef IR
#undef emitir_raw
#undef emitir

#endif
