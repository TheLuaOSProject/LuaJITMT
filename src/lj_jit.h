/*
** Common definitions for the JIT compiler.
** Copyright (C) 2005-2026 Mike Pall. See Copyright Notice in luajit.h
*/

#ifndef _LJ_JIT_H
#define _LJ_JIT_H

#include "lj_obj.h"
#if LJ_HASJIT
#include "lj_ir.h"

#if LJ_TARGET_ARM64 && defined(LUAJIT_USE_GDBJIT)
struct GDBJITPrepared;
#endif

/* -- JIT engine flags ---------------------------------------------------- */

/* General JIT engine flags. 4 bits. */
#define JIT_F_ON		0x00000001

/* CPU-specific JIT engine flags. 12 bits. Flags and strings must match. */
#define JIT_F_CPU		0x00000010

#if LJ_TARGET_X86ORX64

#define JIT_F_SSE3		(JIT_F_CPU << 0)
#define JIT_F_SSE4_1		(JIT_F_CPU << 1)
#define JIT_F_BMI2		(JIT_F_CPU << 2)


#define JIT_F_CPUSTRING		"\4SSE3\6SSE4.1\4BMI2"

#elif LJ_TARGET_ARM

#define JIT_F_ARMV6_		(JIT_F_CPU << 0)
#define JIT_F_ARMV6T2_		(JIT_F_CPU << 1)
#define JIT_F_ARMV7		(JIT_F_CPU << 2)
#define JIT_F_ARMV8		(JIT_F_CPU << 3)
#define JIT_F_VFPV2		(JIT_F_CPU << 4)
#define JIT_F_VFPV3		(JIT_F_CPU << 5)

#define JIT_F_ARMV6		(JIT_F_ARMV6_|JIT_F_ARMV6T2_|JIT_F_ARMV7|JIT_F_ARMV8)
#define JIT_F_ARMV6T2		(JIT_F_ARMV6T2_|JIT_F_ARMV7|JIT_F_ARMV8)
#define JIT_F_VFP		(JIT_F_VFPV2|JIT_F_VFPV3)

#define JIT_F_CPUSTRING		"\5ARMv6\7ARMv6T2\5ARMv7\5ARMv8\5VFPv2\5VFPv3"

#elif LJ_TARGET_PPC

#define JIT_F_SQRT		(JIT_F_CPU << 0)
#define JIT_F_ROUND		(JIT_F_CPU << 1)

#define JIT_F_CPUSTRING		"\4SQRT\5ROUND"

#elif LJ_TARGET_MIPS

#define JIT_F_MIPSXXR2		(JIT_F_CPU << 0)

#if LJ_TARGET_MIPS32
#if LJ_TARGET_MIPSR6
#define JIT_F_CPUSTRING		"\010MIPS32R6"
#else
#define JIT_F_CPUSTRING		"\010MIPS32R2"
#endif
#else
#if LJ_TARGET_MIPSR6
#define JIT_F_CPUSTRING		"\010MIPS64R6"
#else
#define JIT_F_CPUSTRING		"\010MIPS64R2"
#endif
#endif

#else

#define JIT_F_CPUSTRING		""

#endif

/* Optimization flags. 12 bits. */
#define JIT_F_OPT		0x00010000
#define JIT_F_OPT_MASK		0x0fff0000

#define JIT_F_OPT_FOLD		(JIT_F_OPT << 0)
#define JIT_F_OPT_CSE		(JIT_F_OPT << 1)
#define JIT_F_OPT_DCE		(JIT_F_OPT << 2)
#define JIT_F_OPT_FWD		(JIT_F_OPT << 3)
#define JIT_F_OPT_DSE		(JIT_F_OPT << 4)
#define JIT_F_OPT_NARROW	(JIT_F_OPT << 5)
#define JIT_F_OPT_LOOP		(JIT_F_OPT << 6)
#define JIT_F_OPT_ABC		(JIT_F_OPT << 7)
#define JIT_F_OPT_SINK		(JIT_F_OPT << 8)
#define JIT_F_OPT_FUSE		(JIT_F_OPT << 9)
#define JIT_F_OPT_FMA		(JIT_F_OPT << 10)

/* Optimizations names for -O. Must match the order above. */
#define JIT_F_OPTSTRING	\
  "\4fold\3cse\3dce\3fwd\3dse\6narrow\4loop\3abc\4sink\4fuse\3fma"

/* Optimization levels set a fixed combination of flags. */
#define JIT_F_OPT_0	0
#define JIT_F_OPT_1	(JIT_F_OPT_FOLD|JIT_F_OPT_CSE|JIT_F_OPT_DCE)
#define JIT_F_OPT_2	(JIT_F_OPT_1|JIT_F_OPT_NARROW|JIT_F_OPT_LOOP)
#define JIT_F_OPT_3	(JIT_F_OPT_2|\
  JIT_F_OPT_FWD|JIT_F_OPT_DSE|JIT_F_OPT_ABC|JIT_F_OPT_SINK|JIT_F_OPT_FUSE)
#define JIT_F_OPT_DEFAULT	JIT_F_OPT_3
/* Note: FMA is not set by default. */

/* -- JIT engine parameters ----------------------------------------------- */

/* Optimization parameters and their defaults. Length is a char in octal! */
#define JIT_PARAMDEF(_) \
  _(\010, maxtrace,	1000)	/* Max. # of traces in cache. */ \
  _(\011, maxrecord,	4000)	/* Max. # of recorded IR instructions. */ \
  _(\012, maxirconst,	500)	/* Max. # of IR constants of a trace. */ \
  _(\007, maxside,	100)	/* Max. # of side traces of a root trace. */ \
  _(\007, maxsnap,	500)	/* Max. # of snapshots for a trace. */ \
  _(\011, minstitch,	0)	/* Min. # of IR ins for a stitched trace. */ \
  \
  _(\007, hotloop,	56)	/* # of iter. to detect a hot loop/call. */ \
  _(\007, hotexit,	10)	/* # of taken exits to start a side trace. */ \
  _(\007, tryside,	4)	/* # of attempts to compile a side trace. */ \
  \
  _(\012, instunroll,	4)	/* Max. unroll for instable loops. */ \
  _(\012, loopunroll,	15)	/* Max. unroll for loop ops in side traces. */ \
  _(\012, callunroll,	3)	/* Max. unroll for recursive calls. */ \
  _(\011, recunroll,	2)	/* Min. unroll for true recursion. */ \
  \
  /* Size of each machine code area (in KBytes). */ \
  _(\011, sizemcode,	64) \
  /* Max. total size of all machine code areas (in KBytes). */ \
  _(\010, maxmcode,	2048) \
  /* End of list. */

enum {
#define JIT_PARAMENUM(len, name, value)	JIT_P_##name,
JIT_PARAMDEF(JIT_PARAMENUM)
#undef JIT_PARAMENUM
  JIT_P__MAX
};

#define JIT_PARAMSTR(len, name, value)	#len #name
#define JIT_P_STRING	JIT_PARAMDEF(JIT_PARAMSTR)

/* -- JIT engine data structures ------------------------------------------ */

/* Trace compiler state. */
typedef enum {
  LJ_TRACE_IDLE,	/* Trace compiler idle. */
  LJ_TRACE_ACTIVE = 0x10,
  LJ_TRACE_RECORD,	/* Bytecode recording active. */
  LJ_TRACE_RECORD_1ST,	/* Record 1st instruction, too. */
  LJ_TRACE_START,	/* New trace started. */
  LJ_TRACE_END,		/* End of trace. */
  LJ_TRACE_ASM,		/* Assemble trace. */
  LJ_TRACE_ERR,		/* Trace aborted with error. */
  /* Exact post-ASM publication seal. This state stays in the same atomic word
  ** as the asynchronous-abort bit, but an abort requester must not clear it:
  ** the recorder token and this state bridge a final one-shot SMR validation
  ** to an infallible publication suffix. Only the certified ARM64 first-side
  ** transaction may enter it for now. */
  LJ_TRACE_PUBLISH
} TraceState;

/* Post-processing action. */
typedef enum {
  LJ_POST_NONE,		/* No action. */
  LJ_POST_FIXCOMP,	/* Fixup comparison and emit pending guard. */
  LJ_POST_FIXGUARD,	/* Fixup and emit pending guard. */
  LJ_POST_FIXGUARDSNAP,	/* Fixup and emit pending guard and snapshot. */
  LJ_POST_FIXBOOL,	/* Fixup boolean result. */
  LJ_POST_FIXCONST,	/* Fixup constant results. */
  LJ_POST_FFRETRY	/* Suppress recording of retried fast functions. */
} PostProc;

/* Machine code type. */
#if LJ_TARGET_X86ORX64
typedef uint8_t MCode;
#else
typedef uint32_t MCode;
#endif

/* Linked list of MCode areas. */
typedef struct MCLink {
  MCode *next;		/* Next area. */
  size_t size;		/* Size of current area. */
  MCode *rw;		/* Writable alias of this area. */
} MCLink;

static LJ_AINLINE MCode *mcode_area_next_acq(const MCode *area)
{
  return (MCode *)la_loadptr_acq((void *const *)&((const MCLink *)area)->next);
}

static LJ_AINLINE void mcode_area_next_rel(MCode *area, MCode *next)
{
  la_storeptr_rel((void **)&((MCLink *)area)->next, next);
}

typedef struct MCodeRetire {
  MCode *area;		/* Preowned active or retired mcode area. */
  size_t size;		/* Size of owned area. */
  uint64_t retire_epoch;  /* Active sentinel or retirement epoch. */
  struct MCodeRetire *next;  /* Active-owner or retired-area records. */
} MCodeRetire;

#define MCODE_RETIRE_EPOCH_ACTIVE	(~(uint64_t)0)

static LJ_AINLINE MCodeRetire *
mcode_retired_next_acq(const MCodeRetire *ret)
{
  return (MCodeRetire *)la_loadptr_acq((void *const *)&ret->next);
}

static LJ_AINLINE void mcode_retired_next_rel(MCodeRetire *ret,
					      MCodeRetire *next)
{
  la_storeptr_rel((void **)&ret->next, next);
}

#define LJ_FLUSH_EPOCHS		2u

/* Stack snapshot header. */
typedef struct SnapShot {
  uint32_t mapofs;	/* Offset into snapshot map. */
  IRRef1 ref;		/* First IR ref for this snapshot. */
  uint16_t mcofs;	/* Offset into machine code in MCode units. */
  uint8_t nslots;	/* Number of valid slots. */
  uint8_t topslot;	/* Maximum frame extent. */
  uint8_t nent;		/* Number of compressed entries. */
  uint8_t count;	/* Count of taken exits for this snapshot. */
} SnapShot;

#define SNAPCOUNT_DONE	255	/* Side trace linked, or exit is non-recordable. */

/* Compressed snapshot entry. */
typedef uint32_t SnapEntry;

#define SNAP_FRAME		0x010000	/* Frame slot. */
#define SNAP_CONT		0x020000	/* Continuation slot. */
#define SNAP_NORESTORE		0x040000	/* No need to restore slot. */
#define SNAP_SOFTFPNUM		0x080000	/* Soft-float number. */
#define SNAP_KEYINDEX		0x100000	/* Traversal key index. */
LJ_STATIC_ASSERT(SNAP_FRAME == TREF_FRAME);
LJ_STATIC_ASSERT(SNAP_CONT == TREF_CONT);
LJ_STATIC_ASSERT(SNAP_KEYINDEX == TREF_KEYINDEX);

#define SNAP(slot, flags, ref)	(((SnapEntry)(slot) << 24) + (flags) + (ref))
#define SNAP_TR(slot, tr) \
  (((SnapEntry)(slot) << 24) + \
   ((tr) & (TREF_KEYINDEX|TREF_CONT|TREF_FRAME|TREF_REFMASK)))
#if !LJ_FR2
#define SNAP_MKPC(pc)		((SnapEntry)u32ptr(pc))
#endif
#define SNAP_MKFTSZ(ftsz)	((SnapEntry)(ftsz))
#define snap_ref(sn)		((sn) & 0xffff)
#define snap_slot(sn)		((BCReg)((sn) >> 24))
#define snap_isframe(sn)	((sn) & SNAP_FRAME)
#define snap_setref(sn, ref)	(((sn) & (0xffff0000&~SNAP_NORESTORE)) | (ref))

static LJ_AINLINE const BCIns *snap_pc(SnapEntry *sn)
{
#if LJ_FR2
  uint64_t pcbase;
  memcpy(&pcbase, sn, sizeof(uint64_t));
  return (const BCIns *)(pcbase >> 8);
#else
  return (const BCIns *)(uintptr_t)*sn;
#endif
}

static LJ_AINLINE MSize snap_mapofs_acq(const SnapShot *snap)
{
  return (MSize)la_load32_acq(&snap->mapofs);
}

static LJ_AINLINE IRRef snap_ref_acq(const SnapShot *snap)
{
  return (IRRef)la_load16_acq(&snap->ref);
}

static LJ_AINLINE MSize snap_nslots_acq(const SnapShot *snap)
{
  return (MSize)la_load8_acq(&snap->nslots);
}

static LJ_AINLINE MSize snap_topslot_acq(const SnapShot *snap)
{
  return (MSize)la_load8_acq(&snap->topslot);
}

static LJ_AINLINE void snap_topslot_rel(SnapShot *snap, MSize topslot)
{
  la_store8_rel(&snap->topslot, (uint8_t)topslot);
}

static LJ_AINLINE int snap_topslot_cas_acqrel(SnapShot *snap,
	uint8_t *topslot, MSize next)
{
  return la_cas8(&snap->topslot, topslot, (uint8_t)next,
		 LA_ACQ_REL, LA_ACQ);
}

static LJ_AINLINE MSize snap_mcofs_acq(const SnapShot *snap)
{
  return (MSize)la_load16_acq(&snap->mcofs);
}

static LJ_AINLINE MSize snap_nent_acq(const SnapShot *snap)
{
  return (MSize)la_load8_acq(&snap->nent);
}

static LJ_AINLINE MSize snap_count_acq(const SnapShot *snap)
{
  return (MSize)la_load8_acq(&snap->count);
}

static LJ_AINLINE void snap_count_rel(SnapShot *snap, MSize count)
{
  la_store8_rel(&snap->count, (uint8_t)count);
}

static LJ_AINLINE int snap_count_cas_acqrel(SnapShot *snap, uint8_t *count,
					    MSize next)
{
  return la_cas8(&snap->count, count, (uint8_t)next, LA_ACQ_REL, LA_ACQ);
}

static LJ_AINLINE MSize snap_count_xchg_acqrel(SnapShot *snap, MSize next)
{
  return (MSize)la_xchg8_acqrel(&snap->count, (uint8_t)next);
}

static LJ_AINLINE SnapEntry snapentry_acq(const SnapEntry *entry)
{
  return (SnapEntry)la_load32_acq(entry);
}

static LJ_AINLINE const BCIns *snap_pc_acq(const SnapEntry *sn)
{
#if LJ_FR2
  SnapEntry pcraw[2];
  pcraw[0] = snapentry_acq(&sn[0]);
  pcraw[1] = snapentry_acq(&sn[1]);
  return snap_pc(pcraw);
#else
  SnapEntry pcraw = snapentry_acq(sn);
  return snap_pc(&pcraw);
#endif
}

/* Snapshot and exit numbers. */
typedef uint32_t SnapNo;
typedef uint32_t ExitNo;

/* Trace number. */
typedef uint32_t TraceNo;	/* Used to pass around trace numbers. */
typedef uint16_t TraceNo1;	/* Stored trace number. */

typedef struct TraceVec {
  MSize sizetrace;	/* Number of trace slots. */
  uint64_t retire_epoch;  /* Safepoint epoch when retired. */
  struct TraceVec *retired_next;  /* Retired trace vectors. */
  GCRef slot[1];	/* Trace slots. */
} TraceVec;
#define tracevec_size(sz) \
  ((GCSize)offsetof(TraceVec, slot) + (GCSize)(sz)*sizeof(GCRef))

/* Type of link. ORDER LJ_TRLINK */
typedef enum {
  LJ_TRLINK_NONE,		/* Incomplete trace. No link, yet. */
  LJ_TRLINK_ROOT,		/* Link to other root trace. */
  LJ_TRLINK_LOOP,		/* Loop to same trace. */
  LJ_TRLINK_TAILREC,		/* Tail-recursion. */
  LJ_TRLINK_UPREC,		/* Up-recursion. */
  LJ_TRLINK_DOWNREC,		/* Down-recursion. */
  LJ_TRLINK_INTERP,		/* Fallback to interpreter. */
  LJ_TRLINK_RETURN,		/* Return to interpreter. */
  LJ_TRLINK_STITCH		/* Trace stitching. */
} TraceLink;

#if LJ_TARGET_ARM64
/* Token-private witness for a represented one-result child returning into
** the exact root CALL slot while recording an ARM64 side trace. This is a
** source/frame boundary record, not admission authority by itself. */
typedef struct LJArm64ChildReturnCert {
  const GCproto *childpt, *callerpt;
  const GCfunc *childfn, *callerfn;
  const BCIns *child_startpc, *child_retpc;
  const BCIns *caller_callpc, *caller_returnpc;
  uint64_t parent_generation;
  IRRef split_nins, child_result, caller_result;
  TraceNo parentno, traceno;
  ExitNo exitno;
  BCReg caller_result_slot, child_baseslot;
  uint8_t nresults, valid;
} LJArm64ChildReturnCert;

/* Publication-time proof of the immutable root body. This is an exact tuple,
** not a hash: entry compares it while holding the native lifetime lease. */
typedef struct LJArm64RootCertificate {
  uint64_t generation;
  const struct GCtrace *body;
  const IRIns *ir;
  const SnapShot *snap;
  const SnapEntry *snapmap;
  const GCobj *startpt;
  const BCIns *startpc;
  const BCIns *entrybc;
  MSize nentrybc;
  const MCode *mcode;
  MCode *const *exittab;
  const MCode *exitstub;
  IRRef nins, nk;
  MSize nsnap, nsnapmap, szmcode, mcloop, spadjust, topslot;
  MSize proto_sizebc, proto_numparams;
  BCIns startins;
  uint32_t admission;
  TraceNo traceno;
} LJArm64RootCertificate;

/* Publication proof for a first-level ARM64 side body. It binds the exact
** child allocation and the selected parent exit generation used at publish. */
typedef struct LJArm64SideCertificate {
  uint64_t generation, parent_generation;
  const struct GCtrace *body, *parent;
  const IRIns *ir;
  const SnapShot *snap, *parent_snap;
  const SnapEntry *snapmap, *parent_snapmap;
  const GCobj *startpt;
  const BCIns *startpc;
  const MCode *mcode, *exitstub, *parent_mcode, *parent_exitstub;
  MCode **exittab, **parent_exittab;
  IRRef nins, nk;
  MSize nsnap, nsnapmap, szmcode, mcloop, spadjust, topslot;
  MSize parent_nins, parent_nk, parent_nsnap, parent_nsnapmap;
  MSize parent_szmcode, parent_mcloop, parent_spadjust, parent_topslot;
  BCIns startins, continuationins;
  TraceNo traceno, rootno, link, nextroot, nchild;
  TraceNo parentno, parent_root, parent_link, parent_nextroot;
  uint32_t admission, parent_admission;
  uint8_t linktype, parent_linktype, sinktags, parent_sinktags;
  ExitNo exitno;
} LJArm64SideCertificate;
#endif

/* Trace object. */
typedef struct GCtrace {
  GCHeader;
  uint16_t nsnap;	/* Number of snapshots. */
  IRRef nins;		/* Next IR instruction. Biased with REF_BIAS. */
#if LJ_GC64
  uint32_t unused_gc64;  /* ARM64 immutable admission certificate. */
#endif
  GCRef gclist;
  IRIns *ir;		/* IR instructions/constants. Biased with REF_BIAS. */
  IRRef nk;		/* Lowest IR constant. Biased with REF_BIAS. */
  uint32_t nsnapmap;	/* Number of snapshot map elements. */
  SnapShot *snap;	/* Snapshot array. */
  SnapEntry *snapmap;	/* Snapshot map. */
  GCRef startpt;	/* Starting prototype. */
  MRef startpc;		/* Bytecode PC of starting instruction. */
  BCIns startins;	/* Original bytecode of starting instruction. */
  MSize szmcode;	/* Size of machine code. */
  MCode *mcode;		/* Start of machine code. */
  MCode **exittab;	/* Exit target slots, one per snapshot. */
  MCode *exitstub;	/* Per-trace exit indirection stubs. */
#if LJ_ABI_PAUTH
  ASMFunction mcauth;	/* Start of machine code, with ptr auth applied. */
#endif
  MSize mcloop;		/* Offset of loop start in machine code. */
  uint16_t nchild;	/* Number of child traces (root trace only). */
  uint16_t spadjust;	/* Stack pointer adjustment (offset in bytes). */
  TraceNo1 traceno;	/* Trace number. */
  TraceNo1 link;	/* Linked trace (or self for loops). */
  TraceNo1 root;	/* Root trace of side trace (or 0 for root traces). */
  TraceNo1 nextroot;	/* Next root trace for same prototype. */
  TraceNo1 nextside;	/* Next side trace of same root trace. */
  uint8_t sinktags;	/* Trace has SINK tags. */
  uint8_t topslot;	/* Top stack slot already checked to be allocated. */
  uint8_t linktype;	/* Type of link. */
  uint8_t unused1;
  uint32_t native_pins;  /* Closed admission bit + exact-body native leases. */
  uint64_t retire_epoch;  /* Safepoint epoch + 1 when retirement is claimed. */
  struct GCtrace *retired_next;  /* Token-owned tagged retire-list link. */
#if LJ_TARGET_ARM64
  uint64_t arm64_generation;  /* Exact allocation serial, never reused. */
  MSize arm64_nentrybc;  /* Exact FUNCF body words in the compact tail. */
  LJArm64RootCertificate arm64_root_cert;
  LJArm64SideCertificate arm64_side_cert;
#endif
#ifdef LUAJIT_USE_GDBJIT
  void *gdbjit_entry;	/* GDB JIT entry. */
#endif
} GCtrace;

#define TRACE_EXITTAB_MCODE		0x01
#define TRACE_SCOPE_FLUSH_PENDING	0x02
#define TRACE_ENTRY_INVALIDATED		0x04
#define TRACE_RETIRED_UNPUBLISHED	0x08
#define TRACE_ARM64_INT_LOOP_ADMITTED	0x10
#define TRACE_ARM64_INT_FORL_ADMITTED	0x20
#define TRACE_ARM64_TRUE_FUNCF_ADMITTED	0x40
#define TRACE_ARM64_INT_SIDE_ADMITTED	0x80
#define TRACE_ARM64_ITERL_ADMITTED	0x100
#define TRACE_ARM64_NUM_FORL_ADMITTED	0x200
#define TRACE_ARM64_NUM_FORL_ASCENDING	0x400
#define TRACE_ARM64_NUM_FORL_DESCENDING	0x800
#define TRACE_RETIRE_PENDING		0x10
#if LJ_TARGET_ARM64
/* Keep target admission separate from common mutable trace lifecycle flags.
** This uses existing GC64 padding and preserves all trace offsets and size. */
static LJ_AINLINE uint32_t trace_arm64_admission_acq(const GCtrace *T)
{
  return la_load32_acq(&T->unused_gc64);
}

static LJ_AINLINE void trace_arm64_admission_rel(GCtrace *T, uint32_t flags)
{
  la_store32_rel(&T->unused_gc64, flags);
}
#endif

#define TRACE_ENTRY_GATED \
  (TRACE_SCOPE_FLUSH_PENDING|TRACE_ENTRY_INVALIDATED)

/* A committed root which lost its bytecode CAS remains inspectable in its
** exact public slot until an IDLE recorder-token owner consumes this request.
** The slot is a semantic GC root while pending; it is not a retire-list node
** until ordinary preserved retirement claims a nonzero epoch. */
static LJ_AINLINE int trace_retire_pending_acq(const GCtrace *T)
{
  return (la_load8_acq(&T->unused1) & TRACE_RETIRE_PENDING) != 0;
}

/* An assembler scratch copy is never a semantic trace body. Once this bit is
** published it is immutable until the retire-list owner destroys the exact
** allocation. Acquire readers may therefore select the raw-only consumer path
** without inspecting uninitialized compact snapshot or native-code fields. */
static LJ_AINLINE int trace_retired_unpublished_acq(const GCtrace *T)
{
  return (la_load8_acq(&T->unused1) & TRACE_RETIRED_UNPUBLISHED) != 0;
}

static LJ_AINLINE void trace_retired_unpublished_set_rel(GCtrace *T)
{
  uint8_t flags = la_load8_acq(&T->unused1);
  while ((flags & TRACE_RETIRED_UNPUBLISHED) == 0) {
    uint8_t next = (uint8_t)(flags | TRACE_RETIRED_UNPUBLISHED);
    if (la_cas8(&T->unused1, &flags, next, LA_ACQ_REL, LA_ACQ))
      return;
  }
}

#define TRACE_NATIVE_PIN_CLOSED		0x80000000u
#define TRACE_NATIVE_PIN_COUNT_MASK	0x7fffffffu

/* Low tags in GCtrace.retired_next. GCtrace allocations are pointer-aligned. */
#define TRACE_RETIRED_LINK_UNLINKED	((uintptr_t)1u)
#define TRACE_RETIRED_LINK_LISTED	((uintptr_t)2u)
#define TRACE_RETIRED_LINK_TAGMASK	((uintptr_t)3u)

static LJ_AINLINE int trace_exittab_ismcode(const GCtrace *T)
{
  return (la_load8_acq(&T->unused1) & TRACE_EXITTAB_MCODE) != 0;
}

static LJ_AINLINE void trace_exittab_mcode_set(GCtrace *T)
{
  (void)la_or8_rlx(&T->unused1, TRACE_EXITTAB_MCODE);
}

static LJ_AINLINE void trace_exittab_mcode_clear(GCtrace *T)
{
  (void)la_and8_rlx(&T->unused1, (uint8_t)~TRACE_EXITTAB_MCODE);
}

static LJ_AINLINE uint32_t trace_native_pinword_acq(const GCtrace *T)
{
  return la_load32_acq(&T->native_pins);
}

static LJ_AINLINE uint32_t trace_native_pins_acq(const GCtrace *T)
{
  return trace_native_pinword_acq(T) & TRACE_NATIVE_PIN_COUNT_MASK;
}

static LJ_AINLINE int trace_native_pin_closed_acq(const GCtrace *T)
{
  return (trace_native_pinword_acq(T) & TRACE_NATIVE_PIN_CLOSED) != 0;
}

#define gco2trace(o)	check_exp((o)->gch.gct == ~LJ_TTRACE, (GCtrace *)(o))
#define LJ_TRACE_PENDING	((uintptr_t)1u)
static LJ_AINLINE GCtrace *traceref_fromgco(GCobj *o)
{
  return (uintptr_t)o <= LJ_TRACE_PENDING ? NULL : gco2trace(o);
}
static LJ_AINLINE GCtrace *traceref_fromgco_safe(GCobj *o)
{
  if ((uintptr_t)o <= LJ_TRACE_PENDING || !checkptrGC(o) ||
      o->gch.gct != (uint32_t)~LJ_TTRACE)
    return NULL;
  return (GCtrace *)o;
}
#define tracevec_acq(J) \
  ((TraceVec *)la_loadptr_acq((void *const *)&(J)->tracev))
#define tracevec_rel(J, tv) \
  la_storeptr_rel((void **)&(J)->tracev, (tv))
static LJ_AINLINE TraceVec *tracevec_retired_next_acq(const TraceVec *tv)
{
  return (TraceVec *)la_loadptr_acq((void *const *)&tv->retired_next);
}

static LJ_AINLINE void tracevec_retired_next_rel(TraceVec *tv, TraceVec *next)
{
  la_storeptr_rel((void **)&tv->retired_next, next);
}

static LJ_AINLINE uintptr_t trace_retired_link_acq(const GCtrace *T)
{
  return (uintptr_t)la_loadptr_acq((void *const *)&T->retired_next);
}

static LJ_AINLINE void trace_retired_link_rel(GCtrace *T, uintptr_t link)
{
  la_storeptr_rel((void **)&T->retired_next, (void *)link);
}

static LJ_AINLINE void trace_retired_link_unlinked_rel(GCtrace *T)
{
  la_storeptr_rel((void **)&T->retired_next,
		  (void *)TRACE_RETIRED_LINK_UNLINKED);
}

static LJ_AINLINE int trace_retired_link_listed_acq(const GCtrace *T)
{
  return (trace_retired_link_acq(T) & TRACE_RETIRED_LINK_LISTED) != 0;
}

static LJ_AINLINE GCtrace *trace_retired_next_acq(const GCtrace *T)
{
  return (GCtrace *)(trace_retired_link_acq(T) &
		     ~(uintptr_t)TRACE_RETIRED_LINK_TAGMASK);
}

#define traceslot_ref_acq(J, n) \
  (&tracevec_acq((J))->slot[(n)])
#define traceslot_pending(J, n) \
  setgcrefrel(*traceslot_ref_acq((J), (n)), (const GCobj *)LJ_TRACE_PENDING)
#define traceslot_publish(J, n, T) \
  setgcrefrel(*traceslot_ref_acq((J), (n)), obj2gco((T)))
#define traceslot_clear(J, n) \
  setgcrefrel(*traceslot_ref_acq((J), (n)), NULL)
static LJ_AINLINE TraceNo traceno16_acq(const uint16_t *p)
{
  return (TraceNo)la_load16_acq(p);
}

static LJ_AINLINE void traceno16_rel(uint16_t *p, TraceNo traceno)
{
  la_store16_rel(p, (uint16_t)traceno);
}

static LJ_AINLINE int traceno16_cas_acqrel(uint16_t *p, uint16_t *traceno,
	TraceNo next)
{
  return la_cas16(p, traceno, (uint16_t)next, LA_ACQ_REL, LA_ACQ);
}

static LJ_AINLINE TraceNo proto_trace_acq(const GCproto *pt)
{
  return (TraceNo)(proto_jit_control_acq(pt) & PROTO_TRACE_MASK);
}

/* The recorder token serializes root topology. A competing mode change can
** still touch the same word, so preserve the flags as the claim becomes a
** published root or as retirement updates the anchor. */
static LJ_AINLINE void proto_trace_rel(GCproto *pt, TraceNo tr)
{
  uint32_t old = proto_jit_control_acq(pt);
  while (!la_cas32(&pt->jit_control, &old,
		   (old & ~(PROTO_TRACE_MASK|PROTO_TRACE_PUBLISHING)) | tr,
		   LA_ACQ_REL, LA_ACQ))
    ;
}

#define trace_traceno_acq(T)	traceno16_acq(&(T)->traceno)
#define trace_traceno_rel(T, tr)	traceno16_rel(&(T)->traceno, (tr))
#define trace_link_acq(T)	traceno16_acq(&(T)->link)
#define trace_link_rel(T, tr)	traceno16_rel(&(T)->link, (tr))
#define trace_root_acq(T)	traceno16_acq(&(T)->root)
#define trace_nextroot_acq(T)	traceno16_acq(&(T)->nextroot)
#define trace_nextroot_rel(T, tr)	traceno16_rel(&(T)->nextroot, (tr))
#define trace_nextside_acq(T)	traceno16_acq(&(T)->nextside)
#define trace_nextside_rel(T, tr)	traceno16_rel(&(T)->nextside, (tr))
static LJ_AINLINE int trace_nextside_cas_acqrel(GCtrace *T,
	uint16_t *traceno, TraceNo next)
{
  return traceno16_cas_acqrel(&T->nextside, traceno, next);
}

static LJ_AINLINE int trace_scope_pending_acq(const GCtrace *T)
{
  return (la_load8_acq(&T->unused1) & TRACE_SCOPE_FLUSH_PENDING) != 0;
}

static LJ_AINLINE int trace_runnable_acq(const GCtrace *T, TraceNo traceno)
{
  /* The combined entry gate prevents new VM/C validation and new recorder or
  ** assembler links from treating this trace as runnable. Scoped flushes set
  ** the pending member before an HS_EXIT_TRACES boundary; retire_epoch remains
  ** zero until the boundary leader has closed dependencies and unlinked it.
  */
  return T && trace_traceno_acq(T) == traceno &&
	 la_load64_acq(&T->retire_epoch) == 0 &&
	 (la_load8_acq(&T->unused1) & TRACE_ENTRY_GATED) == 0;
}

static LJ_AINLINE IRRef trace_nins_acq(const GCtrace *T)
{
  return (IRRef)la_load32_acq(&T->nins);
}

static LJ_AINLINE IRRef trace_nk_acq(const GCtrace *T)
{
  return (IRRef)la_load32_acq(&T->nk);
}

static LJ_AINLINE SnapNo trace_nsnap_acq(const GCtrace *T)
{
  return (SnapNo)la_load16_acq(&T->nsnap);
}

/* ARM64 side bodies reserve one additional table slot for the backend's
** stack-check exit. The root field is immutable after body publication. */
static LJ_AINLINE MSize trace_exittab_nslots_acq(const GCtrace *T)
{
  MSize n = (MSize)trace_nsnap_acq(T);
#if LJ_TARGET_ARM64 && LJ_ARM64_JIT_EXIT_TARGET_SLOTS
  if (trace_root_acq(T) != 0)
    n++;
#endif
  return n;
}

static LJ_AINLINE MSize trace_nsnapmap_acq(const GCtrace *T)
{
  return (MSize)la_load32_acq(&T->nsnapmap);
}

static LJ_AINLINE TraceLink trace_linktype_acq(const GCtrace *T)
{
  return (TraceLink)la_load8_acq(&T->linktype);
}

static LJ_AINLINE IRIns *trace_ir_acq(const GCtrace *T)
{
  return (IRIns *)la_loadptr_acq((void *const *)&T->ir);
}

static LJ_AINLINE MCode *trace_mcode_acq(const GCtrace *T)
{
  return (MCode *)la_loadptr_acq((void *const *)&T->mcode);
}

#if LJ_ABI_PAUTH
/* The signed entry pointer is published with the trace body. ARM64 entry
** validation must acquire it independently: a plain field read may race trace
** retirement even after the raw mcode address has been observed. */
static LJ_AINLINE ASMFunction trace_mcauth_acq(const GCtrace *T)
{
  return la_loadfunc_acq(&T->mcauth);
}
#endif

typedef struct TraceMCodeView {
  MCode *mcode;
  MSize szmcode;
  MCode *exitstub;
} TraceMCodeView;

static LJ_AINLINE MCode *trace_exitstub_acq(const GCtrace *T)
{
  return (MCode *)la_loadptr_acq((void *const *)&T->exitstub);
}

static LJ_AINLINE void trace_exitstub_rel(GCtrace *T, MCode *exitstub)
{
  la_storeptr_rel((void **)&T->exitstub, exitstub);
}

static LJ_AINLINE MCode **trace_exittab_acq(const GCtrace *T)
{
  return (MCode **)la_loadptr_acq((void *const *)&T->exittab);
}

static LJ_AINLINE void trace_exittab_rel(GCtrace *T, MCode **exittab)
{
  la_storeptr_rel((void **)&T->exittab, exittab);
}

static LJ_AINLINE MSize trace_szmcode_acq(const GCtrace *T)
{
  return (MSize)la_load32_acq(&T->szmcode);
}

static LJ_AINLINE MSize trace_mcloop_acq(const GCtrace *T)
{
  return (MSize)la_load32_acq(&T->mcloop);
}

static LJ_AINLINE const BCIns *trace_startpc_acq(const GCtrace *T)
{
  return mref_acq(T->startpc, const BCIns);
}

static LJ_AINLINE BCIns trace_startins_acq(const GCtrace *T)
{
  return (BCIns)la_load32_acq(&T->startins);
}

static LJ_AINLINE MSize trace_spadjust_acq(const GCtrace *T)
{
  return (MSize)la_load16_acq(&T->spadjust);
}

static LJ_AINLINE MSize trace_topslot_acq(const GCtrace *T)
{
  return (MSize)la_load8_acq(&T->topslot);
}

static LJ_AINLINE MSize trace_nchild_acq(const GCtrace *T)
{
  return (MSize)la_load16_acq(&T->nchild);
}

static LJ_AINLINE void trace_nchild_rel(GCtrace *T, MSize nchild)
{
  la_store16_rel(&T->nchild, (uint16_t)nchild);
}

static LJ_AINLINE int trace_nchild_cas_acqrel(GCtrace *T, uint16_t *nchild,
					      MSize next)
{
  return la_cas16(&T->nchild, nchild, (uint16_t)next, LA_ACQ_REL, LA_ACQ);
}

static LJ_AINLINE void trace_nchild_inc_acqrel(GCtrace *T)
{
  uint16_t nchild;
  do {
    nchild = (uint16_t)trace_nchild_acq(T);
  } while (!trace_nchild_cas_acqrel(T, &nchild, nchild + 1u));
}

static LJ_AINLINE void trace_nchild_dec_acqrel(GCtrace *T)
{
  uint16_t nchild;
  do {
    nchild = (uint16_t)trace_nchild_acq(T);
    if (nchild == 0)
      return;
  } while (!trace_nchild_cas_acqrel(T, &nchild, nchild - 1u));
}

static LJ_AINLINE SnapShot *trace_snap_acq(const GCtrace *T)
{
  return (SnapShot *)la_loadptr_acq((void *const *)&T->snap);
}

static LJ_AINLINE SnapEntry *trace_snapmap_acq(const GCtrace *T)
{
  return (SnapEntry *)la_loadptr_acq((void *const *)&T->snapmap);
}

#if !(LJ_TARGET_ARM64 && LJ_ARM64_JIT_EXIT_TARGET_SLOTS)
#define trace_exittarget_acq(T, exitno) \
  ((MCode *)la_loadptr_acq((void *const *)&trace_exittab_acq((T))[(exitno)]))
#define trace_exittarget_rel(T, exitno, target) \
  la_storeptr_rel((void **)&trace_exittab_acq((T))[(exitno)], (void *)(target))
#endif

#if LJ_TARGET_ARM64 && LJ_ARM64_JIT_EXIT_TARGET_SLOTS
/* ARM64e exit gates authenticate with the owning global_State in x22. Keep
** the signed representation intact in the data slot; strip only when C needs
** the raw address for identity or mcode-lifetime comparisons. */
static LJ_AINLINE void *trace_exittarget_arm64_encode(global_State *g,
						       MCode *target)
{
#if LJ_ABI_PAUTH
  ASMFunction signedtarget =
    lj_ptr_sign(ptrauth_nop_cast(ASMFunction, target), g);
  return ptrauth_nop_cast(void *, signedtarget);
#else
  UNUSED(g);
  return (void *)target;
#endif
}

static LJ_AINLINE void trace_exittarget_arm64_rel(global_State *g,
						   GCtrace *T, ExitNo exitno,
						   MCode *target)
{
  MCode **exittab = trace_exittab_acq(T);
  la_storeptr_rel((void **)&exittab[exitno],
		  trace_exittarget_arm64_encode(g, target));
}

static LJ_AINLINE MCode *trace_exittarget_arm64_acq(const GCtrace *T,
						     ExitNo exitno)
{
  MCode **exittab = trace_exittab_acq(T);
  MCode *target = (MCode *)la_loadptr_acq((void *const *)&exittab[exitno]);
#if LJ_ABI_PAUTH
  ASMFunction signedtarget = ptrauth_nop_cast(ASMFunction, target);
  return ptrauth_nop_cast(MCode *, lj_ptr_strip(signedtarget));
#else
  return target;
#endif
}

/* Compare the stored authenticated representation itself. Stripping before
** this CAS would accept a stale or wrong-discriminator ARM64e publication. */
static LJ_AINLINE int trace_exittarget_arm64_raw_cas_acqrel(
  MCode **slot, void **expected, void *desired)
{
  return la_casptr((void **)slot, expected, desired,
		   LA_ACQ_REL, LA_ACQ);
}
#endif

static LJ_AINLINE GCobj *trace_startptgco_acq(GCtrace *T)
{
  return gcref_acq(T->startpt);
}

static LJ_AINLINE GCproto *trace_startpt_acq(GCtrace *T)
{
  GCobj *o = trace_startptgco_acq(T);
  return o ? gco2pt(o) : NULL;
}

static LJ_AINLINE void trace_startpt_rel(GCtrace *T, GCproto *pt)
{
  setgcrefrel(T->startpt, obj2gco(pt));
}

static LJ_AINLINE void trace_startpt_clear(GCtrace *T)
{
  setgcrefnullrel(T->startpt);
}

#ifdef LUAJIT_USE_GDBJIT
static LJ_AINLINE void *trace_gdbjit_entry_acq(const GCtrace *T)
{
  return la_loadptr_acq((void *const *)&T->gdbjit_entry);
}

static LJ_AINLINE void trace_gdbjit_entry_rel(GCtrace *T, void *entry)
{
  la_storeptr_rel((void **)&T->gdbjit_entry, entry);
}
#endif

LJ_STATIC_ASSERT(offsetof(GChead, gclist) == offsetof(GCtrace, gclist));

static LJ_AINLINE MSize snap_nextofs(GCtrace *T, SnapShot *snap)
{
  if (snap+1 == &T->snap[T->nsnap])
    return T->nsnapmap;
  else
    return (snap+1)->mapofs;
}

static LJ_AINLINE MSize snap_nextofs_acq(const GCtrace *T, SnapShot *snap)
{
  SnapShot *snapbase = trace_snap_acq(T);
  if (snap+1 == &snapbase[trace_nsnap_acq(T)])
    return trace_nsnapmap_acq(T);
  else
    return snap_mapofs_acq(snap+1);
}

/* Round-robin penalty cache for bytecodes leading to aborted traces. */
typedef struct HotPenalty {
  MRef pc;		/* Starting bytecode PC. */
  uint16_t val;		/* Penalty value, i.e. hotcount start. */
  uint16_t reason;	/* Abort reason (really TraceErr). */
} HotPenalty;

#define PENALTY_SLOTS	64	/* Penalty cache slot. Must be a power of 2. */
#define PENALTY_MIN	(36*2)	/* Minimum penalty value. */
#define PENALTY_MAX	60000	/* Maximum penalty value. */
#define PENALTY_RNDBITS	4	/* # of random bits to add to penalty value. */

/* Round-robin backpropagation cache for narrowing conversions. */
typedef struct BPropEntry {
  IRRef1 key;		/* Key: original reference. */
  IRRef1 val;		/* Value: reference after conversion. */
  IRRef mode;		/* Mode for this entry (currently IRCONV_*). */
} BPropEntry;

/* Number of slots for the backpropagation cache. Must be a power of 2. */
#define BPROP_SLOTS	16

/* Scalar evolution analysis cache. */
typedef struct ScEvEntry {
  MRef pc;		/* Bytecode PC of FORI. */
  IRRef1 idx;		/* Index reference. */
  IRRef1 start;		/* Constant start reference. */
  IRRef1 stop;		/* Constant stop reference. */
  IRRef1 step;		/* Constant step reference. */
  IRType1 t;		/* Scalar type. */
  uint8_t dir;		/* Direction. 1: +, 0: -. */
} ScEvEntry;

/* Reverse bytecode map (IRRef -> PC). Only for selected instructions. */
typedef struct RBCHashEntry {
  MRef pc;		/* Bytecode PC. */
  GCRef pt;		/* Prototype. */
  IRRef ref;		/* IR reference. */
} RBCHashEntry;

/* Number of slots in the reverse bytecode hash table. Must be a power of 2. */
#define RBCHASH_SLOTS	8

/* 128 bit SIMD constants. */
enum {
  LJ_KSIMD_ABS,
  LJ_KSIMD_NEG,
  LJ_KSIMD__MAX
};
LJ_STATIC_ASSERT(LJ_GG_KSIMD_SLOTS == LJ_KSIMD__MAX*2u+1u);

enum {
#if LJ_TARGET_X64 || LJ_TARGET_MIPS64
  LJ_K64_M2P64,		/* -2^64 */
#endif
#if LJ_TARGET_X86ORX64
  LJ_K64_TOBIT,		/* 2^52 + 2^51 */
  LJ_K64_2P64,		/* 2^64 */
#endif
#if LJ_TARGET_MIPS64
  LJ_K64_2P63,		/* 2^63 */
#endif
#if LJ_TARGET_MIPS
  LJ_K64_2P31,		/* 2^31 */
#endif
#if LJ_TARGET_ARM64 || LJ_TARGET_MIPS64
  LJ_K64_VM_EXIT_HANDLER,
  LJ_K64_VM_EXIT_INTERP,
#endif
  LJ_K64__MAX,
};
#define LJ_K64__USED	(LJ_TARGET_X86ORX64 || LJ_TARGET_ARM64 || LJ_TARGET_MIPS)

enum {
#if LJ_TARGET_X86ORX64 || LJ_TARGET_MIPS64
  LJ_K32_M2P64,		/* -2^64 */
#endif
#if LJ_TARGET_MIPS64
  LJ_K32_2P63,		/* 2^63 */
#endif
#if LJ_TARGET_PPC
  LJ_K32_2P52_2P31,	/* 2^52 + 2^31 */
  LJ_K32_2P52,		/* 2^52 */
#endif
#if LJ_TARGET_PPC
  LJ_K32_2P31,		/* 2^31 */
#endif
#if LJ_TARGET_PPC || LJ_TARGET_MIPS32
  LJ_K32_VM_EXIT_HANDLER,
  LJ_K32_VM_EXIT_INTERP,
#endif
  LJ_K32__MAX
};
#define LJ_K32__USED	(LJ_TARGET_X86ORX64 || LJ_TARGET_PPC || LJ_TARGET_MIPS)

/* Get 16 byte aligned pointer to SIMD constant. */
#define LJ_KSIMD(J, n) \
  ((TValue *)(((intptr_t)&J2G(J)->ksimd[2*(n)] + 15) & ~(intptr_t)15))

/* Set/reset flag to activate the SPLIT pass for the current trace. */
#if LJ_SOFTFP32 || (LJ_32 && LJ_HASFFI)
#define lj_needsplit(J)		(J->needsplit = 1)
#define lj_resetsplit(J)	(J->needsplit = 0)
#else
#define lj_needsplit(J)		UNUSED(J)
#define lj_resetsplit(J)	UNUSED(J)
#endif

/* Fold state is used to fold instructions on-the-fly. */
typedef struct FoldState {
  IRIns ins;		/* Currently emitted instruction. */
  IRIns left[2];	/* Instruction referenced by left operand. */
  IRIns right[2];	/* Instruction referenced by right operand. */
} FoldState;

#if LJ_TARGET_ARM64
/* Token-private identity for one admitted first-level side parent. The exact
** TraceVec and child number pin the still-pending destination generation; the
** published parent body remains the lifetime discriminator. Mcode is the raw
** linked-tail identity and is authenticated again from the body on every
** capture/revalidation. A NULL body is the sole empty representation. */
typedef struct LJTraceArm64SideParentCert {
  TraceVec *tracev;
  GCtrace *body;
  MCode *mcode;
  MCode *rootmcode;
  const BCIns *continuation;
  BCIns continuationins;
  TraceNo parent;
  TraceNo root;
  ExitNo exitno;
  TraceNo child;
} LJTraceArm64SideParentCert;
LJ_STATIC_ASSERT(sizeof(LJTraceArm64SideParentCert) == 8*sizeof(uint64_t));
#endif

/* JIT compiler state. */
enum {
  JIT_CDATA_CALL_NONE,
  JIT_CDATA_CALL_EXACT,
  JIT_CDATA_CALL_PROTO,
  JIT_CDATA_CALL_FFID
};

typedef struct jit_State {
  GCtrace cur;		/* Current trace. */
  GCtrace *curfinal;	/* Final address of current trace (set during asm). */
#if LJ_TARGET_ARM64 && defined(LUAJIT_USE_GDBJIT)
  struct GDBJITPrepared *gdbjit_pending_abort;  /* Token-private metadata. */
#endif

  lua_State *L;		/* Current Lua state. */
  const BCIns *pc;	/* Current PC. */
  GCfunc *fn;		/* Current function. */
  GCproto *pt;		/* Current prototype. */
  TRef *base;		/* Current frame base, points into J->slots. */

  uint32_t flags;	/* JIT engine flags. */
  BCReg maxslot;	/* Relative to baseslot. */
  BCReg baseslot;	/* Current frame base, offset into J->slots. */

  uint8_t mergesnap;	/* Allowed to merge with next snapshot. */
  uint8_t needsnap;	/* Need snapshot before recording next bytecode. */
  IRType1 guardemit;	/* Accumulated IRT_GUARD for emitted instructions. */
  uint8_t bcskip;	/* Number of bytecode instructions to skip. */
  uint8_t root_startins_pending;  /* Record captured root ITERN once. */
  uint8_t loop_cdata_fload;  /* Token-private pure pre-MT unroll scope. */

  FoldState fold;	/* Fold state. */

  const BCIns *bc_min;	/* Start of allowed bytecode range for root trace. */
  MSize bc_extent;	/* Extent of the range. */

  TraceState state;	/* Trace compiler state. */

  int32_t instunroll;	/* Unroll counter for instable loops. */
  int32_t loopunroll;	/* Unroll counter for loop ops in side traces. */
  int32_t tailcalled;	/* Number of successive tailcalls. */
  int32_t framedepth;	/* Current frame depth. */
  int32_t retdepth;	/* Return frame depth (count of RETF). */

#if LJ_K32__USED
  uint32_t k32[LJ_K32__MAX];  /* Common 4 byte constants used by backends. */
#endif
#if LJ_K64__USED
  TValue k64[LJ_K64__MAX];  /* Common 8 byte constants. */
#endif

  IRIns *irbuf;		/* Temp. IR instruction buffer. Biased with REF_BIAS. */
  IRRef irtoplim;	/* Upper limit of instruction buffer (biased). */
  IRRef irbotlim;	/* Lower limit of instruction buffer (biased). */
  IRRef loopref;	/* Last loop reference or ref of final LOOP (or 0). */

  MSize sizesnap;	/* Size of temp. snapshot buffer. */
  SnapShot *snapbuf;	/* Temp. snapshot buffer. */
  SnapEntry *snapmapbuf;  /* Temp. snapshot map buffer. */
  MSize sizesnapmap;	/* Size of temp. snapshot map buffer. */

  PostProc postproc;	/* Required post-processing after execution. */
#if LJ_SOFTFP32 || (LJ_32 && LJ_HASFFI)
  uint8_t needsplit;	/* Need SPLIT pass. */
#endif
  uint8_t retryrec;	/* Retry recording. */

  TraceVec *tracev;	/* RCU-published trace vector. */
  TraceVec *retiredtracev;  /* Retired trace vectors awaiting SMR. */
  GCtrace *retiredtraces;  /* Retired trace bodies awaiting SMR. */
  TraceNo freetrace;	/* Start of scan for next free trace. */
  MSize sizetrace;	/* Token-held trace vector size mirror. */
  MSize gc_pressure_traces;  /* Published traces since last GC pressure try. */
  IRRef1 ktrace;	/* Reference to KGC with GCtrace. */

  IRRef1 chain[IR__MAX];  /* IR instruction skip-list chain anchors. */
  TRef slot[LJ_MAX_JSLOTS+LJ_STACK_EXTRA];  /* Stack slot map. */

  int32_t param[JIT_P__MAX];  /* JIT engine parameters. */
  /* Recorder-private copy. Only the recorder owner may read or write it.
  ** Public option updates apply independently to subsequent recordings. */
  uint32_t record_flags;
  int32_t record_param[JIT_P__MAX];

  MCode *exitstubgroup[LJ_MAX_EXITSTUBGR];  /* Exit stub group addresses. */

  HotPenalty penalty[PENALTY_SLOTS];  /* Penalty slots. */
  uint32_t penaltyslot;	/* Round-robin index into penalty slots. */

#ifdef LUAJIT_ENABLE_TABLE_BUMP
  RBCHashEntry rbchash[RBCHASH_SLOTS];  /* Reverse bytecode map. */
#endif

  BPropEntry bpropcache[BPROP_SLOTS];  /* Backpropagation cache slots. */
  uint32_t bpropslot;	/* Round-robin index into bpropcache slots. */

  ScEvEntry scev;	/* Scalar evolution analysis cache slots. */

  const BCIns *startpc;	/* Bytecode PC of starting instruction. */
  TraceNo parent;	/* Parent of current side trace (0 for root traces). */
  ExitNo exitno;	/* Exit number in parent of current side trace. */
  int exitcode;		/* Exit code from unwound trace. */

  BCIns *patchpc;	/* PC for pending re-patch. */
  BCIns patchins;	/* Instruction for pending re-patch. */

  int mcprot;		/* Protection of current mcode area. */
  MCode *mcarea;	/* Base of current mcode area. */
  MCode *mctop;		/* Top of current mcode area. */
  MCode *mcbot;		/* Bottom of current mcode area. */
  size_t szmcarea;	/* Size of current mcode area. */
  size_t szallmcarea;	/* Total size of all allocated mcode areas. */
  uint64_t mcreserve_generation;  /* Odd active/even inactive reservation. */
  MCodeRetire *activemcode;  /* Preowned nodes for active mcode areas. */
  MCodeRetire *retiredmcode;  /* Retired mcode areas awaiting SMR. */
  uintptr_t mcmin, mcmax;	/* Mcode allocation range. */

  TValue errinfo;	/* Additional info element for trace errors. */

#if LJ_HASPROFILE
  GCproto *prev_pt;	/* Previous prototype. */
  BCLine prev_line;	/* Previous line. */
  uint32_t prof_mode;	/* Profiling mode: 0, 'f', 'l'. */
#endif
  uint64_t trace_reclaim_epoch;  /* Last stable completed-epoch trace scan. */
  uint64_t mcode_reclaim_epoch;  /* Last stable completed-epoch mcode scan. */
  uint64_t trace_pin_release_seq;  /* Atomic final-release notification. */
  uint64_t trace_reclaim_pin_seq;  /* Token-owned trace-scan notification. */
  uint64_t mcode_reclaim_pin_seq;  /* Token-owned mcode-scan notification. */
#if LJ_HASJIT_FFI_CALLXS
  /* Exact owner-only pending cdata __call agreement between recorder sampling
  ** and the interpreter's following VM-side metamethod resolution. */
  const BCIns *pending_cdata_call_pc;
  GCproto *pending_cdata_call_pt;
  uintptr_t pending_cdata_call_target;
  BCReg pending_cdata_call_func;
  uint8_t pending_cdata_call_kind;
#endif
#if LJ_TARGET_ARM64
  LJArm64ChildReturnCert arm64_child_return;
  LJTraceArm64SideParentCert arm64_side_parent;
  struct LJArm64SideAncestor *arm64_side_ancestry;  /* Token-private scratch. */
  MSize arm64_side_ancestry_size;
  uint64_t arm64_trace_generation;  /* Recorder-token-owned serial source. */
#endif
} jit_State;

#if LJ_HASPROFILE
static LJ_AINLINE uint32_t jit_profile_mode_acq(const jit_State *J)
{
  return la_load32_acq(&J->prof_mode);
}

static LJ_AINLINE void jit_profile_mode_rel(jit_State *J, uint32_t mode)
{
  la_store32_rel(&J->prof_mode, mode);
}
#endif

/* J->L is token-private while recording, but dispatch, VM events and GC-side
** probes observe its publication across TGs. Every shared publish/clear and
** cross-TG probe goes through this acquire/release surface. */
static LJ_AINLINE lua_State *jit_owner_l_acq(const jit_State *J)
{
  return (lua_State *)la_loadptr_acq((void *const *)&J->L);
}

static LJ_AINLINE void jit_owner_l_rel(jit_State *J, lua_State *L)
{
  la_storeptr_rel((void **)&J->L, L);
}

static LJ_AINLINE uint32_t jit_flags_acq(const jit_State *J)
{
  return la_load32_acq(&J->flags);
}

static LJ_AINLINE void jit_flags_rel(jit_State *J, uint32_t flags)
{
  la_store32_rel(&J->flags, flags);
}

static LJ_AINLINE void jit_flags_setmask(jit_State *J, uint32_t clear,
					 uint32_t set)
{
  uint32_t old = jit_flags_acq(J);
  for (;;) {
    uint32_t next = (old & ~clear) | set;
    if (la_cas32(&J->flags, &old, next, LA_ACQ_REL, LA_ACQ))
      return;
  }
}

static LJ_AINLINE int32_t jit_param_acq(const jit_State *J, int param)
{
  return (int32_t)la_load32_acq((uint32_t *)&J->param[param]);
}

static LJ_AINLINE void jit_param_rel(jit_State *J, int param, int32_t value)
{
  la_store32_rel((uint32_t *)&J->param[param], (uint32_t)value);
}

static LJ_AINLINE MCodeRetire *mcode_retired_head_acq(const jit_State *J)
{
  return (MCodeRetire *)la_loadptr_acq((void *const *)&J->retiredmcode);
}

static LJ_AINLINE MCodeRetire *mcode_active_head_acq(const jit_State *J)
{
  return (MCodeRetire *)la_loadptr_acq((void *const *)&J->activemcode);
}

static LJ_AINLINE int mcode_active_head_cas(jit_State *J,
					    MCodeRetire **oldp,
					    MCodeRetire *ret)
{
  return la_casptr((void **)&J->activemcode, (void **)oldp, ret,
		   LA_ACQ_REL, LA_ACQ);
}

static LJ_AINLINE MCodeRetire *
mcode_active_head_xchg_acqrel(jit_State *J, MCodeRetire *ret)
{
  return (MCodeRetire *)la_xchgptr_acqrel((void **)&J->activemcode, ret);
}

static LJ_AINLINE int mcode_retired_head_cas(jit_State *J,
					     MCodeRetire **oldp,
					     MCodeRetire *ret)
{
  return la_casptr((void **)&J->retiredmcode, (void **)oldp, ret,
		   LA_ACQ_REL, LA_ACQ);
}

static LJ_AINLINE MCodeRetire *
mcode_retired_head_xchg_acqrel(jit_State *J, MCodeRetire *ret)
{
  return (MCodeRetire *)la_xchgptr_acqrel((void **)&J->retiredmcode, ret);
}

static LJ_AINLINE TraceVec *tracevec_retired_head_acq(const jit_State *J)
{
  return (TraceVec *)la_loadptr_acq((void *const *)&J->retiredtracev);
}

static LJ_AINLINE int tracevec_retired_head_cas(jit_State *J,
						TraceVec **oldp,
						TraceVec *tv)
{
  return la_casptr((void **)&J->retiredtracev, (void **)oldp, tv,
		   LA_ACQ_REL, LA_ACQ);
}

static LJ_AINLINE TraceVec *
tracevec_retired_head_xchg_acqrel(jit_State *J, TraceVec *tv)
{
  return (TraceVec *)la_xchgptr_acqrel((void **)&J->retiredtracev, tv);
}

static LJ_AINLINE GCtrace *trace_retired_head_acq(const jit_State *J)
{
  return (GCtrace *)la_loadptr_acq((void *const *)&J->retiredtraces);
}

static LJ_AINLINE int trace_retired_head_cas(jit_State *J,
					     GCtrace **oldp,
					     GCtrace *T)
{
  return la_casptr((void **)&J->retiredtraces, (void **)oldp, T,
		   LA_ACQ_REL, LA_ACQ);
}

static LJ_AINLINE GCtrace *
trace_retired_head_xchg_acqrel(jit_State *J, GCtrace *T)
{
  return (GCtrace *)la_xchgptr_acqrel((void **)&J->retiredtraces, T);
}

static LJ_AINLINE MSize trace_sizetrace_acq(const jit_State *J)
{
  return (MSize)la_load32_acq(&J->sizetrace);
}

static LJ_AINLINE void trace_sizetrace_rel(jit_State *J, MSize sizetrace)
{
  la_store32_rel(&J->sizetrace, sizetrace);
}

static LJ_AINLINE GCtrace *traceref(jit_State *J, TraceNo n)
{
  TraceVec *tv = tracevec_acq(J);
  if ((n)>0 && tv != NULL && (MSize)(n)<tv->sizetrace)
    return traceref_fromgco(gcref_acq(tv->slot[(n)]));
  return NULL;
}

static LJ_AINLINE GCtrace *traceref_safe(jit_State *J, TraceNo n)
{
  TraceVec *tv = tracevec_acq(J);
  if ((n)>0 && tv != NULL && (MSize)(n)<tv->sizetrace)
    return traceref_fromgco_safe(gcref_acq(tv->slot[(n)]));
  return NULL;
}

#ifdef LUA_USE_ASSERT
#define lj_assertJ(c, ...)	lj_assertG_(J2G(J), (c), __VA_ARGS__)
#else
#define lj_assertJ(c, ...)	((void)J)
#endif
#endif

#endif
