#!/bin/sh
set -eu

root=${LJ_TEST_ROOT:-$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)}

if test "$(uname -s)" != Darwin || test "$(uname -m)" != arm64; then
  echo "arm64_jit_pure_numeric_args_contract SKIP: requires native macOS arm64"
  exit 0
fi

jobs=${JOBS:-${MAKE_JOBS:-$(sysctl -n hw.logicalcpu 2>/dev/null || echo 2)}}
cc=${CC:-clang}
minver=${MACOSX_DEPLOYMENT_TARGET:-13.0}
xcflags='-DLUAJIT_MT_ARM64_BOOTSTRAP -DLUAJIT_MT_ARM64_JIT_EXPERIMENTAL -DLUA_USE_ASSERT -DLJ_TRACE_TEST_HELPERS -DLUAJIT_MCODE_TEST'
pauth_xcflags="$xcflags -DLUAJIT_ENABLE_CET_BR"
archive=$root/src/libluajit.a
fixture_source=$root/tests/arm64/t-arm64-jit-pure-numeric-args.c
backend_source=$root/src/lj_asm_arm64.h
target_source=$root/src/lj_target_arm64.h
lock_dir=$root/src/.lj-test-run.lock
lock_held=0
restore_needed=0
tmpdir=

cleanup() {
  status=$?
  trap - EXIT HUP INT TERM
  if test "$restore_needed" = 1; then
    env MACOSX_DEPLOYMENT_TARGET="$minver" \
      make -C "$root/src" clean TARGET_FLAGS='-arch arm64' \
        XCFLAGS="$xcflags" >/dev/null 2>&1 || status=1
    env MACOSX_DEPLOYMENT_TARGET="$minver" \
      make -C "$root/src" -j"$jobs" TARGET_FLAGS='-arch arm64' \
        XCFLAGS="$xcflags" >/dev/null 2>&1 || status=1
  fi
  if test "$lock_held" = 1; then
    rm -f "$lock_dir/owner"
    rmdir "$lock_dir" 2>/dev/null || true
  fi
  if test -n "$tmpdir"; then
    rm -rf "$tmpdir"
  fi
  exit "$status"
}

trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

acquire_lock() {
  if test "${LJ_TEST_DISABLE_RUN_LOCK:-}" = 1 ||
     test "${LJ_TEST_RUN_LOCK_HELD:-}" = 1; then
    return
  fi
  lock_timeout=${LJ_TEST_RUN_LOCK_TIMEOUT:-900}
  lock_started=$(date +%s)
  lock_announced=0
  while ! mkdir "$lock_dir" 2>/dev/null; do
    lock_now=$(date +%s)
    if test "$lock_timeout" -ge 0 &&
       test $((lock_now-lock_started)) -ge "$lock_timeout"; then
      echo "ARM64 dynamic-args NUM contract lock timed out: $lock_dir" >&2
      if test -f "$lock_dir/owner"; then
        echo "owner:" >&2
        cat "$lock_dir/owner" >&2 || true
      fi
      exit 2
    fi
    if test "$lock_announced" = 0; then
      echo "waiting for Lua test runner lock: $lock_dir" >&2
      lock_announced=1
    fi
    sleep 0.2
  done
  lock_held=1
  {
    printf 'time=%s\n' "$(date -u +%Y-%m-%dT%H:%M:%SZ)"
    printf 'cmd=%s\n' "$0"
  } >"$lock_dir/owner" 2>/dev/null || true
}

require_fixture_sequence() {
  region_start=$1
  region_end=$2
  required=$3
  region=$(
    awk -v start="$region_start" -v finish="$region_end" '
      !copy && index($0, start) { copy=1 }
      copy && index($0, finish) { exit }
      copy { print }
    ' "$fixture_source" | tr '\n\t' '  ' | tr -s ' '
  )
  case "$region" in
    *"$required"*) ;;
    *)
      echo "ARM64 dynamic-args NUM fixture lost scoped proof: $required" >&2
      exit 1
      ;;
  esac
}

test -f "$fixture_source"
for required in \
  'function __arm64_pure_numeric_args(x,limit,step)' \
  'while x<limit do x=x+step end return x end' \
  'function __arm64_pure_numeric_args_inclusive(x,limit,step)' \
  'while x<=limit do x=x+step end return x end' \
  'function __arm64_pure_numeric_args_mul(x,limit,factor)' \
  'while x < limit do x = x * factor end return x end' \
  'function __arm64_pure_numeric_args_mul_inclusive(x,limit,factor)' \
  'while x <= limit do x = x * factor end return x end' \
  'function __arm64_pure_numeric_args_div(x,limit,divisor)' \
  'while x < limit do x = x / divisor end return x end' \
  'function __arm64_pure_numeric_args_div_inclusive(x,limit,divisor)' \
  'while x <= limit do x = x / divisor end return x end' \
  'function __arm64_pure_numeric_args_div_descending' \
  '(x,limit,divisor) while x > limit do x = x / divisor end ' \
  'function __arm64_pure_numeric_args_div_descending_inclusive' \
  '(x,limit,divisor) while x >= limit do x = x / divisor end ' \
  'function __arm64_pure_numeric_args_add_descending(x,limit,step)' \
  'while x>limit do x=x+step end return x end' \
  'function __arm64_pure_numeric_args_add_descending_inclusive' \
  '(x,limit,step) while x>=limit do x=x+step end return x end' \
  'function __arm64_pure_numeric_args_descending(x,limit,step)' \
  'while x>limit do x=x-step end return x end' \
  'function __arm64_pure_numeric_args_descending_inclusive' \
  '(x,limit,step) while x>=limit do x=x-step end return x end' \
  'NUMERIC_ARGS_STRICT, BC_ISGE, 3, 4, BC_ADDVV, IR_ADD,' \
  'IR_GT, IR_LT, A64I_FADDd, 0, CC_HS, CC_LO,' \
  'NUMERIC_ARGS_INCLUSIVE, BC_ISGT, 3, 4, BC_ADDVV, IR_ADD,' \
  'IR_GE, IR_LE, A64I_FADDd, 0, CC_HI, CC_LS,' \
  'NUMERIC_ARGS_STRICT, BC_ISGE, 3, 4, BC_MULVV, IR_MUL,' \
  'IR_GT, IR_LT, A64I_FMULd, 0, CC_HS, CC_LO,' \
  'NUMERIC_ARGS_INCLUSIVE, BC_ISGT, 3, 4, BC_MULVV, IR_MUL,' \
  'IR_GE, IR_LE, A64I_FMULd, 0, CC_HI, CC_LS,' \
  'NUMERIC_ARGS_STRICT, BC_ISGE, 3, 4, BC_DIVVV, IR_DIV,' \
  'IR_GT, IR_LT, A64I_FDIVd, 0, CC_HS, CC_LO,' \
  'NUMERIC_ARGS_INCLUSIVE, BC_ISGT, 3, 4, BC_DIVVV, IR_DIV,' \
  'IR_GE, IR_LE, A64I_FDIVd, 0, CC_HI, CC_LS,' \
  'NUMERIC_ARGS_STRICT, BC_ISGE, 4, 3, BC_DIVVV, IR_DIV,' \
  'IR_LT, IR_GT, A64I_FDIVd, 1, CC_HS, CC_LO,' \
  'NUMERIC_ARGS_INCLUSIVE, BC_ISGT, 4, 3, BC_DIVVV, IR_DIV,' \
  'IR_LE, IR_GE, A64I_FDIVd, 1, CC_HI, CC_LS,' \
  'NUMERIC_ARGS_STRICT, BC_ISGE, 4, 3, BC_ADDVV, IR_ADD,' \
  'IR_LT, IR_GT, A64I_FADDd, 1, CC_HS, CC_LO,' \
  'NUMERIC_ARGS_INCLUSIVE, BC_ISGT, 4, 3, BC_ADDVV, IR_ADD,' \
  'IR_LE, IR_GE, A64I_FADDd, 1, CC_HI, CC_LS,' \
  'NUMERIC_ARGS_STRICT, BC_ISGE, 4, 3, BC_SUBVV, IR_SUB,' \
  'IR_LT, IR_GT, A64I_FSUBd, 1, CC_HS, CC_LO,' \
  'NUMERIC_ARGS_INCLUSIVE, BC_ISGT, 4, 3, BC_SUBVV, IR_SUB,' \
  'IR_LE, IR_GE, A64I_FSUBd, 1, CC_HI, CC_LS,' \
  'pt->framesize == 5 && pt->sizebc == 13 && pt->numparams == 3' \
  'pt->sizeuv == 0 && pt->sizekn == 0 && pt->sizekgc == 0' \
  'pt->flags == PROTO_HAS_RETURN' \
  'pt->flags2 == PROTO2_CELLOPS' \
  'profile->compare_a, profile->compare_d' \
  'bc_op(ins) == profile->recurrence_bc && bc_a(ins) == 3' \
  'assert(pc == proto_bc(pt)+5u);' \
  '#define QNAN_BITS UINT64_C(0x7ff8000000000000)' \
  '#define PINF_BITS UINT64_C(0x7ff0000000000000)' \
  '#define NINF_BITS UINT64_C(0xfff0000000000000)' \
  '#define ZERO_BITS UINT64_C(0x0000000000000000)' \
  '#define NEGZERO_BITS UINT64_C(0x8000000000000000)' \
  '#define ONE_BITS UINT64_C(0x3ff0000000000000)' \
  '#define NEGONE_BITS UINT64_C(0xbff0000000000000)' \
  'static const MSize expected_mapofs[] = { 0, 2, 6, 9, 12 };' \
  'static const uint8_t expected_nslots[] = { 5, 6, 5, 5, 5 };' \
  'static const uint8_t expected_pcpos[] = { 6, 2, 11, 6, 11 };' \
  'static const uint8_t expected_map_slots[] = { 2, 5, 2, 2, 2 };' \
  'assert(trace_nk_acq(T) == REF_TRUE);' \
  'expect_ir(ir, R_X, IR_SLOAD,' \
  'step_kind == NUMERIC_ARGS_X_INT ? IRT_INT : IRT_NUM' \
  'expect_ir(ir, R_STEP, IR_SLOAD,' \
  'step_kind == NUMERIC_ARGS_STEP_INT ? IRT_INT : IRT_NUM' \
  'expect_ir(ir, step_value, IR_CONV, IRT_NUM,' \
  'R_STEP, IRCONV_NUM_INT);' \
  'expect_ir(ir, xpre_ref, profile->recurrence_ir,' \
  'IRT_NUM|IRT_ISPHI, R_X, step_value);' \
  'IRT_NUM|IRT_ISPHI, step_value, R_X);' \
  'expect_ir(ir, limit_source_ref, IR_SLOAD,' \
  'expect_ir(ir, precond_ref, profile->precondition_op,' \
  'expect_ir(ir, loop_ref, IR_LOOP, IRT_NIL|IRT_GUARD, 0, 0);' \
  'expect_ir(ir, xpoll_ref, IR_XPOLL, IRT_NIL|IRT_GUARD, 1, 0);' \
  'expect_ir(ir, xbody_ref, profile->recurrence_ir, IRT_NUM|IRT_ISPHI,' \
  'expect_ir(ir, cond_ref, profile->body_op,' \
  'expect_ir(ir, xphi_ref, IR_PHI, IRT_NUM, xpre_ref, xbody_ref);' \
  'assert(fpr_index(x) == 2);' \
  'assert(fpr_index(step) == 1);' \
  'assert(fpr_index(xpre) == 15);' \
  'assert(fpr_index(limit) == 0);' \
  'assert(xpre == xbody && xpre == xphi);' \
  'assert(step != xphi && limit != xphi && step != limit);' \
  'assert(x != step);' \
  'if ((ins & farith_mask) == profile->recurrence_mcode)' \
  'profile->evolution == NUMERIC_ARGS_SUB_DESCENDING' \
  'assert(right == stepreg);' \
  '(ins & farith_mask) == A64I_FADDd' \
  '(ins & farith_mask) == A64I_FSUBd' \
  '(ins & farith_mask) == A64I_FMULd' \
  '(ins & farith_mask) == A64I_FDIVd' \
  '(ins & farith_mask) != profile->recurrence_mcode' \
  'if (profile->fcmp_limit_first)' \
  'assert(left == limitreg && right == phireg);' \
  'assert(left == phireg && right == limitreg);' \
  'assert(nfarith == 2 && nopposite == 0);' \
  'assert(nscvtf == (step_kind == NUMERIC_ARGS_X_INT ? 2u :' \
  'assert(nfcvtzs == (step_kind == NUMERIC_ARGS_X_INT ? 1u : 0u));' \
  'assert(ncheck == (step_kind == NUMERIC_ARGS_X_INT ? 1u : 0u));' \
  'assert(nfcmp == 2 && npre == 1 && nbody == 1);' \
  'trace_szmcode_acq(T) == 140 && trace_mcloop_acq(T) == 80' \
  'trace_szmcode_acq(T) == 144 && trace_mcloop_acq(T) == 84' \
  'trace_szmcode_acq(T) == 136 && trace_mcloop_acq(T) == 76' \
  'profile->precondition_exit_cc' \
  'profile->body_loop_cc' \
  'POSTADMISSION_PROFILE' \
  'POSTADMISSION_STOPREQ' \
  'POSTADMISSION_QNAN_X' \
  'POSTADMISSION_PINF_X' \
  'POSTADMISSION_NINF_X' \
  'POSTADMISSION_ZERO_X' \
  'POSTADMISSION_NEGZERO_X' \
  'POSTADMISSION_QNAN_LIMIT' \
  'POSTADMISSION_PINF_LIMIT' \
  'POSTADMISSION_NINF_LIMIT' \
  'POSTADMISSION_ZERO_LIMIT' \
  'POSTADMISSION_NEGZERO_LIMIT' \
  'POSTADMISSION_QNAN_STEP' \
  'POSTADMISSION_PINF_STEP' \
  'POSTADMISSION_NINF_STEP' \
  'POSTADMISSION_ZERO_STEP' \
  'POSTADMISSION_NEGZERO_STEP' \
  'POSTADMISSION_ONE_STEP' \
  'POSTADMISSION_NEGONE_STEP' \
  '.stop_after_mutation = 1' \
  'target = &base[0];' \
  'target = &base[1];' \
  'target = &base[2];' \
  'tv_rawstore_rel(target, replacement);' \
  'replacement = ZERO_BITS;' \
  'replacement = NEGZERO_BITS;' \
  'replacement = ONE_BITS;' \
  'replacement = NEGONE_BITS;' \
  'numV(&live) == 0.0 && !signbit(numV(&live))' \
  'numV(&live) == 0.0 && signbit(numV(&live))' \
  'numV(&live) == 1.0' \
  'numV(&live) == -1.0' \
  'isnan(result)' \
  'isinf(result) && result > 0' \
  'isinf(result) && result < 0' \
  'static void test_terminating_mutation_at_exit' \
  'ExitNo expected_exit)' \
  'expect_single_exit(expected_exit);' \
  'MUTATION_NINF' \
  'MUTATION_ZERO' \
  'MUTATION_NEGZERO' \
  'assert(result == 0.0 && !signbit(result));' \
  'assert(result == 0.0 && signbit(result));' \
  'MUTATION_FINITE, 0.75' \
  'MUTATION_FINITE, 19.75' \
  '{ 20.5, 0.25, -0.5, 0.0 },' \
  '{ 0.5, -0.625, -0.375, -0.625 },' \
  '{ 20.25, 0.25, -0.5, 0.25 },' \
  '{ 20.0, 0.25, -0.5, 0.0 },' \
  '{ 20.5, 0.25, -1.0, -0.5 },' \
  '{ 20.5, 1.0, -0.5, 1.0 },' \
  '{ 0.75, 0.5, -0.5, 0.25 }' \
  '{ 0.5, 20.25, 2.0, 32.0 },' \
  '{ 0.625, 5.5, 3.0, 5.625 },' \
  '{ 0.625, 5.625, 3.0, 16.875 },' \
  '{ 0.5, 20.0, 2.0, 32.0 },' \
  '{ 15.0, 20.25, 2.0, 30.0 }' \
  '** or 10 respectively instead of 5.625.' \
  '** lua_pushnumber: a Lua source literal such as 2.0 may be INT-tagged and' \
  '** correctly exercise the separate IR_CONV/type-exit boundary instead.' \
  '** 0.125, or -1.0 respectively instead of -0.625.' \
  '{ 0.375, -0.625, -0.25, -0.875 },' \
  '{ 20.25, 0.25, -0.5, -0.25 },' \
  '{ 20.5, 1.0, -0.5, 0.5 },' \
  '** produces -0.75, 0.125, or -1.125 respectively instead of -0.875.' \
  '{ 0.5, -0.625, 0.375, -0.625 },' \
  '{ 0.375, -0.625, 0.25, -0.875 },' \
  '{ 20.25, 0.25, 0.5, -0.25 },' \
  '** -0.75, 0.125, or -1.125 respectively instead of -0.875.' \
  'profile->reuse.x, profile->reuse.limit, profile->reuse.step,' \
  '1.0, 0.25, equality_body_step, 0, 0, 0) == 0.25' \
  '1.0, 0.25, equality_body_step, 0, 0, 0) == -0.125' \
  '1.0, 0.5, equality_first_step, 0, 0, 0) == 0.5' \
  '1.0, 0.5, equality_first_step, 0, 0, 0) == 0.0' \
  '0.5, 0.5, equality_first_step, 0, 0, 0) == 0.5' \
  '0.5, 0.5, equality_first_step, 0, 0, 0) == 0.0' \
  '0.625, 1.0, 0.375, 0, 0, 0) == 1.375' \
  '1.0, 1.0, 0.375, 0, 0, 0) == 1.375' \
  'expect_native_exit(X_OR_STEP_TYPE_EXIT, X_OR_STEP_TYPE_EXIT);' \
  'expect_native_exit(LIMIT_TYPE_EXIT, LIMIT_TYPE_EXIT);' \
  'expect_native_exit(PRECOND_EXIT, PRECOND_EXIT);' \
  'expect_profile_exit_and_reentry();' \
  'thread interrupted: VM shutdown' \
  'void *saved_cframe = L->cframe;' \
  'assert(L->cframe == saved_cframe);' \
  'assert(trace_nchild_acq(T) == (childno ? 1u : 0u));' \
  'childno = trace_nextside_acq(T);' \
  'function __arm64_fixed_initializer(limit,step) local x=0.5' \
  'function __arm64_fixed_half(limit) local x=0.5' \
  'function __arm64_fixed_initializer_inclusive(limit,step) local x=0.5' \
  'function __arm64_fixed_half_inclusive(limit) local x=0.5' \
  'function __arm64_fixed_initializer_add_descending(limit,step)' \
  'function __arm64_fixed_half_add_descending(limit) local x=20.5' \
  'expect_scalar_trace(L, "__arm64_fixed_initializer_add_descending");' \
  'expect_scalar_trace(L, "__arm64_fixed_half_add_descending");' \
  'function __arm64_fixed_initializer_add_descending_inclusive(limit,step)' \
  'function __arm64_fixed_half_add_descending_inclusive(limit)' \
  'expect_scalar_trace(L, "__arm64_fixed_initializer_add_descending_inclusive");' \
  'expect_scalar_trace(L, "__arm64_fixed_half_add_descending_inclusive");' \
  'function __arm64_fixed_initializer_descending(limit,step) local x=20.5' \
  'function __arm64_fixed_half_descending(limit) local x=20.5' \
  'function __arm64_fixed_initializer_descending_inclusive(limit,step)' \
  'function __arm64_fixed_half_descending_inclusive(limit) local x=20.5' \
  'expect_scalar_trace(L, "__arm64_fixed_initializer_descending_inclusive");' \
  'expect_scalar_trace(L, "__arm64_fixed_half_descending_inclusive");' \
  'function __arm64_args_sub_lt(x,limit,step)' \
  'while x<limit do x=x-step end return x end' \
  'expect_scalar_trace(L, "__arm64_args_sub_lt");' \
  'while limit>=x do x=x+step end return x end' \
  'while x<=limit do x=step+x end return x end' \
  'while x<limit do x=x+step+step end return x end' \
  'while x<=limit do x=x+step+step end return x end' \
  'function __arm64_args_reversed_add_gt_compare(x,limit,step)' \
  'while limit<x do x=x+step end return x end' \
  'expect_scalar_trace(L, "__arm64_args_reversed_add_gt_compare");' \
  'function __arm64_args_reversed_add_gt(x,limit,step)' \
  'while x>limit do x=step+x end return x end' \
  'expect_scalar_trace(L, "__arm64_args_reversed_add_gt");' \
  'function __arm64_args_extra_add_gt(x,limit,step)' \
  'while x>limit do x=x+step+step end return x end' \
  'expect_scalar_trace(L, "__arm64_args_extra_add_gt");' \
  'function __arm64_args_add_gt_mul(x,limit,step)' \
  'expect_scalar_trace(L, "__arm64_args_add_gt_mul");' \
  'function __arm64_args_reversed_add_ge_compare(x,limit,step)' \
  'while limit<=x do x=x+step end return x end' \
  'expect_scalar_trace(L, "__arm64_args_reversed_add_ge_compare");' \
  'function __arm64_args_reversed_add_ge(x,limit,step)' \
  'while x>=limit do x=step+x end return x end' \
  'expect_scalar_trace(L, "__arm64_args_reversed_add_ge");' \
  'function __arm64_args_extra_add_ge(x,limit,step)' \
  'while x>=limit do x=x+step+step end return x end' \
  'expect_scalar_trace(L, "__arm64_args_extra_add_ge");' \
  'function __arm64_args_add_ge_mul(x,limit,step)' \
  'expect_scalar_trace(L, "__arm64_args_add_ge_mul");' \
  'function __arm64_args_sub_le(x,limit,step)' \
  'while x<=limit do x=x-step end return x end' \
  'expect_scalar_trace(L, "__arm64_args_sub_le");' \
  'function __arm64_args_descending_mul(x,limit,step)' \
  'while x>limit do x=x*step end return x end' \
  'function __arm64_args_descending_inclusive_mul(x,limit,step)' \
  'while x>=limit do x=x*step end return x end' \
  'expect_scalar_trace(L, "__arm64_args_descending_inclusive_mul");' \
  'function __arm64_args_reversed_descending_compare(x,limit,step)' \
  'while limit<x do x=x-step end return x end' \
  'function __arm64_args_reversed_descending_inclusive_compare' \
  '(x,limit,step) while limit<=x do x=x-step end return x end' \
  'expect_scalar_trace(L, "__arm64_args_reversed_descending_inclusive_compare");' \
  'function __arm64_args_reversed_sub(x,limit,step)' \
  'while x>limit do x=step-x end return x end' \
  'function __arm64_args_reversed_inclusive_sub(x,limit,step)' \
  'while x>=limit do x=step-x end return x end' \
  'expect_short_loop(L, "__arm64_args_reversed_inclusive_sub");' \
  'function __arm64_args_extra_sub(x,limit,step)' \
  'while x>limit do x=x-step-step end return x end' \
  'function __arm64_args_extra_inclusive_sub(x,limit,step)' \
  'while x>=limit do x=x-step-step end return x end' \
  'expect_scalar_trace(L, "__arm64_args_extra_inclusive_sub");' \
  'test_positive_and_guard_exits(&strict_profile);' \
  'test_positive_and_guard_exits(&inclusive_profile);' \
  'test_positive_and_guard_exits(&mul_profile);' \
  'test_positive_and_guard_exits(&mul_inclusive_profile);' \
  'test_positive_and_guard_exits(&div_profile);' \
  'test_positive_and_guard_exits(&div_inclusive_profile);' \
  'test_positive_and_guard_exits(&div_descending_profile);' \
  'test_positive_and_guard_exits(&div_descending_inclusive_profile);' \
  'test_positive_and_guard_exits(&add_descending_profile);' \
  'test_positive_and_guard_exits(&add_descending_inclusive_profile);' \
  'test_positive_and_guard_exits(&descending_profile);' \
  'test_positive_and_guard_exits(&descending_inclusive_profile);' \
  'test_mul_inclusive_adjacent_admitted();' \
  'test_div_adjacent_admitted();' \
  'run_lua(L, "jit.flush()")' \
  'proto_trace_acq(pt) == 0'; do
  grep -F "$required" "$fixture_source" >/dev/null || {
    echo "ARM64 dynamic-args NUM fixture lost proof: $required" >&2
    exit 1
  }
done

for required in \
  'publisher->request == POSTADMISSION_ZERO_X || publisher->request == POSTADMISSION_NEGZERO_X) { target = &base[0];' \
  'publisher->request == POSTADMISSION_ZERO_LIMIT || publisher->request == POSTADMISSION_NEGZERO_LIMIT) { target = &base[1];' \
  'publisher->request == POSTADMISSION_NEGZERO_X || publisher->request == POSTADMISSION_NEGZERO_LIMIT || publisher->request == POSTADMISSION_NEGZERO_STEP) { replacement = NEGZERO_BITS;' \
  'publisher->request == POSTADMISSION_ZERO_STEP || publisher->request == POSTADMISSION_ZERO_LIMIT || publisher->request == POSTADMISSION_ZERO_X) { replacement = ZERO_BITS;' \
  'publisher->request == POSTADMISSION_NEGONE_STEP) { replacement = NEGONE_BITS;' \
  'else if (replacement == NEGZERO_BITS) assert(numV(&live) == 0.0 && signbit(numV(&live)));' \
  'else if (replacement == NEGONE_BITS) assert(numV(&live) == -1.0);'; do
  require_fixture_sequence \
    'static void *publish_postadmission_request' \
    'static void expect_bc_ad' "$required"
done

require_fixture_sequence \
  'static int numeric_args_is_descending' \
  'static const NumericArgsProfile strict_profile' \
  'return profile->evolution == NUMERIC_ARGS_ADD_DESCENDING || profile->evolution == NUMERIC_ARGS_SUB_DESCENDING || profile->evolution == NUMERIC_ARGS_DIV_DESCENDING;'

for required in \
  'IRRef x_value = numeric_args_x_value_ref(step_kind);' \
  'IRRef step_value = numeric_args_step_value_ref(step_kind);' \
  'IRRef xpre_ref = numeric_args_ref(step_kind, R_X_PRE);' \
  'IRRef limit_ref = numeric_args_ref(step_kind, R_LIMIT);' \
  'IRRef limit_source_ref = step_kind == NUMERIC_ARGS_LIMIT_INT ? R_LIMIT : limit_ref;' \
  'IRRef loop_ref = numeric_args_ref(step_kind, R_LOOP);' \
  'IRRef xpoll_ref = numeric_args_ref(step_kind, R_XPOLL);' \
  'IRRef xcheck_ref = step_kind == NUMERIC_ARGS_X_INT ? numeric_args_x_check_ref(step_kind) : 0;' \
  'IRRef end_ref = numeric_args_end_ref(step_kind);' \
  'assert(trace_nins_acq(T) == end_ref);' \
  'expect_ir(ir, R_X, IR_SLOAD, (uint8_t)((step_kind == NUMERIC_ARGS_X_INT ? IRT_INT : IRT_NUM)| IRT_GUARD), 2, IRSLOAD_TYPECHECK);' \
  'if (step_kind == NUMERIC_ARGS_STEP_INT) expect_ir(ir, step_value, IR_CONV, IRT_NUM, R_STEP, IRCONV_NUM_INT);' \
  'if (step_kind == NUMERIC_ARGS_X_INT) { expect_ir(ir, x_value, IR_CONV, IRT_NUM, R_X, IRCONV_NUM_INT); expect_ir(ir, xpre_ref, profile->recurrence_ir, IRT_NUM|IRT_ISPHI, x_value, step_value);' \
  '} else if (profile->evolution == NUMERIC_ARGS_SUB_DESCENDING || profile->evolution == NUMERIC_ARGS_DIV_ASCENDING || profile->evolution == NUMERIC_ARGS_DIV_DESCENDING) { expect_ir(ir, xpre_ref, profile->recurrence_ir, IRT_NUM|IRT_ISPHI, R_X, step_value);' \
  '} else { expect_ir(ir, xpre_ref, profile->recurrence_ir, IRT_NUM|IRT_ISPHI, step_value, R_X);' \
  'expect_ir(ir, limit_source_ref, IR_SLOAD, (uint8_t)((step_kind == NUMERIC_ARGS_LIMIT_INT ? IRT_INT : IRT_NUM)| IRT_GUARD), 3, IRSLOAD_TYPECHECK);' \
  'if (step_kind == NUMERIC_ARGS_LIMIT_INT) expect_ir(ir, limit_ref, IR_CONV, IRT_NUM, limit_source_ref, IRCONV_NUM_INT);' \
  'expect_ir(ir, loop_ref, IR_LOOP, IRT_NIL|IRT_GUARD, 0, 0); expect_ir(ir, xpoll_ref, IR_XPOLL, IRT_NIL|IRT_GUARD, 1, 0);' \
  'if (step_kind == NUMERIC_ARGS_X_INT) expect_ir(ir, xcheck_ref, IR_CONV, IRT_INT|IRT_GUARD, xpre_ref, IRCONV_INT_NUM|IRCONV_CHECK);' \
  'step = expect_fpr(ir, step_value);' \
  'assert(fpr_index(step) == 1);' \
  'if (step_kind == NUMERIC_ARGS_STEP_INT) assert(expect_gpr(ir, R_STEP) == RID_X1);' \
  'if (step_kind == NUMERIC_ARGS_LIMIT_INT) assert(expect_gpr(ir, limit_source_ref) == RID_X0);' \
  'if (step_kind == NUMERIC_ARGS_X_INT) { assert(expect_gpr(ir, R_X) == RID_X1); assert(expect_gpr(ir, xcheck_ref) == RID_X28);'; do
  require_fixture_sequence \
    'static void expect_ir_shape' \
    'static void expect_snapshot_shape' "$required"
done

for required in \
  'if (profile->evolution == NUMERIC_ARGS_SUB_DESCENDING || profile->evolution == NUMERIC_ARGS_DIV_ASCENDING || profile->evolution == NUMERIC_ARGS_DIV_DESCENDING) { assert(right == stepreg);' \
  '} else if (profile->evolution == NUMERIC_ARGS_MUL_ASCENDING) { if ((step_kind == NUMERIC_ARGS_X_INT && left == xreg && right == stepreg) || (step_kind != NUMERIC_ARGS_X_INT && left == stepreg && right == xreg)) { nfirstarith++; } else { assert(left == phireg && right == stepreg); nbodyarith++; }' \
  '} else { unsigned other; assert((left == stepreg) != (right == stepreg)); other = left == stepreg ? right : left;'; do
  require_fixture_sequence \
    'static void expect_dynamic_fp_mcode' \
    'static void expect_only_args_root' "$required"
done

for required in \
  '} else if (step_kind == NUMERIC_ARGS_STEP_NUM && profile->evolution == NUMERIC_ARGS_MUL_ASCENDING && profile->comparison == NUMERIC_ARGS_INCLUSIVE) { MSize shift = LJ_ABI_BRANCH_TRACK ? 1u : 0u;' \
  'assert(mcode[shift+12u] == UINT32_C(0x1e62082f));' \
  'assert(mcode[shift+18u] == UINT32_C(0x54000488));' \
  'assert(mcode[shift+30u] == UINT32_C(0x1e6109ef));' \
  'assert(mcode[shift+31u] == UINT32_C(0x1e6021e0));' \
  'assert(mcode[shift+32u] == UINT32_C(0x54fffe69));' \
  'assert(mcode[shift+33u] == UINT32_C(0x14000025));'; do
  require_fixture_sequence \
    'static void expect_dynamic_fp_mcode' \
    'static void expect_only_args_root' "$required"
done

for required in \
  '} else if (step_kind == NUMERIC_ARGS_STEP_NUM && profile->evolution == NUMERIC_ARGS_DIV_ASCENDING && profile->comparison == NUMERIC_ARGS_INCLUSIVE) { MSize shift = LJ_ABI_BRANCH_TRACK ? 1u : 0u;' \
  'assert(mcode[shift+12u] == UINT32_C(0x1e61184f));' \
  'assert(mcode[shift+17u] == UINT32_C(0x1e6021e0));' \
  'assert(mcode[shift+18u] == UINT32_C(0x54000488));' \
  'assert(mcode[shift+30u] == UINT32_C(0x1e6119ef));' \
  'assert(mcode[shift+31u] == UINT32_C(0x1e6021e0));' \
  'assert(mcode[shift+32u] == UINT32_C(0x54fffe69));' \
  'assert(mcode[shift+33u] == UINT32_C(0x14000025));'; do
  require_fixture_sequence \
    'static void expect_dynamic_fp_mcode' \
    'static void expect_only_args_root' "$required"
done

for required in \
  '} else if (step_kind == NUMERIC_ARGS_STEP_NUM && profile->evolution == NUMERIC_ARGS_DIV_ASCENDING) { MSize shift = LJ_ABI_BRANCH_TRACK ? 1u : 0u;' \
  'assert(mcode[shift+12u] == UINT32_C(0x1e61184f));' \
  'assert(mcode[shift+17u] == UINT32_C(0x1e6021e0));' \
  'assert(mcode[shift+18u] == UINT32_C(0x54000482));' \
  'assert(mcode[shift+30u] == UINT32_C(0x1e6119ef));' \
  'assert(mcode[shift+31u] == UINT32_C(0x1e6021e0));' \
  'assert(mcode[shift+32u] == UINT32_C(0x54fffe63));' \
  'assert(mcode[shift+33u] == UINT32_C(0x14000025));'; do
  require_fixture_sequence \
    'static void expect_dynamic_fp_mcode' \
    'static void expect_only_args_root' "$required"
done

for required in \
  '} else if (step_kind == NUMERIC_ARGS_STEP_NUM && profile->evolution == NUMERIC_ARGS_DIV_DESCENDING && profile->comparison == NUMERIC_ARGS_INCLUSIVE) { MSize shift = LJ_ABI_BRANCH_TRACK ? 1u : 0u;' \
  'assert(mcode[shift+12u] == UINT32_C(0x1e61184f));' \
  'assert(mcode[shift+17u] == UINT32_C(0x1e6f2000));' \
  'assert(mcode[shift+18u] == UINT32_C(0x54000488));' \
  'assert(mcode[shift+30u] == UINT32_C(0x1e6119ef));' \
  'assert(mcode[shift+31u] == UINT32_C(0x1e6f2000));' \
  'assert(mcode[shift+32u] == UINT32_C(0x54fffe69));' \
  'assert(mcode[shift+33u] == UINT32_C(0x14000025));'; do
  require_fixture_sequence \
    'static void expect_dynamic_fp_mcode' \
    'static void expect_only_args_root' "$required"
done

for required in \
  '} else if (step_kind == NUMERIC_ARGS_STEP_NUM && profile->evolution == NUMERIC_ARGS_DIV_DESCENDING) { MSize shift = LJ_ABI_BRANCH_TRACK ? 1u : 0u;' \
  'assert(mcode[shift+12u] == UINT32_C(0x1e61184f));' \
  'assert(mcode[shift+17u] == UINT32_C(0x1e6f2000));' \
  'assert(mcode[shift+18u] == UINT32_C(0x54000482));' \
  'assert(mcode[shift+30u] == UINT32_C(0x1e6119ef));' \
  'assert(mcode[shift+31u] == UINT32_C(0x1e6f2000));' \
  'assert(mcode[shift+32u] == UINT32_C(0x54fffe63));' \
  'assert(mcode[shift+33u] == UINT32_C(0x14000025));'; do
  require_fixture_sequence \
    'static void expect_dynamic_fp_mcode' \
    'static void expect_only_args_root' "$required"
done

# The three INT-invariant modes insert widening/check nodes at their exact
# recorder positions. NUM mode remains the unshifted compatibility default.
for required in \
  'NUMERIC_ARGS_STEP_NUM, NUMERIC_ARGS_STEP_INT, NUMERIC_ARGS_LIMIT_INT, NUMERIC_ARGS_X_INT' \
  'NUMERIC_ARGS_SUB_DESCENDING, NUMERIC_ARGS_EVOLUTION_MAX' \
  'step_kind == NUMERIC_ARGS_STEP_INT && num_ref >= R_X_PRE' \
  'step_kind == NUMERIC_ARGS_LIMIT_INT && num_ref >= R_LIMIT' \
  'if (step_kind == NUMERIC_ARGS_X_INT) shift = (IRRef)((num_ref >= R_X_PRE) + (num_ref >= R_X_BODY));' \
  'return step_kind == NUMERIC_ARGS_X_INT ? numeric_args_ref(step_kind, R_X_PRE)-1u : R_X;' \
  'assert(step_kind == NUMERIC_ARGS_X_INT);' \
  'return numeric_args_ref(step_kind, R_X_BODY)-1u;' \
  'return step_kind == NUMERIC_ARGS_STEP_INT ? R_STEP+1u : R_STEP;' \
  'return numeric_args_ref(step_kind, R_END);' \
  'if (step_kind == NUMERIC_ARGS_LIMIT_INT && num_ref == R_LIMIT) return R_LIMIT;'; do
  require_fixture_sequence \
    'typedef enum NumericArgsStepKind' \
    'static const NumericArgsProfile strict_profile' "$required"
done
require_fixture_sequence \
  'static void expect_only_args_root_kind' \
  'static void expect_native_exit' \
  'expect_only_args_root_kind(L, pt, profile, NUMERIC_ARGS_STEP_NUM);'

for required in \
  'assert(ins.r >= RID_MIN_GPR && ins.r < RID_MAX_GPR);' \
  'assert(rset_test(RSET_GPR, ins.r));' \
  'assert(!ra_hasspill(ins.s));'; do
  require_fixture_sequence \
    'static Reg expect_gpr' \
    'static unsigned fpr_index' "$required"
done

for required in \
  'IRRef x_value = numeric_args_x_value_ref(step_kind);' \
  'unsigned xintreg = step_kind == NUMERIC_ARGS_X_INT ? (unsigned)(expect_gpr(ir, R_X)-RID_MIN_GPR) : 0;' \
  'IRRef step_value = numeric_args_step_value_ref(step_kind);' \
  'unsigned stepintreg = step_kind == NUMERIC_ARGS_STEP_INT ? (unsigned)(expect_gpr(ir, R_STEP)-RID_MIN_GPR) : 0;' \
  'unsigned limitintreg = step_kind == NUMERIC_ARGS_LIMIT_INT ? (unsigned)(expect_gpr(ir, limit_source_ref)-RID_MIN_GPR) : 0;' \
  'IRRef xcheck_ref = step_kind == NUMERIC_ARGS_X_INT ? numeric_args_x_check_ref(step_kind) : 0;' \
  'unsigned xcheckreg = step_kind == NUMERIC_ARGS_X_INT ? (unsigned)(expect_gpr(ir, xcheck_ref)-RID_MIN_GPR) : 0;' \
  'if ((ins & fcvt_mask) == A64I_FCVT_F64_S32) {' \
  'if (step_kind == NUMERIC_ARGS_X_INT) { unsigned dest = ins & 31u; unsigned source = (ins >> 5) & 31u;' \
  'if (dest == xreg) { assert(source == xintreg); assert(ins == UINT32_C(0x1e620022)); assert(i < trace_mcloop_acq(T)/sizeof(MCode));' \
  '} else { assert(dest == 31u && source == xcheckreg); assert(i >= trace_mcloop_acq(T)/sizeof(MCode));' \
  'assert((ins & 31u) == stepreg);' \
  'assert(((ins >> 5) & 31u) == stepintreg);' \
  'assert(ins == UINT32_C(0x1e620021));' \
  'assert((ins & 31u) == limitreg);' \
  'assert(((ins >> 5) & 31u) == limitintreg);' \
  'assert(ins == UINT32_C(0x1e620000));' \
  'assert(i < trace_mcloop_acq(T)/sizeof(MCode));' \
  'nscvtf++;' \
  'if ((ins & fcvt_mask) == A64I_FCVT_S32_F64) { assert(step_kind == NUMERIC_ARGS_X_INT); assert((ins & 31u) == xcheckreg); assert(((ins >> 5) & 31u) == phireg); assert(i >= trace_mcloop_acq(T)/sizeof(MCode)); nfcvtzs++;' \
  'if (step_kind == NUMERIC_ARGS_X_INT && left == 31u && right == phireg) {' \
  'assert((branch & 15u) == CC_NE && target == checktarget); ncheck++; continue;' \
  'assert(nscvtf == (step_kind == NUMERIC_ARGS_X_INT ? 2u : step_kind == NUMERIC_ARGS_STEP_NUM ? 0u : 1u));' \
  'assert(nfcvtzs == (step_kind == NUMERIC_ARGS_X_INT ? 1u : 0u));' \
  'assert(ncheck == (step_kind == NUMERIC_ARGS_X_INT ? 1u : 0u));'; do
  require_fixture_sequence \
    'static void expect_dynamic_fp_mcode' \
    'static void expect_only_args_root_kind' "$required"
done

for required in \
  'return UINT32_C(0x1e62082f);' \
  'return UINT32_C(0x1e61184f);' \
  'return UINT32_C(0x1e61384f);' \
  'return UINT32_C(0x1e62282f);'; do
  require_fixture_sequence \
    'static uint32_t numeric_args_int_first_word' \
    'static uint32_t numeric_args_int_body_word' "$required"
done
for required in \
  'return UINT32_C(0x1e6109ef);' \
  'return UINT32_C(0x1e6119ef);' \
  'return UINT32_C(0x1e6139ef);' \
  'return UINT32_C(0x1e6129ef);'; do
  require_fixture_sequence \
    'static uint32_t numeric_args_int_body_word' \
    'static void expect_dynamic_fp_mcode' "$required"
done

for required in \
  'return UINT32_C(0x1e61084f);' \
  'return UINT32_C(0x1e61184f);' \
  'return UINT32_C(0x1e61384f);' \
  'return UINT32_C(0x1e61284f);'; do
  require_fixture_sequence \
    'static uint32_t numeric_args_int_x_first_word' \
    'static void expect_dynamic_fp_mcode' "$required"
done

for required in \
  'if (step_kind == NUMERIC_ARGS_X_INT) { MSize shift = LJ_ABI_BRANCH_TRACK ? 1u : 0u;' \
  'UINT32_C(0x54000508) : UINT32_C(0x54000502);' \
  'UINT32_C(0x54fffde9) : UINT32_C(0x54fffde3);' \
  'assert(nword > shift+38u);' \
  'assert(mcode[shift+12u] == UINT32_C(0x1e620022));' \
  'assert(mcode[shift+13u] == numeric_args_int_x_first_word(profile));' \
  'assert(mcode[shift+18u] == fcmp);' \
  'assert(mcode[shift+19u] == prebranch);' \
  'assert(mcode[shift+31u] == UINT32_C(0x1e7801fc));' \
  'assert(mcode[shift+32u] == UINT32_C(0x1e62039f));' \
  'assert(mcode[shift+33u] == UINT32_C(0x1e6f23e0));' \
  'assert(mcode[shift+34u] == UINT32_C(0x54000421));' \
  'assert(mcode[shift+35u] == numeric_args_int_body_word(profile));' \
  'assert(mcode[shift+36u] == fcmp);' \
  'assert(mcode[shift+37u] == bodybranch);' \
  'assert(mcode[shift+38u] == UINT32_C(0x14000025));'; do
  require_fixture_sequence \
    'static void expect_dynamic_fp_mcode' \
    'static void expect_only_args_root_kind' "$required"
done

for required in \
  '} else if (step_kind == NUMERIC_ARGS_LIMIT_INT) { MSize shift = LJ_ABI_BRANCH_TRACK ? 1u : 0u;' \
  'assert(profile == &strict_profile);' \
  'assert((shift+17u)*sizeof(MCode) == (LJ_ABI_BRANCH_TRACK ? 72u : 68u));' \
  'assert(mcode[shift+12u] == UINT32_C(0x1e62282f));' \
  'assert(mcode[shift+13u] == UINT32_C(0xf9400660));' \
  'assert(mcode[shift+14u] == UINT32_C(0xeb40803f));' \
  'assert(mcode[shift+15u] == UINT32_C(0x54000401));' \
  'assert(mcode[shift+16u] == UINT32_C(0x2a0003e0));' \
  'assert(mcode[shift+17u] == UINT32_C(0x1e620000));' \
  'assert(mcode[shift+18u] == UINT32_C(0x1e6021e0));' \
  'assert(mcode[shift+19u] == UINT32_C(0x54000482));' \
  'assert(mcode[shift+31u] == UINT32_C(0x1e6129ef));' \
  'assert(mcode[shift+32u] == UINT32_C(0x1e6021e0));' \
  'assert(mcode[shift+33u] == UINT32_C(0x54fffe63));' \
  'assert(mcode[shift+34u] == UINT32_C(0x14000025));'; do
  require_fixture_sequence \
    'static void expect_dynamic_fp_mcode' \
    'static void expect_only_args_root_kind' "$required"
done

for required in \
  '} else if (step_kind == NUMERIC_ARGS_STEP_INT) { MSize shift = LJ_ABI_BRANCH_TRACK ? 1u : 0u;' \
  'UINT32_C(0x1e6f2000) : UINT32_C(0x1e6021e0);' \
  'UINT32_C(0x54000488) : UINT32_C(0x54000482);' \
  'UINT32_C(0x54fffe69) : UINT32_C(0x54fffe63);' \
  'assert(mcode[shift+12u] == UINT32_C(0x1e620021));' \
  'assert(mcode[shift+13u] == numeric_args_int_first_word(profile));' \
  'assert(mcode[shift+18u] == fcmp);' \
  'assert(mcode[shift+19u] == prebranch);' \
  'assert(mcode[shift+31u] == numeric_args_int_body_word(profile));' \
  'assert(mcode[shift+32u] == fcmp);' \
  'assert(mcode[shift+33u] == bodybranch);' \
  'assert(mcode[shift+34u] == UINT32_C(0x14000025));'; do
  require_fixture_sequence \
    'static void expect_dynamic_fp_mcode' \
    'static void expect_only_args_root_kind' "$required"
done

for required in \
  'step_kind == NUMERIC_ARGS_LIMIT_INT || step_kind == NUMERIC_ARGS_X_INT);' \
  'if (step_kind == NUMERIC_ARGS_X_INT) { assert(trace_szmcode_acq(T) == 160 && trace_mcloop_acq(T) == 84);' \
  '} else if (step_kind == NUMERIC_ARGS_STEP_NUM) { assert(trace_szmcode_acq(T) == 140 && trace_mcloop_acq(T) == 80);' \
  'if (step_kind == NUMERIC_ARGS_X_INT) { assert(trace_szmcode_acq(T) == 156 && trace_mcloop_acq(T) == 80);' \
  '} else if (step_kind == NUMERIC_ARGS_STEP_NUM) { assert(trace_szmcode_acq(T) == 136 && trace_mcloop_acq(T) == 76);'; do
  require_fixture_sequence \
    'static void expect_only_args_root_kind' \
    'static void expect_native_exit' "$required"
done

for required in \
  'numeric_args_snapshot_ref(step_kind, expected_snaprefs[snapno])' \
  'numeric_args_ref(step_kind, expected_map_refs[tuple])' \
  'numeric_args_ref(step_kind, R_X_PHI)' \
  'value.t.irt == (IRT_NUM|IRT_ISPHI)'; do
  require_fixture_sequence \
    'static void expect_snapshot_shape' \
    'static int32_t sign_extend_branch' "$required"
done

# Strict/inclusive pairs deliberately share one INT dataset per recurrence
# family. This prevents a second twelve-profile table from masking drift.
for required in \
  'static const NumericArgsIntModeData int_mode_data[ NUMERIC_ARGS_EVOLUTION_MAX] = {' \
  '[NUMERIC_ARGS_ADD_ASCENDING] = { { 0.5, 20.25, 2.0, 20.5 }, { 0.625, 5.5, 4.0, 8.625 }, 8.5, 20.625, 6.625,' \
  '[NUMERIC_ARGS_MUL_ASCENDING] = { { 0.5, 20.25, 2.0, 32.0 }, { 0.625, 5.5, 3.0, 5.625 }, 13.5, 50.625, 10.0,' \
  '[NUMERIC_ARGS_DIV_ASCENDING] = { { -20.5, -0.25, 2.0, -0.16015625 }, { -18.5, -0.75, 4.0, -0.2890625 }, -0.3203125, -0.072265625, -0.578125,' \
  '[NUMERIC_ARGS_DIV_DESCENDING] = { { 20.5, 0.25, 2.0, 0.16015625 }, { 18.5, 0.75, 4.0, 0.2890625 }, 0.3203125, 0.072265625, 0.578125,' \
  '[NUMERIC_ARGS_ADD_DESCENDING] = { { 20.5, 0.25, -2.0, -1.5 }, { 5.5, -2.25, -6.0, -6.5 }, -3.5, -0.5, -2.5,' \
  '[NUMERIC_ARGS_SUB_DESCENDING] = { { 20.5, 0.25, 2.0, -1.5 }, { 5.5, -2.25, 6.0, -6.5 }, -3.5, -0.5, -2.5,' \
  'assert((unsigned)profile->evolution < NUMERIC_ARGS_EVOLUTION_MAX);' \
  'return &int_mode_data[profile->evolution];'; do
  require_fixture_sequence \
    'typedef struct NumericArgsIntModeData' \
    '#define QNAN_BITS' "$required"
done

# The exact ADD_LT INT-limit mode is a separate dataset. Its binary-fraction
# rows prove reuse, three one-at-a-time substitutions, equality, precondition,
# type exits and the lifecycle without changing the 24 existing modes.
for required in \
  'typedef struct NumericArgsIntLimitModeData {' \
  'NumericArgsCall equality_body;' \
  'NumericArgsCall equality_first;' \
  'NumericArgsCall equality_initial;' \
  'NumericArgsCall numeric_limit;' \
  'static const NumericArgsIntLimitModeData int_limit_mode_data = {' \
  '{ 0.5, 20.0, 0.5, 20.0 },' \
  '{ 0.25, 2.0, 0.375, 2.125 },' \
  '{ 0.25, 20.0, 0.25, 20.0 },' \
  '2.0, 20.125, 2.25,' \
  '{ 0.5, 2.0, 0.5, 2.0 },' \
  '{ 0.5, 1.0, 0.5, 1.0 },' \
  '{ 1.0, 1.0, 0.5, 1.0 },' \
  '{ 0.75, 1.0, 0.5, 1.25 },' \
  '{ 0.0, 4.0, 0.5, 4.0 },' \
  '{ 0.5, 4.0, 0.5, 4.0 },' \
  '{ 0.5, 4.0, 1.0, 4.5 }'; do
  require_fixture_sequence \
    'typedef struct NumericArgsIntLimitModeData' \
    'static const NumericArgsIntModeData *numeric_args_int_data' "$required"
done

# Strict/inclusive pairs share one INT-X dataset per recurrence family. Pin
# every row, including the two checked-conversion failures and mixed-tag exits.
for required in \
  'typedef struct NumericArgsIntXModeData {' \
  'NumericArgsCall record;' \
  'NumericArgsCall reuse;' \
  'lua_Number substitute_x_result;' \
  'lua_Number substitute_limit_result;' \
  'lua_Number substitute_step_result;' \
  'NumericArgsCall lifecycle;' \
  'NumericArgsCall fractional;' \
  'NumericArgsCall out_of_range;' \
  'NumericArgsCall integer_limit;' \
  'NumericArgsCall integer_step;' \
  'NumericArgsCall precondition;' \
  'static const NumericArgsIntXModeData int_x_mode_data[ NUMERIC_ARGS_EVOLUTION_MAX] = {' \
  '[NUMERIC_ARGS_ADD_ASCENDING] = { { 1.0, 20.25, 2.0, 21.0 }, { 2.0, 11.25, 3.0, 14.0 }, 13.0, 23.0, 12.0, { 1.0, 3.5, 2.0, 5.0 }, { 1.0, 1.75, 0.5, 2.0 }, { INT32_MAX, 2147483648.5, 1.0, 2147483649.0 }, { 2.0, 10.0, 3.0, 11.0 }, { 1.0, 20.25, 2.0, 21.0 }, { 1.0, 2.5, 2.0, 3.0 }' \
  '[NUMERIC_ARGS_MUL_ASCENDING] = { { 1.0, 20.25, 2.0, 32.0 }, { 2.0, 60.25, 3.0, 162.0 }, 81.0, 54.0, 64.0, { 1.0, 3.25, 2.0, 4.0 }, { 1.0, 2.0, 1.5, 2.25 }, { INT32_MAX, 4294967294.5, 2.0, 8589934588.0 }, { 2.0, 20.0, 3.0, 54.0 }, { 1.0, 20.25, 2.0, 32.0 }, { 1.0, 1.5, 2.0, 2.0 }' \
  '[NUMERIC_ARGS_DIV_ASCENDING] = { { 1.0, 20.25, 0.5, 32.0 }, { 2.0, 60.25, 0.25, 128.0 }, 64.0, 32.0, 64.0, { 1.0, 3.25, 0.5, 4.0 }, { -3.0, -1.25, 2.0, -0.75 }, { INT32_MAX, 4294967294.5, 0.5, 8589934588.0 }, { 2.0, 20.0, 0.5, 32.0 }, { -32.0, -1.5, 2.0, -1.0 }, { 1.0, 1.5, 0.5, 2.0 }' \
  '[NUMERIC_ARGS_DIV_DESCENDING] = { { 96.0, 2.25, 2.0, 1.5 }, { 256.0, 10.25, 4.0, 4.0 }, 6.0, 1.0, 8.0, { 8.0, 3.25, 2.0, 2.0 }, { 3.0, 1.25, 2.0, 0.75 }, { INT32_MIN, -4294967296.5, 0.5, -8589934592.0 }, { 64.0, 3.0, 2.0, 2.0 }, { 32.0, 1.5, 2.0, 1.0 }, { 4.0, 2.5, 2.0, 2.0 }' \
  '[NUMERIC_ARGS_ADD_DESCENDING] = { { 20.0, 0.25, -2.0, 0.0 }, { 31.0, 4.25, -3.0, 4.0 }, 2.0, -2.0, 3.0, { 5.0, 2.25, -2.0, 1.0 }, { 3.0, 2.25, -0.5, 2.0 }, { INT32_MIN, -2147483649.5, -1.0, -2147483650.0 }, { 20.0, 4.0, -3.0, 2.0 }, { 20.0, 0.25, -2.0, 0.0 }, { 4.0, 2.5, -2.0, 2.0 }' \
  '[NUMERIC_ARGS_SUB_DESCENDING] = { { 20.0, 0.25, 2.0, 0.0 }, { 31.0, 4.25, 3.0, 4.0 }, 2.0, -2.0, 3.0, { 5.0, 2.25, 2.0, 1.0 }, { 3.0, 2.25, 0.5, 2.0 }, { INT32_MIN, -2147483649.5, 1.0, -2147483650.0 }, { 20.0, 4.0, 3.0, 2.0 }, { 20.0, 0.25, 2.0, 0.0 }, { 4.0, 2.5, 2.0, 2.0 }' \
  'return &int_x_mode_data[profile->evolution];'; do
  require_fixture_sequence \
    'typedef struct NumericArgsIntXModeData' \
    '#define QNAN_BITS' "$required"
done

# Keep every newly admitted profile's exact bytecode/IR/machine-code
# certificate and all value-sensitive rows together. Global token checks would
# allow fields from unrelated profiles to satisfy this proof accidentally.
for required in \
  '"__arm64_pure_numeric_args_mul", NUMERIC_ARGS_MUL_ASCENDING,' \
  'NUMERIC_ARGS_STRICT, BC_ISGE, 3, 4, BC_MULVV, IR_MUL, IR_GT, IR_LT, A64I_FMULd, 0, CC_HS, CC_LO,' \
  '{ 0.5, 20.25, 2.0, 32.0 }, { 0.625, 5.5, 3.0, 5.625 }, { 0.5, 20.25, 2.0, 32.0 }, { 0.5, 20.25, 2.0, 0.0 }, { 1.0, 20.25, 2.0, 32.0 }, { 0.5, 20.25, 2.0, 32.0 }, { 0.5, 20.0, 2.0, 32.0 }, { 15.0, 20.25, 2.0, 30.0 }'; do
  require_fixture_sequence \
    'static const NumericArgsProfile mul_profile = {' \
    'static const NumericArgsProfile mul_inclusive_profile = {' \
    "$required"
done

for required in \
  '"__arm64_pure_numeric_args_mul_inclusive", NUMERIC_ARGS_MUL_ASCENDING,' \
  'NUMERIC_ARGS_INCLUSIVE, BC_ISGT, 3, 4, BC_MULVV, IR_MUL, IR_GE, IR_LE, A64I_FMULd, 0, CC_HI, CC_LS,' \
  '{ 0.5, 20.25, 2.0, 32.0 }, { 0.625, 5.625, 3.0, 16.875 }, { 0.5, 20.25, 2.0, 32.0 }, { 0.5, 20.25, 2.0, 0.0 }, { 1.0, 20.25, 2.0, 32.0 }, { 0.5, 20.25, 2.0, 32.0 }, { 0.5, 20.0, 2.0, 32.0 }, { 15.0, 20.25, 2.0, 30.0 }'; do
  require_fixture_sequence \
    'static const NumericArgsProfile mul_inclusive_profile = {' \
    'static const NumericArgsProfile div_profile = {' \
    "$required"
done

for required in \
  '"__arm64_pure_numeric_args_div", NUMERIC_ARGS_DIV_ASCENDING,' \
  'NUMERIC_ARGS_STRICT, BC_ISGE, 3, 4, BC_DIVVV, IR_DIV, IR_GT, IR_LT, A64I_FDIVd, 0, CC_HS, CC_LO,' \
  '{ 0.5, 20.25, 0.5, 32.0 }, { 0.625, 4.5, 0.25, 10.0 }, { 0.5, 20.25, 0.5, 32.0 }, { 0.5, 20.25, 0.5, 0.0 }, { 1.0, 20.25, 0.5, 32.0 }, { 0.5, 20.25, 0.0, INFINITY }, { 0.5, 20.0, 0.5, 32.0 }, { 15.0, 20.25, 0.5, 30.0 }'; do
  require_fixture_sequence \
    'static const NumericArgsProfile div_profile = {' \
    'static const NumericArgsProfile div_inclusive_profile = {' \
    "$required"
done

for required in \
  '"__arm64_pure_numeric_args_div_inclusive", NUMERIC_ARGS_DIV_ASCENDING,' \
  'NUMERIC_ARGS_INCLUSIVE, BC_ISGT, 3, 4, BC_DIVVV, IR_DIV, IR_GE, IR_LE, A64I_FDIVd, 0, CC_HI, CC_LS,' \
  '{ 0.5, 20.25, 0.5, 32.0 }, { 0.625, 4.5, 0.25, 10.0 }, { 0.5, 20.25, 0.5, 32.0 }, { 0.5, 20.25, 0.5, 0.0 }, { 1.0, 20.25, 0.5, 32.0 }, { 0.5, 20.25, 0.0, INFINITY }, { 0.5, 20.0, 0.5, 32.0 }, { 15.0, 20.25, 0.5, 30.0 }'; do
  require_fixture_sequence \
    'static const NumericArgsProfile div_inclusive_profile = {' \
    'static const NumericArgsProfile div_descending_profile = {' \
    "$required"
done

for required in \
  '"__arm64_pure_numeric_args_div_descending", NUMERIC_ARGS_DIV_DESCENDING,' \
  'NUMERIC_ARGS_STRICT, BC_ISGE, 4, 3, BC_DIVVV, IR_DIV, IR_LT, IR_GT, A64I_FDIVd, 1, CC_HS, CC_LO,' \
  '{ 20.5, 0.25, 2.0, 0.16015625 }, { 18.5, 0.75, 4.0, 0.2890625 }, { 20.5, 0.25, 2.0, 0.16015625 }, { 20.5, 0.25, 2.0, 0.0 }, { 20.0, 0.25, 2.0, 0.15625 }, { 20.5, 0.25, 2.0, 0.16015625 }, { 20.5, 1.0, 2.0, 0.640625 }, { 0.75, 0.5, 2.0, 0.375 }'; do
  require_fixture_sequence \
    'static const NumericArgsProfile div_descending_profile = {' \
    'static const NumericArgsProfile div_descending_inclusive_profile = {' \
    "$required"
done

for required in \
  '"__arm64_pure_numeric_args_div_descending_inclusive", NUMERIC_ARGS_DIV_DESCENDING,' \
  'NUMERIC_ARGS_INCLUSIVE, BC_ISGT, 4, 3, BC_DIVVV, IR_DIV, IR_LE, IR_GE, A64I_FDIVd, 1, CC_HI, CC_LS,' \
  '{ 20.5, 0.25, 2.0, 0.16015625 }, { 18.5, 0.75, 4.0, 0.2890625 }, { 20.5, 0.25, 2.0, 0.16015625 }, { 20.5, 0.25, 2.0, 0.0 }, { 20.0, 0.25, 2.0, 0.15625 }, { 20.5, 0.25, 2.0, 0.16015625 }, { 20.5, 1.0, 2.0, 0.640625 }, { 0.75, 0.5, 2.0, 0.375 }'; do
  require_fixture_sequence \
    'static const NumericArgsProfile div_descending_inclusive_profile = {' \
    'static const NumericArgsProfile add_descending_profile = {' \
    "$required"
done

for required in \
  '"__arm64_pure_numeric_args_add_descending", NUMERIC_ARGS_ADD_DESCENDING,' \
  'NUMERIC_ARGS_STRICT, BC_ISGE, 4, 3, BC_ADDVV, IR_ADD, IR_LT, IR_GT, A64I_FADDd, 1, CC_HS, CC_LO,' \
  '{ 20.5, 0.25, -0.5, 0.0 }, { 0.5, -0.625, -0.375, -0.625 }, { 20.5, 0.25, -0.5, 0.0 }, { 20.25, 0.25, -0.5, 0.25 }, { 20.0, 0.25, -0.5, 0.0 }, { 20.5, 0.25, -1.0, -0.5 }, { 20.5, 1.0, -0.5, 1.0 }, { 0.75, 0.5, -0.5, 0.25 }'; do
  require_fixture_sequence \
    'static const NumericArgsProfile add_descending_profile = {' \
    'static const NumericArgsProfile add_descending_inclusive_profile = {' \
    "$required"
done

for required in \
  '"__arm64_pure_numeric_args_add_descending_inclusive", NUMERIC_ARGS_ADD_DESCENDING,' \
  'NUMERIC_ARGS_INCLUSIVE, BC_ISGT, 4, 3, BC_ADDVV, IR_ADD, IR_LE, IR_GE, A64I_FADDd, 1, CC_HI, CC_LS,' \
  '{ 20.5, 0.25, -0.5, 0.0 }, { 0.375, -0.625, -0.25, -0.875 }, { 20.5, 0.25, -0.5, 0.0 }, { 20.25, 0.25, -0.5, -0.25 }, { 20.0, 0.25, -0.5, 0.0 }, { 20.5, 0.25, -1.0, -0.5 }, { 20.5, 1.0, -0.5, 0.5 }, { 0.75, 0.5, -0.5, 0.25 }'; do
  require_fixture_sequence \
    'static const NumericArgsProfile add_descending_inclusive_profile = {' \
    'static const NumericArgsProfile descending_profile = {' "$required"
done

for required in \
  'if (profile->evolution == NUMERIC_ARGS_DIV_DESCENDING && profile->comparison == NUMERIC_ARGS_INCLUSIVE) { run_lua(L,' \
  '"function __arm64_pure_numeric_args_div_descending_inclusive" "(x,limit,divisor) while x >= limit do x = x / divisor end " "return x end");' \
  '} else if (profile->evolution == NUMERIC_ARGS_DIV_DESCENDING) { run_lua(L,' \
  '"function __arm64_pure_numeric_args_div_descending" "(x,limit,divisor) while x > limit do x = x / divisor end " "return x end");' \
  'if (profile->evolution == NUMERIC_ARGS_DIV_ASCENDING && profile->comparison == NUMERIC_ARGS_INCLUSIVE) { run_lua(L,' \
  '"function __arm64_pure_numeric_args_div_inclusive(x,limit,divisor) " "while x <= limit do x = x / divisor end return x end");' \
  '} else if (profile->evolution == NUMERIC_ARGS_DIV_ASCENDING) { run_lua(L,' \
  '"function __arm64_pure_numeric_args_div(x,limit,divisor) " "while x < limit do x = x / divisor end return x end");' \
  'if (profile->evolution == NUMERIC_ARGS_MUL_ASCENDING && profile->comparison == NUMERIC_ARGS_INCLUSIVE) { run_lua(L,' \
  '"function __arm64_pure_numeric_args_mul_inclusive(x,limit,factor) " "while x <= limit do x = x * factor end return x end");' \
  '} else if (profile->evolution == NUMERIC_ARGS_MUL_ASCENDING) { run_lua(L,' \
  '"function __arm64_pure_numeric_args_mul(x,limit,factor) " "while x < limit do x = x * factor end return x end");' \
  'if (profile->evolution == NUMERIC_ARGS_ADD_DESCENDING && profile->comparison == NUMERIC_ARGS_INCLUSIVE) { run_lua(L,' \
  '"function __arm64_pure_numeric_args_add_descending_inclusive" "(x,limit,step) while x>=limit do x=x+step end return x end");' \
  'if (profile->evolution == NUMERIC_ARGS_ADD_DESCENDING) { run_lua(L,' \
  '"function __arm64_pure_numeric_args_add_descending(x,limit,step) " "while x>limit do x=x+step end return x end");'; do
  require_fixture_sequence \
    'static void test_positive_and_guard_exits' \
    'assert(call_triple(L, profile->name,' "$required"
done

for required in \
  'assert(call_triple(L, profile->name, profile->reuse.x, profile->reuse.limit, profile->reuse.step, 0, 0, 0) == profile->reuse.result); expect_single_exit(FINAL_EXIT);' \
  'if (profile->evolution == NUMERIC_ARGS_DIV_DESCENDING) {' \
  'assert(call_triple(L, profile->name, profile->record.x, profile->reuse.limit, profile->reuse.step, 0, 0, 0) == 0.3203125); expect_single_exit(FINAL_EXIT);' \
  'assert(call_triple(L, profile->name, profile->reuse.x, profile->record.limit, profile->reuse.step, 0, 0, 0) == 0.072265625); expect_single_exit(FINAL_EXIT);' \
  'assert(call_triple(L, profile->name, profile->reuse.x, profile->reuse.limit, profile->record.step, 0, 0, 0) == 0.578125); expect_single_exit(FINAL_EXIT);' \
  '} else if (profile->evolution == NUMERIC_ARGS_DIV_ASCENDING) {' \
  'assert(call_triple(L, profile->name, profile->record.x, profile->reuse.limit, profile->reuse.step, 0, 0, 0) == 8.0); expect_single_exit(FINAL_EXIT);' \
  'assert(call_triple(L, profile->name, profile->reuse.x, profile->record.limit, profile->reuse.step, 0, 0, 0) == 40.0); expect_single_exit(FINAL_EXIT);' \
  'assert(call_triple(L, profile->name, profile->reuse.x, profile->reuse.limit, profile->record.step, 0, 0, 0) == 5.0); expect_single_exit(FINAL_EXIT);' \
  'if (profile->evolution == NUMERIC_ARGS_MUL_ASCENDING) {' \
  'assert(call_triple(L, profile->name, profile->record.x, profile->reuse.limit, profile->reuse.step, 0, 0, 0) == 13.5); expect_single_exit(FINAL_EXIT);' \
  'assert(call_triple(L, profile->name, profile->reuse.x, profile->record.limit, profile->reuse.step, 0, 0, 0) == 50.625); expect_single_exit(FINAL_EXIT);' \
  'assert(call_triple(L, profile->name, profile->reuse.x, profile->reuse.limit, profile->record.step, 0, 0, 0) == 10.0); expect_single_exit(FINAL_EXIT);' \
  'if (profile->evolution == NUMERIC_ARGS_ADD_DESCENDING && profile->comparison == NUMERIC_ARGS_INCLUSIVE) {' \
  'assert(call_triple(L, profile->name, profile->record.x, profile->reuse.limit, profile->reuse.step, 0, 0, 0) == -0.75); expect_single_exit(FINAL_EXIT);' \
  'assert(call_triple(L, profile->name, profile->reuse.x, profile->record.limit, profile->reuse.step, 0, 0, 0) == 0.125); expect_single_exit(PRECOND_EXIT);' \
  'assert(call_triple(L, profile->name, profile->reuse.x, profile->reuse.limit, profile->record.step, 0, 0, 0) == -1.125); expect_single_exit(FINAL_EXIT);' \
  'if (profile->evolution == NUMERIC_ARGS_ADD_DESCENDING) {' \
  'assert(call_triple(L, profile->name, profile->record.x, profile->reuse.limit, profile->reuse.step, 0, 0, 0) == -0.875); expect_single_exit(FINAL_EXIT);' \
  'assert(call_triple(L, profile->name, profile->reuse.x, profile->record.limit, profile->reuse.step, 0, 0, 0) == 0.125); expect_single_exit(PRECOND_EXIT);' \
  'assert(call_triple(L, profile->name, profile->reuse.x, profile->reuse.limit, profile->record.step, 0, 0, 0) == -1.0); expect_single_exit(FINAL_EXIT);'; do
  require_fixture_sequence \
    '/* The same trace must consume different accumulator' \
    'if (numeric_args_is_descending(profile) &&' "$required"
done

for required in \
  'if (profile->evolution == NUMERIC_ARGS_DIV_DESCENDING) { test_terminating_mutation(L, pt, idle_vmstate, profile, POSTADMISSION_QNAN_X, profile->mutation.x, MUTATION_QNAN, 0.0);' \
  'test_nonterminating_mutation_stop(L, pt, idle_vmstate, profile, POSTADMISSION_PINF_X, profile->mutation.x);' \
  'test_terminating_mutation(L, pt, idle_vmstate, profile, POSTADMISSION_NINF_X, profile->mutation.x, MUTATION_NINF, 0.0);' \
  'test_terminating_mutation(L, pt, idle_vmstate, profile, POSTADMISSION_ZERO_X, profile->mutation.x, MUTATION_ZERO, 0.0);' \
  'test_terminating_mutation(L, pt, idle_vmstate, profile, POSTADMISSION_NEGZERO_X, profile->mutation.x, MUTATION_NEGZERO, 0.0);' \
  'test_terminating_mutation(L, pt, idle_vmstate, profile, POSTADMISSION_QNAN_LIMIT, profile->mutation.limit, MUTATION_FINITE, 10.25);' \
  'test_terminating_mutation(L, pt, idle_vmstate, profile, POSTADMISSION_PINF_LIMIT, profile->mutation.limit, MUTATION_FINITE, 10.25);' \
  'test_nonterminating_mutation_stop(L, pt, idle_vmstate, profile, POSTADMISSION_NINF_LIMIT, profile->mutation.limit);' \
  'if (profile->comparison == NUMERIC_ARGS_INCLUSIVE) { test_nonterminating_mutation_stop(L, pt, idle_vmstate, profile, POSTADMISSION_ZERO_LIMIT, profile->mutation.limit); test_nonterminating_mutation_stop(L, pt, idle_vmstate, profile, POSTADMISSION_NEGZERO_LIMIT, profile->mutation.limit); } else {' \
  'test_terminating_mutation_at_exit(L, pt, idle_vmstate, profile, POSTADMISSION_ZERO_LIMIT, profile->mutation.limit, MUTATION_ZERO, 0.0, FINAL_EXIT);' \
  'test_terminating_mutation_at_exit(L, pt, idle_vmstate, profile, POSTADMISSION_NEGZERO_LIMIT, profile->mutation.limit, MUTATION_ZERO, 0.0, FINAL_EXIT);' \
  'test_terminating_mutation(L, pt, idle_vmstate, profile, POSTADMISSION_QNAN_STEP, profile->mutation.step, MUTATION_QNAN, 0.0);' \
  'test_terminating_mutation(L, pt, idle_vmstate, profile, POSTADMISSION_PINF_STEP, profile->mutation.step, MUTATION_ZERO, 0.0);' \
  'test_terminating_mutation(L, pt, idle_vmstate, profile, POSTADMISSION_NINF_STEP, profile->mutation.step, MUTATION_NEGZERO, 0.0);' \
  'test_nonterminating_mutation_stop(L, pt, idle_vmstate, profile, POSTADMISSION_ZERO_STEP, profile->mutation.step);' \
  'test_terminating_mutation(L, pt, idle_vmstate, profile, POSTADMISSION_NEGZERO_STEP, profile->mutation.step, MUTATION_NINF, 0.0);' \
  'test_nonterminating_mutation_stop(L, pt, idle_vmstate, profile, POSTADMISSION_ONE_STEP, profile->mutation.step);' \
  'test_terminating_mutation(L, pt, idle_vmstate, profile, POSTADMISSION_NEGONE_STEP, profile->mutation.step, MUTATION_FINITE, -20.5);' \
  '} else if (profile->evolution == NUMERIC_ARGS_DIV_ASCENDING) { test_terminating_mutation(L, pt, idle_vmstate, profile, POSTADMISSION_QNAN_X, profile->mutation.x, MUTATION_QNAN, 0.0);' \
  'test_terminating_mutation(L, pt, idle_vmstate, profile, POSTADMISSION_PINF_X, profile->mutation.x, MUTATION_PINF, 0.0);' \
  'test_nonterminating_mutation_stop(L, pt, idle_vmstate, profile, POSTADMISSION_NINF_X, profile->mutation.x);' \
  'test_nonterminating_mutation_stop(L, pt, idle_vmstate, profile, POSTADMISSION_ZERO_X, profile->mutation.x);' \
  'test_nonterminating_mutation_stop(L, pt, idle_vmstate, profile, POSTADMISSION_NEGZERO_X, profile->mutation.x);' \
  'test_terminating_mutation(L, pt, idle_vmstate, profile, POSTADMISSION_QNAN_LIMIT, profile->mutation.limit, MUTATION_FINITE, 1.0);' \
  'if (profile->comparison == NUMERIC_ARGS_INCLUSIVE) { test_nonterminating_mutation_stop(L, pt, idle_vmstate, profile, POSTADMISSION_PINF_LIMIT, profile->mutation.limit); } else {' \
  'test_terminating_mutation_at_exit(L, pt, idle_vmstate, profile, POSTADMISSION_PINF_LIMIT, profile->mutation.limit, MUTATION_PINF, 0.0, FINAL_EXIT);' \
  'test_terminating_mutation(L, pt, idle_vmstate, profile, POSTADMISSION_NINF_LIMIT, profile->mutation.limit, MUTATION_FINITE, 1.0);' \
  'test_terminating_mutation(L, pt, idle_vmstate, profile, POSTADMISSION_ZERO_LIMIT, profile->mutation.limit, MUTATION_FINITE, 1.0);' \
  'test_terminating_mutation(L, pt, idle_vmstate, profile, POSTADMISSION_NEGZERO_LIMIT, profile->mutation.limit, MUTATION_FINITE, 1.0);' \
  'test_terminating_mutation(L, pt, idle_vmstate, profile, POSTADMISSION_QNAN_STEP, profile->mutation.step, MUTATION_QNAN, 0.0);' \
  'test_nonterminating_mutation_stop(L, pt, idle_vmstate, profile, POSTADMISSION_PINF_STEP, profile->mutation.step);' \
  'test_nonterminating_mutation_stop(L, pt, idle_vmstate, profile, POSTADMISSION_NINF_STEP, profile->mutation.step);' \
  'test_terminating_mutation(L, pt, idle_vmstate, profile, POSTADMISSION_ZERO_STEP, profile->mutation.step, MUTATION_PINF, 0.0);' \
  'test_terminating_mutation_at_exit(L, pt, idle_vmstate, profile, POSTADMISSION_NEGZERO_STEP, profile->mutation.step, MUTATION_PINF, 0.0, FINAL_EXIT);' \
  'test_nonterminating_mutation_stop(L, pt, idle_vmstate, profile, POSTADMISSION_ONE_STEP, profile->mutation.step);' \
  'test_nonterminating_mutation_stop(L, pt, idle_vmstate, profile, POSTADMISSION_NEGONE_STEP, profile->mutation.step);' \
  'if (profile->evolution == NUMERIC_ARGS_MUL_ASCENDING) { test_terminating_mutation(L, pt, idle_vmstate, profile, POSTADMISSION_QNAN_X, profile->mutation.x, MUTATION_QNAN, 0.0);' \
  'test_terminating_mutation(L, pt, idle_vmstate, profile, POSTADMISSION_PINF_X, profile->mutation.x, MUTATION_PINF, 0.0); test_nonterminating_mutation_stop(L, pt, idle_vmstate, profile, POSTADMISSION_NINF_X, profile->mutation.x);' \
  'if (profile->comparison == NUMERIC_ARGS_INCLUSIVE) test_nonterminating_mutation_stop(L, pt, idle_vmstate, profile, POSTADMISSION_ZERO_X, profile->mutation.x);' \
  'test_terminating_mutation(L, pt, idle_vmstate, profile, POSTADMISSION_QNAN_LIMIT, profile->mutation.limit, MUTATION_FINITE, 1.0);' \
  'if (profile->comparison == NUMERIC_ARGS_INCLUSIVE) { test_nonterminating_mutation_stop(L, pt, idle_vmstate, profile, POSTADMISSION_PINF_LIMIT, profile->mutation.limit); } else {' \
  'test_terminating_mutation_at_exit(L, pt, idle_vmstate, profile, POSTADMISSION_PINF_LIMIT, profile->mutation.limit, MUTATION_PINF, 0.0, FINAL_EXIT);' \
  'test_terminating_mutation(L, pt, idle_vmstate, profile, POSTADMISSION_NINF_LIMIT, profile->mutation.limit, MUTATION_FINITE, 1.0);' \
  'test_terminating_mutation(L, pt, idle_vmstate, profile, POSTADMISSION_QNAN_STEP, profile->mutation.step, MUTATION_QNAN, 0.0);' \
  'test_terminating_mutation(L, pt, idle_vmstate, profile, POSTADMISSION_PINF_STEP, profile->mutation.step, MUTATION_PINF, 0.0);' \
  'test_terminating_mutation_at_exit(L, pt, idle_vmstate, profile, POSTADMISSION_NINF_STEP, profile->mutation.step, MUTATION_PINF, 0.0, FINAL_EXIT);' \
  'test_nonterminating_mutation_stop(L, pt, idle_vmstate, profile, POSTADMISSION_ZERO_STEP, profile->mutation.step);' \
  'test_nonterminating_mutation_stop(L, pt, idle_vmstate, profile, POSTADMISSION_ONE_STEP, profile->mutation.step);' \
  'if (profile->comparison == NUMERIC_ARGS_INCLUSIVE) test_nonterminating_mutation_stop(L, pt, idle_vmstate, profile, POSTADMISSION_NEGONE_STEP, profile->mutation.step);' \
  'else if (numeric_args_is_descending(profile)) { test_terminating_mutation(L, pt, idle_vmstate, profile, POSTADMISSION_QNAN_X, profile->mutation.x, MUTATION_QNAN, 0.0);' \
  'test_nonterminating_mutation_stop(L, pt, idle_vmstate, profile, POSTADMISSION_PINF_X, profile->mutation.x);' \
  'test_terminating_mutation(L, pt, idle_vmstate, profile, POSTADMISSION_NINF_X, profile->mutation.x, MUTATION_NINF, 0.0);' \
  'test_terminating_mutation(L, pt, idle_vmstate, profile, POSTADMISSION_QNAN_LIMIT, profile->mutation.limit, MUTATION_FINITE, 19.75);' \
  'test_terminating_mutation(L, pt, idle_vmstate, profile, POSTADMISSION_PINF_LIMIT, profile->mutation.limit, MUTATION_FINITE, 19.75);' \
  'test_nonterminating_mutation_stop(L, pt, idle_vmstate, profile, POSTADMISSION_NINF_LIMIT, profile->mutation.limit);' \
  'test_terminating_mutation(L, pt, idle_vmstate, profile, POSTADMISSION_QNAN_STEP, profile->mutation.step, MUTATION_QNAN, 0.0);' \
  'if (profile->evolution == NUMERIC_ARGS_ADD_DESCENDING) { test_nonterminating_mutation_stop(L, pt, idle_vmstate, profile, POSTADMISSION_PINF_STEP, profile->mutation.step);' \
  'test_terminating_mutation(L, pt, idle_vmstate, profile, POSTADMISSION_NINF_STEP, profile->mutation.step, MUTATION_NINF, 0.0);' \
  '} else { test_terminating_mutation(L, pt, idle_vmstate, profile, POSTADMISSION_PINF_STEP, profile->mutation.step, MUTATION_NINF, 0.0);' \
  'test_nonterminating_mutation_stop(L, pt, idle_vmstate, profile, POSTADMISSION_NINF_STEP, profile->mutation.step);'; do
  require_fixture_sequence \
    'test_xpoll_lifecycle(L, pt, idle_vmstate, profile,' \
    'if (profile->evolution == NUMERIC_ARGS_ADD_ASCENDING &&' "$required"
done

for required in \
  'if (profile->evolution == NUMERIC_ARGS_DIV_DESCENDING && profile->comparison == NUMERIC_ARGS_INCLUSIVE) {' \
  'assert(call_triple(L, profile->name, 2.0, 0.5, 2.0, 0, 0, 0) == 0.25); expect_single_exit(FINAL_EXIT);' \
  'assert(call_triple(L, profile->name, 1.0, 0.5, 2.0, 0, 0, 0) == 0.25); expect_single_exit(FINAL_EXIT);' \
  'assert(call_triple(L, profile->name, 0.5, 0.5, 2.0, 0, 0, 0) == 0.25); expect_single_exit(PRECOND_EXIT);' \
  '} else if (profile->evolution == NUMERIC_ARGS_DIV_DESCENDING) {' \
  'assert(call_triple(L, profile->name, 2.0, 0.5, 2.0, 0, 0, 0) == 0.5); expect_single_exit(FINAL_EXIT);' \
  'assert(call_triple(L, profile->name, 1.0, 0.5, 2.0, 0, 0, 0) == 0.5); expect_single_exit(PRECOND_EXIT);' \
  'assert(call_triple(L, profile->name, 0.5, 0.5, 2.0, 0, 0, 0) == 0.5); assert(lj_trace_test_root_entry_publishes() == 0); assert(lj_trace_test_exit_calls() == 0);' \
  '} else if (profile->evolution == NUMERIC_ARGS_DIV_ASCENDING && profile->comparison == NUMERIC_ARGS_INCLUSIVE) {' \
  'assert(call_triple(L, profile->name, 0.5, 2.0, 0.5, 0, 0, 0) == 4.0); expect_single_exit(FINAL_EXIT);' \
  'assert(call_triple(L, profile->name, 0.5, 1.0, 0.5, 0, 0, 0) == 2.0); expect_single_exit(FINAL_EXIT);' \
  'assert(call_triple(L, profile->name, 1.0, 1.0, 0.5, 0, 0, 0) == 2.0); expect_single_exit(PRECOND_EXIT);' \
  '} else if (profile->evolution == NUMERIC_ARGS_DIV_ASCENDING) {' \
  'assert(call_triple(L, profile->name, 0.5, 2.0, 0.5, 0, 0, 0) == 2.0); expect_single_exit(FINAL_EXIT);' \
  'assert(call_triple(L, profile->name, 0.5, 1.0, 0.5, 0, 0, 0) == 1.0); expect_single_exit(PRECOND_EXIT);' \
  'assert(call_triple(L, profile->name, 1.0, 1.0, 0.5, 0, 0, 0) == 1.0); assert(lj_trace_test_root_entry_publishes() == 0); assert(lj_trace_test_exit_calls() == 0);' \
  'if (profile->evolution == NUMERIC_ARGS_MUL_ASCENDING && profile->comparison == NUMERIC_ARGS_INCLUSIVE) {' \
  'assert(call_triple(L, profile->name, 0.5, 2.0, 2.0, 0, 0, 0) == 4.0); expect_single_exit(FINAL_EXIT);' \
  'assert(call_triple(L, profile->name, 0.5, 1.0, 2.0, 0, 0, 0) == 2.0); expect_single_exit(FINAL_EXIT);' \
  'assert(call_triple(L, profile->name, 1.0, 1.0, 2.0, 0, 0, 0) == 2.0); expect_single_exit(PRECOND_EXIT);' \
  '} else if (profile->evolution == NUMERIC_ARGS_MUL_ASCENDING) {' \
  'assert(call_triple(L, profile->name, 0.5, 2.0, 2.0, 0, 0, 0) == 2.0); expect_single_exit(FINAL_EXIT);' \
  'assert(call_triple(L, profile->name, 0.5, 1.0, 2.0, 0, 0, 0) == 1.0); expect_single_exit(PRECOND_EXIT);' \
  'assert(call_triple(L, profile->name, 1.0, 1.0, 2.0, 0, 0, 0) == 1.0); assert(lj_trace_test_root_entry_publishes() == 0); assert(lj_trace_test_exit_calls() == 0);'; do
  require_fixture_sequence \
    '/* The same trace must consume different accumulator' \
    '} else if (numeric_args_is_descending(profile) &&' "$required"
done

for required in \
  'if (numeric_args_is_descending(profile) && profile->comparison == NUMERIC_ARGS_INCLUSIVE) {' \
  'profile->evolution == NUMERIC_ARGS_SUB_DESCENDING ? 0.375 : -0.375;' \
  'profile->evolution == NUMERIC_ARGS_SUB_DESCENDING ? 0.5 : -0.5;' \
  'assert(call_triple(L, profile->name, 1.0, 0.25, equality_body_step, 0, 0, 0) == -0.125); expect_single_exit(FINAL_EXIT);' \
  'assert(call_triple(L, profile->name, 1.0, 0.5, equality_first_step, 0, 0, 0) == 0.0); expect_single_exit(FINAL_EXIT);' \
  'assert(call_triple(L, profile->name, 0.5, 0.5, equality_first_step, 0, 0, 0) == 0.0); expect_single_exit(PRECOND_EXIT);'; do
  require_fixture_sequence \
    '/* The same trace must consume different accumulator' \
    '} else if (numeric_args_is_descending(profile)) {' "$required"
done

for required in \
  '} else if (numeric_args_is_descending(profile)) {' \
  'profile->evolution == NUMERIC_ARGS_SUB_DESCENDING ? 0.375 : -0.375;' \
  'profile->evolution == NUMERIC_ARGS_SUB_DESCENDING ? 0.5 : -0.5;' \
  'assert(call_triple(L, profile->name, 1.0, 0.25, equality_body_step, 0, 0, 0) == 0.25); expect_single_exit(FINAL_EXIT);' \
  'assert(call_triple(L, profile->name, 1.0, 0.5, equality_first_step, 0, 0, 0) == 0.5); expect_single_exit(PRECOND_EXIT);' \
  'assert(call_triple(L, profile->name, 0.5, 0.5, equality_first_step, 0, 0, 0) == 0.5); assert(lj_trace_test_root_entry_publishes() == 0); assert(lj_trace_test_exit_calls() == 0);'; do
  require_fixture_sequence \
    '} else if (numeric_args_is_descending(profile)) {' \
    '} else if (profile->comparison == NUMERIC_ARGS_INCLUSIVE) {' "$required"
done

for required in \
  '"function __arm64_fixed_initializer_add_descending(limit,step) " "local x=20.5 while x>limit do x=x+step end return x end " "assert(__arm64_fixed_initializer_add_descending(0.25,-0.5)==0.0)"); expect_scalar_trace(L, "__arm64_fixed_initializer_add_descending");' \
  '"function __arm64_fixed_half_add_descending(limit) local x=20.5 " "while x>limit do x=x+(-0.5) end return x end " "assert(__arm64_fixed_half_add_descending(0.25)==0.0)"); pt = global_proto(L, "__arm64_fixed_half_add_descending"); expect_scalar_trace(L, "__arm64_fixed_half_add_descending");' \
  '"function __arm64_fixed_initializer_add_descending_inclusive(limit,step) " "local x=20.5 while x>=limit do x=x+step end return x end " "assert(__arm64_fixed_initializer_add_descending_inclusive" "(0.5,-0.5)==0.0)"); expect_scalar_trace(L, "__arm64_fixed_initializer_add_descending_inclusive");' \
  '"function __arm64_fixed_half_add_descending_inclusive(limit) " "local x=20.5 while x>=limit do x=x+(-0.5) end return x end " "assert(__arm64_fixed_half_add_descending_inclusive(0.5)==0.0)"); pt = global_proto(L, "__arm64_fixed_half_add_descending_inclusive"); expect_scalar_trace(L, "__arm64_fixed_half_add_descending_inclusive");'; do
  require_fixture_sequence \
    'static void test_fixed_initializers_admitted' \
    'static void test_sub_lt_admitted' "$required"
done

for required in \
  '"function __arm64_fixed_initializer_mul_inclusive(limit,factor) " "local x=0.5 while x<=limit do x=x*factor end return x end " "assert(__arm64_fixed_initializer_mul_inclusive(20.25,2)==32)"); expect_scalar_trace(L, "__arm64_fixed_initializer_mul_inclusive");' \
  '"function __arm64_fixed_factor_mul_inclusive(x,limit) " "while x<=limit do x=x*2 end return x end " "assert(__arm64_fixed_factor_mul_inclusive(0.5,20.25)==32)"); pt = global_proto(L, "__arm64_fixed_factor_mul_inclusive"); expect_scalar_trace(L, "__arm64_fixed_factor_mul_inclusive");'; do
  require_fixture_sequence \
    'static void test_fixed_initializers_admitted' \
    'static void test_sub_lt_admitted' "$required"
done

for required in \
  '"function __arm64_fixed_initializer_div(limit,divisor) " "local x=0.5 while x<limit do x=x/divisor end return x end " "assert(__arm64_fixed_initializer_div(20.25,0.5)==32)"); expect_scalar_trace(L, "__arm64_fixed_initializer_div");' \
  '"function __arm64_fixed_divisor_div(x,limit) " "while x<limit do x=x/0.5 end return x end " "assert(__arm64_fixed_divisor_div(0.5,20.25)==32)"); pt = global_proto(L, "__arm64_fixed_divisor_div"); expect_scalar_trace(L, "__arm64_fixed_divisor_div");'; do
  require_fixture_sequence \
    'static void test_fixed_initializers_admitted' \
    'static void test_sub_lt_admitted' "$required"
done

for required in \
  '"function __arm64_fixed_initializer_div_inclusive(limit,divisor) " "local x=0.5 while x<=limit do x=x/divisor end return x end " "assert(__arm64_fixed_initializer_div_inclusive(20.25,0.5)==32)"); expect_scalar_trace(L, "__arm64_fixed_initializer_div_inclusive");' \
  '"function __arm64_fixed_divisor_div_inclusive(x,limit) " "while x<=limit do x=x/0.5 end return x end " "assert(__arm64_fixed_divisor_div_inclusive(0.5,20.25)==32)"); pt = global_proto(L, "__arm64_fixed_divisor_div_inclusive"); expect_scalar_trace(L, "__arm64_fixed_divisor_div_inclusive");'; do
  require_fixture_sequence \
    'static void test_fixed_initializers_admitted' \
    'static void test_sub_lt_admitted' "$required"
done

for required in \
  '"function __arm64_fixed_initializer_div_descending(limit,divisor) " "local x=16.0 while x>limit do x=x/divisor end return x end " "assert(__arm64_fixed_initializer_div_descending(1.0,2.0)==1.0)"); expect_scalar_trace(L, "__arm64_fixed_initializer_div_descending");' \
  '"function __arm64_fixed_divisor_div_descending(x,limit) " "while x>limit do x=x/2.0 end return x end " "assert(__arm64_fixed_divisor_div_descending(16.0,1.0)==1.0)"); pt = global_proto(L, "__arm64_fixed_divisor_div_descending"); expect_scalar_trace(L, "__arm64_fixed_divisor_div_descending");' \
  '"function __arm64_fixed_initializer_div_descending_inclusive" "(limit,divisor) local x=16.0 while x>=limit do x=x/divisor end " "return x end " "assert(__arm64_fixed_initializer_div_descending_inclusive" "(1.0,2.0)==0.5)"); expect_scalar_trace(L, "__arm64_fixed_initializer_div_descending_inclusive");' \
  '"function __arm64_fixed_divisor_div_descending_inclusive(x,limit) " "while x>=limit do x=x/2.0 end return x end " "assert(__arm64_fixed_divisor_div_descending_inclusive" "(16.0,1.0)==0.5)"); pt = global_proto(L, "__arm64_fixed_divisor_div_descending_inclusive"); expect_scalar_trace(L, "__arm64_fixed_divisor_div_descending_inclusive");'; do
  require_fixture_sequence \
    'static void test_fixed_initializers_admitted' \
    'static void test_sub_lt_admitted' "$required"
done

for required in \
  '"function __arm64_args_div_reversed_compare(x,limit,divisor) " "while limit>x do x=x/divisor end return x end");' \
  'expect_scalar_trace(L, "__arm64_args_div_reversed_compare");' \
  '"function __arm64_args_div_inclusive_reversed_compare" "(x,limit,divisor) while limit>=x do x=x/divisor end return x end");' \
  'assert(call_triple(L, "__arm64_args_div_inclusive_reversed_compare", 0.5, 20.25, 0.5, 0, 0, 0) == 32.0);' \
  'expect_scalar_trace(L, "__arm64_args_div_inclusive_reversed_compare");' \
  '"function __arm64_args_div_reversed(x,limit,divisor) " "while x<limit do x=divisor/x end return x end");' \
  'expect_short_loop(L, "__arm64_args_div_reversed");' \
  '"function __arm64_args_div_inclusive_reversed(x,limit,divisor) " "while x<=limit do x=divisor/x end return x end");' \
  'assert(call_triple(L, "__arm64_args_div_inclusive_reversed", 0.5, 0.75, 0.5, 0, 0, 0) == 1.0);' \
  'expect_short_loop(L, "__arm64_args_div_inclusive_reversed");' \
  '"function __arm64_args_div_extra(x,limit,divisor) " "while x<limit do x=x/divisor/divisor end return x end");' \
  'expect_scalar_trace(L, "__arm64_args_div_extra");' \
  '"function __arm64_args_div_inclusive_extra(x,limit,divisor) " "while x<=limit do x=x/divisor/divisor end return x end");' \
  'assert(call_triple(L, "__arm64_args_div_inclusive_extra", 0.5, 20.25, 0.5, 0, 0, 0) == 32.0);' \
  'expect_scalar_trace(L, "__arm64_args_div_inclusive_extra");' \
  '"function __arm64_args_div_descending_reversed_compare" "(x,limit,divisor) while limit<x do x=x/divisor end return x end");' \
  'expect_scalar_trace(L, "__arm64_args_div_descending_reversed_compare");' \
  '"function __arm64_args_div_descending_inclusive_reversed_compare" "(x,limit,divisor) while limit<=x do x=x/divisor end return x end");' \
  'expect_scalar_trace(L, "__arm64_args_div_descending_inclusive_reversed_compare");' \
  '"function __arm64_args_div_descending_reversed(x,limit,divisor) " "while x>limit do x=divisor/x end return x end");' \
  'expect_short_loop(L, "__arm64_args_div_descending_reversed");' \
  '"function __arm64_args_div_descending_inclusive_reversed" "(x,limit,divisor) while x>=limit do x=divisor/x end return x end");' \
  'expect_short_loop(L, "__arm64_args_div_descending_inclusive_reversed");' \
  '"function __arm64_args_div_descending_extra(x,limit,divisor) " "while x>limit do x=x/divisor/divisor end return x end");' \
  'expect_scalar_trace(L, "__arm64_args_div_descending_extra");' \
  '"function __arm64_args_div_descending_inclusive_extra" "(x,limit,divisor) while x>=limit do x=x/divisor/divisor end " "return x end");' \
  'expect_scalar_trace(L, "__arm64_args_div_descending_inclusive_extra");'; do
  require_fixture_sequence \
    'static void test_div_adjacent_admitted' \
    'static void test_adjacent_comparisons_admitted' "$required"
done

for required in \
  '"function __arm64_args_mul_inclusive_reversed_compare" "(x,limit,factor) while limit>=x do x=x*factor end return x end");' \
  'expect_scalar_trace(L, "__arm64_args_mul_inclusive_reversed_compare");' \
  '"function __arm64_args_mul_inclusive_reversed(x,limit,factor) " "while x<=limit do x=factor*x end return x end");' \
  'expect_scalar_trace(L, "__arm64_args_mul_inclusive_reversed");' \
  '"function __arm64_args_mul_inclusive_extra(x,limit,factor) " "while x<=limit do x=x*factor*factor end return x end");' \
  'expect_scalar_trace(L, "__arm64_args_mul_inclusive_extra");'; do
  require_fixture_sequence \
    'static void test_mul_inclusive_adjacent_admitted' \
    'static void test_add_descending_adjacent_admitted' "$required"
done

for required in \
  '"function __arm64_args_reversed_add_gt_compare(x,limit,step) " "while limit<x do x=x+step end return x end");' \
  '"function __arm64_args_reversed_add_gt(x,limit,step) " "while x>limit do x=step+x end return x end");' \
  '"function __arm64_args_extra_add_gt(x,limit,step) " "while x>limit do x=x+step+step end return x end");' \
  '"function __arm64_args_add_gt_mul(x,limit,step) " "while x>limit do x=x*step end return x end");' \
  '"function __arm64_args_reversed_add_ge_compare(x,limit,step) " "while limit<=x do x=x+step end return x end");' \
  '"function __arm64_args_reversed_add_ge(x,limit,step) " "while x>=limit do x=step+x end return x end");' \
  '"function __arm64_args_extra_add_ge(x,limit,step) " "while x>=limit do x=x+step+step end return x end");' \
  '"function __arm64_args_add_ge_mul(x,limit,step) " "while x>=limit do x=x*step end return x end");'; do
  require_fixture_sequence \
    'static void test_add_descending_adjacent_admitted' \
    'static void test_extra_add_admitted' "$required"
done

for required in \
  'numeric_args_ref(step_kind, R_LOOP)' \
  'numeric_args_ref(step_kind, R_COND)' \
  'step_kind == NUMERIC_ARGS_X_INT,' \
  'step_kind == NUMERIC_ARGS_LIMIT_INT,' \
  'step_kind == NUMERIC_ARGS_STEP_INT) == call->result' \
  'if (step_kind == NUMERIC_ARGS_X_INT) lua_pushinteger(L, (lua_Integer)call->x); else lua_pushnumber(L, call->x);' \
  'if (step_kind == NUMERIC_ARGS_LIMIT_INT) lua_pushinteger(L, (lua_Integer)call->limit); else lua_pushnumber(L, call->limit);' \
  'if (step_kind == NUMERIC_ARGS_STEP_INT) lua_pushinteger(L, (lua_Integer)call->step); else lua_pushnumber(L, call->step);' \
  'expect_only_args_root_kind(L, pt, profile, step_kind);' \
  'if (step_kind == NUMERIC_ARGS_X_INT) expect_single_exit(XPOLL_EXIT); else expect_profile_exit_and_reentry();' \
  'expect_profile_exit_and_reentry();' \
  'expect_single_exit(XPOLL_EXIT);' \
  'expect_single_exit(FINAL_EXIT);'; do
  require_fixture_sequence \
    'static void test_xpoll_lifecycle' \
    'typedef enum MutationResult' "$required"
done

for required in \
  'int ascending = profile->evolution == NUMERIC_ARGS_ADD_ASCENDING || profile->evolution == NUMERIC_ARGS_MUL_ASCENDING || profile->evolution == NUMERIC_ARGS_DIV_ASCENDING;' \
  'comparison = profile->comparison == NUMERIC_ARGS_INCLUSIVE ? "<=" : "<";' \
  'comparison = profile->comparison == NUMERIC_ARGS_INCLUSIVE ? ">=" : ">";' \
  'recurrence = '\''+'\'';' \
  'recurrence = '\''-'\'';' \
  'recurrence = '\''*'\'';' \
  'recurrence = '\''/'\'';' \
  '"function %s(x,limit,step) while x%s limit do x=x%cstep end " "return x end"' \
  'assert(n > 0 && (size_t)n < sizeof(chunk));'; do
  require_fixture_sequence \
    'static void load_numeric_args_function' \
    'static void numeric_args_int_equality' "$required"
done

for required in \
  '*body = (NumericArgsCall){ 0.5, 4.5, 2.0, 4.5 };' \
  '*first = (NumericArgsCall){ 0.5, 2.5, 2.0, 2.5 };' \
  'body_after = 6.5; first_after = 4.5;' \
  '*body = (NumericArgsCall){ 0.5, 2.0, 2.0, 2.0 };' \
  'body_after = 4.0; first_after = 2.0;' \
  '*body = (NumericArgsCall){ -2.0, -0.5, 2.0, -0.5 };' \
  '*body = (NumericArgsCall){ 2.0, 0.5, 2.0, 0.5 };' \
  '*body = (NumericArgsCall){ 4.5, 0.5, -2.0, 0.5 };' \
  '*body = (NumericArgsCall){ 4.5, 0.5, 2.0, 0.5 };' \
  'body->result = body_after; first->result = initial->result = first_after;'; do
  require_fixture_sequence \
    'static void numeric_args_int_equality' \
    'static void expect_int_step_call' "$required"
done

for required in \
  'lua_pushnumber(L, data->record.x); lua_pushnumber(L, data->record.limit); lua_pushinteger(L, (lua_Integer)step);' \
  '.request = POSTADMISSION_STOPREQ' \
  'thread interrupted: VM shutdown' \
  'expect_single_exit(XPOLL_EXIT);' \
  'assert((lj_tg_flags_acq(tg) & (TGF_STOPREQ|TGF_STOPREQ_FRESH)) == 0);' \
  'expect_only_args_root_kind(L, pt, profile, NUMERIC_ARGS_STEP_INT);'; do
  require_fixture_sequence \
    'static void test_int_step_nonterminating_stop' \
    'static void test_int_step_terminating' "$required"
done

for required in \
  'case NUMERIC_ARGS_ADD_ASCENDING: test_int_step_nonterminating_stop(L, pt, idle_vmstate, profile, data, INT32_MIN); test_int_step_terminating(L, pt, profile, data, INT32_MAX,' \
  'test_int_step_terminating(L, pt, profile, data, 1, 20.5, FINAL_EXIT);' \
  'case NUMERIC_ARGS_MUL_ASCENDING: test_int_step_terminating(L, pt, profile, data, INT32_MIN,' \
  'data->record.x*(lua_Number)INT32_MIN*(lua_Number)INT32_MIN, FINAL_EXIT);' \
  'case NUMERIC_ARGS_DIV_ASCENDING:' \
  'data->record.x/(lua_Number)INT32_MIN, PRECOND_EXIT);' \
  'data->record.x/(lua_Number)INT32_MAX, PRECOND_EXIT);' \
  'test_int_step_terminating(L, pt, profile, data, -1, -data->record.x, PRECOND_EXIT);' \
  'case NUMERIC_ARGS_ADD_DESCENDING: test_int_step_terminating(L, pt, profile, data, INT32_MIN,' \
  'test_int_step_terminating(L, pt, profile, data, -1, -0.5, FINAL_EXIT);' \
  'case NUMERIC_ARGS_SUB_DESCENDING: test_int_step_nonterminating_stop(L, pt, idle_vmstate, profile, data, INT32_MIN);' \
  'data->record.x-(lua_Number)INT32_MAX, PRECOND_EXIT);' \
  'case NUMERIC_ARGS_DIV_DESCENDING:'; do
  require_fixture_sequence \
    'static void test_int_step_extremes' \
    'static NumericArgsCall numeric_args_int_x_negative' "$required"
done

# Each recurrence arm must exercise all five signed int32 boundary values. The
# shared helper names distinguish terminating results from XPOLL interruption.
for evolution in ADD_ASCENDING MUL_ASCENDING DIV_ASCENDING \
  ADD_DESCENDING SUB_DESCENDING DIV_DESCENDING; do
  extreme_arm=$(
    awk -v start="case NUMERIC_ARGS_$evolution:" '
      /static void test_int_step_extremes/ { infn=1 }
      infn && !copy && index($0, start) { copy=1 }
      copy { print }
      copy && /break;/ { exit }
    ' "$fixture_source"
  )
  test -n "$extreme_arm"
  for edge in INT32_MIN INT32_MAX 'data, 0' 'data, 1' 'data, -1'; do
    printf '%s\n' "$extreme_arm" | grep -F "$edge" >/dev/null || {
      echo "ARM64 INT-step $evolution lost edge coverage: $edge" >&2
      exit 1
    }
  done
done

for required in \
  'data->record.step, 0, 0, 1) == data->record.result' \
  'expect_int_step_call(L, pt, profile, &data->reuse, FINAL_EXIT);' \
  'data->substitute_x_result' \
  'data->substitute_limit_result' \
  'data->substitute_step_result' \
  'numeric_args_int_equality(profile, &body, &first, &initial);' \
  'profile->comparison == NUMERIC_ARGS_INCLUSIVE ? FINAL_EXIT : PRECOND_EXIT' \
  'test_xpoll_lifecycle(L, pt, idle_vmstate, profile, NUMERIC_ARGS_STEP_INT, &data->record);' \
  'test_int_step_extremes(L, pt, idle_vmstate, profile, data);' \
  'data->integer_x.step, 1, 0, 1) == data->integer_x.result' \
  'expect_native_exit(X_OR_STEP_TYPE_EXIT, FINAL_EXIT);' \
  'expect_native_exit(X_OR_STEP_TYPE_EXIT, X_OR_STEP_TYPE_EXIT);' \
  'data->record.x, data->record.limit, data->record.step, 0, 0, 0) == data->record.result' \
  'data->integer_limit.step, 0, 1, 1) == data->integer_limit.result' \
  'expect_native_exit(LIMIT_TYPE_EXIT, LIMIT_TYPE_EXIT);' \
  'data->precondition.step, 0, 0, 1) == data->precondition.result' \
  'expect_native_exit(PRECOND_EXIT, PRECOND_EXIT);' \
  'proto_trace_acq(pt) == 0' \
  'call = numeric_args_int_x_negative(profile);' \
  '1, 0, 1) == call.result' \
  'expect_scalar_trace_child(L, profile->name);' \
  'expect_scalar_native(L, profile, &call, 1, 0, 1, profile == &div_profile);' \
  'data->integer_limit.step, 0, 1, 1) == data->integer_limit.result'; do
  require_fixture_sequence \
    'static void test_int_step_positive_and_guard_exits' \
    'static void test_fixed_initializers_admitted' "$required"
done

for required in \
  'case NUMERIC_ARGS_ADD_ASCENDING: case NUMERIC_ARGS_ADD_DESCENDING: return x+step;' \
  'case NUMERIC_ARGS_MUL_ASCENDING: return x*step;' \
  'case NUMERIC_ARGS_DIV_ASCENDING: case NUMERIC_ARGS_DIV_DESCENDING: return x/step;' \
  'case NUMERIC_ARGS_SUB_DESCENDING: return x-step;' \
  '*body = (NumericArgsCall){ 1.0, 5.0, 2.0, 5.0 }; *first = (NumericArgsCall){ 1.0, 3.0, 2.0, 3.0 };' \
  '*body = (NumericArgsCall){ 1.0, 4.0, 2.0, 4.0 }; *first = (NumericArgsCall){ 1.0, 2.0, 2.0, 2.0 };' \
  '*body = (NumericArgsCall){ 1.0, 4.0, 0.5, 4.0 }; *first = (NumericArgsCall){ 1.0, 2.0, 0.5, 2.0 };' \
  '*body = (NumericArgsCall){ 8.0, 2.0, 2.0, 2.0 }; *first = (NumericArgsCall){ 4.0, 2.0, 2.0, 2.0 };' \
  '*body = (NumericArgsCall){ 5.0, 1.0, -2.0, 1.0 }; *first = (NumericArgsCall){ 3.0, 1.0, -2.0, 1.0 };' \
  '*body = (NumericArgsCall){ 5.0, 1.0, 2.0, 1.0 }; *first = (NumericArgsCall){ 3.0, 1.0, 2.0, 1.0 };' \
  '*initial = (NumericArgsCall){ first->limit, first->limit, first->step, first->limit };' \
  'if (profile->comparison == NUMERIC_ARGS_INCLUSIVE) { body->result = numeric_args_apply(profile, body->limit, body->step); first->result = numeric_args_apply(profile, first->limit, first->step); initial->result = numeric_args_apply(profile, initial->limit, initial->step);'; do
  require_fixture_sequence \
    'static lua_Number numeric_args_apply' \
    'static void expect_int_x_call' "$required"
done

for required in \
  'result = call_triple(L, profile->name, call->x, call->limit, call->step, 1, 0, 0);' \
  'assert(result == call->result);' \
  'expect_single_exit(exitno);' \
  'expect_only_args_root_kind(L, pt, profile, NUMERIC_ARGS_X_INT);' \
  'assert(call_triple(L, profile->name, call->x, call->limit, call->step, 1, integer_limit, integer_step) == call->result);' \
  'expect_scalar_native(L, profile, call, 1, integer_limit, integer_step, 0);'; do
  require_fixture_sequence \
    'static void expect_int_x_call' \
    'static void test_int_x_positive_and_guard_exits' "$required"
done

for required in \
  'const NumericArgsIntXModeData *data = numeric_args_int_x_data(profile);' \
  'data->record.step, 1, 0, 0) == data->record.result' \
  'expect_only_args_root_kind(L, pt, profile, NUMERIC_ARGS_X_INT);' \
  'expect_int_x_call(L, pt, profile, &data->reuse, FINAL_EXIT);' \
  'data->substitute_x_result' \
  'data->substitute_limit_result' \
  'data->substitute_step_result' \
  'numeric_args_int_x_equality(profile, &body, &first, &initial);' \
  'expect_int_x_call(L, pt, profile, &body, FINAL_EXIT);' \
  'profile->comparison == NUMERIC_ARGS_INCLUSIVE ? FINAL_EXIT : PRECOND_EXIT' \
  'initial.step, 1, 0, 0) == initial.result' \
  'assert(lj_trace_test_root_entry_publishes() == 0); assert(lj_trace_test_root_entry_cleanups() == 0); assert(lj_trace_test_exit_calls() == 0);' \
  'test_xpoll_lifecycle(L, pt, idle_vmstate, profile, NUMERIC_ARGS_X_INT, &data->lifecycle);' \
  'expect_int_x_call(L, pt, profile, &data->fractional, XPOLL_EXIT);' \
  'expect_int_x_call(L, pt, profile, &data->out_of_range, XPOLL_EXIT);' \
  'data->record.step, 0, 0, 0) == data->record.result' \
  'expect_native_exit(X_OR_STEP_TYPE_EXIT, X_OR_STEP_TYPE_EXIT);' \
  'data->integer_step.step, 1, 0, 1);' \
  'data->integer_limit.step, 1, 1, 0) == data->integer_limit.result' \
  'expect_native_exit(LIMIT_TYPE_EXIT, X_OR_STEP_TYPE_EXIT);' \
  'expect_int_x_call(L, pt, profile, &data->precondition, PRECOND_EXIT);' \
  'expect_scalar_trace_child(L, profile->name);' \
  'assert((BCIns)la_load32_acq((const uint32_t *)startpc) == startins);' \
  'assert(proto_trace_acq(pt) == 0);' \
  'expect_int_x_recording_admitted(L, profile, &data->integer_step, 0, 1);' \
  'expect_int_x_recording_admitted(L, profile, &data->integer_limit, 1, 0);' \
  'expect_int_x_call(L, pt, profile, &data->reuse, FINAL_EXIT);'; do
  require_fixture_sequence \
    'static void test_int_x_positive_and_guard_exits' \
    'static void expect_int_limit_call' "$required"
done

for required in \
  'result = call_triple(L, strict_profile.name, call->x, call->limit, call->step, 0, 1, 0);' \
  'expect_single_exit(exitno);' \
  'expect_only_args_root_kind(L, pt, &strict_profile, NUMERIC_ARGS_LIMIT_INT);'; do
  require_fixture_sequence \
    'static void expect_int_limit_call' \
    'static void expect_int_limit_recording_admitted' "$required"
done

for required in \
  'load_numeric_args_function(L, profile);' \
  'integer_x, 1, integer_step) == call->result' \
  'expect_scalar_native(L, profile, call, integer_x, 1, integer_step, 0);'; do
  require_fixture_sequence \
    'static void expect_int_limit_recording_admitted' \
    'static void test_int_limit_positive_and_guard_exits' "$required"
done

for required in \
  'const NumericArgsIntLimitModeData *data = &int_limit_mode_data;' \
  'data->record.x, data->record.limit, data->record.step, 0, 1, 0) == data->record.result' \
  'expect_int_limit_call(L, pt, &data->reuse, FINAL_EXIT);' \
  'data->substitute_x_result' \
  'data->substitute_limit_result' \
  'data->substitute_step_result' \
  'expect_int_limit_call(L, pt, &data->equality_body, FINAL_EXIT);' \
  'expect_int_limit_call(L, pt, &data->equality_first, PRECOND_EXIT);' \
  'expect_int_limit_call(L, pt, &data->precondition, PRECOND_EXIT);' \
  'data->equality_initial.step, 0, 1, 0) == data->equality_initial.result' \
  'assert(lj_trace_test_root_entry_publishes() == 0);' \
  'test_xpoll_lifecycle(L, pt, idle_vmstate, &strict_profile, NUMERIC_ARGS_LIMIT_INT, &data->lifecycle);' \
  'data->integer_x.step, 1, 1, 0) == data->integer_x.result' \
  'expect_native_exit(X_OR_STEP_TYPE_EXIT, FINAL_EXIT);' \
  'data->numeric_limit.step, 0, 0, 0) == data->numeric_limit.result' \
  'expect_native_exit(LIMIT_TYPE_EXIT, LIMIT_TYPE_EXIT);' \
  'data->integer_step.step, 0, 1, 1) == data->integer_step.result' \
  'expect_native_exit(X_OR_STEP_TYPE_EXIT, X_OR_STEP_TYPE_EXIT);' \
  'expect_scalar_trace_child(L, strict_profile.name);' \
  'assert((BCIns)la_load32_acq((const uint32_t *)startpc) == startins);' \
  'assert(proto_trace_acq(pt) == 0);' \
  'load_numeric_args_function(L, &strict_profile);' \
  'expect_int_limit_recording_admitted(L, &strict_profile, &data->integer_step, 0, 1);' \
  'expect_int_limit_recording_admitted(L, &strict_profile, &data->integer_x, 1, 0);' \
  'assert(sizeof(additional_profiles)/sizeof(additional_profiles[0]) == 11);' \
  'expect_int_limit_recording_admitted(L, profile, &profile->integer_limit, 0, 0);'; do
  require_fixture_sequence \
    'static void test_int_limit_positive_and_guard_exits' \
    'static void test_fixed_initializers_admitted' "$required"
done

for profile in inclusive_profile mul_profile mul_inclusive_profile \
  div_profile div_inclusive_profile div_descending_profile \
  div_descending_inclusive_profile add_descending_profile \
  add_descending_inclusive_profile descending_profile \
  descending_inclusive_profile; do
  require_fixture_sequence \
    'static void test_int_limit_positive_and_guard_exits' \
    'const NumericArgsIntLimitModeData *data' "&$profile"
done

test "$(grep -Fc 'test_positive_and_guard_exits(&' \
  "$fixture_source")" -eq 12 || {
  echo "ARM64 dynamic-args NUM fixture lost a positive profile" >&2
  exit 1
}
num_modes=0
for profile in strict_profile inclusive_profile mul_profile \
  mul_inclusive_profile div_profile div_inclusive_profile \
  div_descending_profile div_descending_inclusive_profile \
  add_descending_profile \
  add_descending_inclusive_profile \
  descending_profile \
  descending_inclusive_profile; do
  test "$(grep -Fc \
    "test_positive_and_guard_exits(&$profile);" "$fixture_source")" -eq 1 || {
    echo "ARM64 dynamic-args NUM fixture lost exact $profile invocation" >&2
    exit 1
  }
  num_modes=$((num_modes+1))
done

for required in \
  'assert(no && trace_runnable_acq(T, no));' \
  'assert(trace_startpt_acq(T) == pt && trace_root_acq(T) == 0);' \
  'assert(trace_link_acq(T) == no && trace_linktype_acq(T) == LJ_TRLINK_LOOP);' \
  'assert(bc_op(trace_startins_acq(T)) == BC_LOOP);' \
  '(void)expect_scalar_trace_child(L, name);'; do
  require_fixture_sequence \
    'static void expect_scalar_trace' \
    'static void expect_short_loop' "$required"
done
require_fixture_sequence \
  'static void expect_short_loop' \
  'static void test_positive_and_guard_exits' \
  'assert(proto_trace_acq(global_proto(L, name)) == 0);'

# Keep the admission and short-loop proof bodies live: source tokens cannot
# detect main() silently ceasing to execute one of their containing suites.
main_region=$(
  awk '
    /^int main\(int argc, char \*\*argv\)/ { copy=1 }
    copy { print }
    copy && /^#else/ { exit }
  ' "$fixture_source"
)
test -n "$main_region"
main_compact=$(printf '%s\n' "$main_region" | tr -d ' \t\n')
test "$(printf '%s\n' "$main_region" | \
  grep -Fc 'test_positive_and_guard_exits(&')" -eq 12 || {
  echo "ARM64 dynamic-args NUM main lost a positive profile" >&2
  exit 1
}
for profile in strict_profile inclusive_profile mul_profile \
  mul_inclusive_profile div_profile div_inclusive_profile \
  div_descending_profile div_descending_inclusive_profile \
  add_descending_profile \
  add_descending_inclusive_profile descending_profile \
  descending_inclusive_profile; do
  test "$(printf '%s\n' "$main_region" | grep -Fc \
    "test_positive_and_guard_exits(&$profile);")" -eq 1 || {
    echo "ARM64 dynamic-args NUM main lost exact $profile invocation" >&2
    exit 1
  }
done

int_modes=0
for profile in strict_profile inclusive_profile mul_profile \
  mul_inclusive_profile div_profile div_inclusive_profile \
  div_descending_profile div_descending_inclusive_profile \
  add_descending_profile add_descending_inclusive_profile \
  descending_profile descending_inclusive_profile; do
  needle="test_int_step_positive_and_guard_exits(&$profile);"
  test "$(printf '%s\n' "$main_compact" | grep -Fo "$needle" | \
    wc -l | tr -d ' ')" -eq 1 || {
    echo "ARM64 INT-step main lost exact $profile invocation" >&2
    exit 1
  }
  int_modes=$((int_modes+1))
done

test "$(printf '%s\n' "$main_compact" | \
  grep -Fo 'test_int_x_positive_and_guard_exits(&' | \
  wc -l | tr -d ' ')" -eq 12 || {
  echo "ARM64 INT-X fixture lost a positive profile" >&2
  exit 1
}
int_x_modes=0
for profile in strict_profile inclusive_profile mul_profile \
  mul_inclusive_profile div_profile div_inclusive_profile \
  div_descending_profile div_descending_inclusive_profile \
  add_descending_profile add_descending_inclusive_profile \
  descending_profile descending_inclusive_profile; do
  needle="test_int_x_positive_and_guard_exits(&$profile);"
  test "$(printf '%s\n' "$main_compact" | grep -Fo "$needle" | \
    wc -l | tr -d ' ')" -eq 1 || {
    echo "ARM64 INT-X main lost exact $profile invocation" >&2
    exit 1
  }
  int_x_modes=$((int_x_modes+1))
done
test "$num_modes" -eq 12 && test "$int_modes" -eq 12 && \
  test "$int_x_modes" -eq 12
test $((num_modes+int_modes+int_x_modes)) -eq 36
test "$(printf '%s\n' "$main_region" | \
  grep -Fc 'test_int_limit_positive_and_guard_exits();')" -eq 1 || {
  echo "ARM64 INT-limit main lost its exact invocation" >&2
  exit 1
}
int_limit_modes=1
modes_per_process=$((num_modes+int_modes+int_x_modes+int_limit_modes))
default_processes=$((2*(1+2)))
default_mode_executions=$((modes_per_process*default_processes))
test "$modes_per_process" -eq 37
test "$default_mode_executions" -eq 222
for suite in \
  test_fixed_initializers_admitted \
  test_sub_lt_admitted \
  test_div_adjacent_admitted \
  test_adjacent_comparisons_admitted \
  test_mul_inclusive_adjacent_admitted \
  test_extra_add_admitted \
  test_add_descending_adjacent_admitted \
  test_descending_adjacent_admitted; do
  test "$(printf '%s\n' "$main_region" | grep -Fc "$suite();")" -eq 1 || {
    echo "ARM64 dynamic-args NUM fixture lost exact $suite invocation" >&2
    exit 1
  }
done

for name in \
  __arm64_fixed_initializer_add_descending \
  __arm64_fixed_half_add_descending \
  __arm64_fixed_initializer_mul_inclusive \
  __arm64_fixed_factor_mul_inclusive \
  __arm64_fixed_initializer_div \
  __arm64_fixed_divisor_div \
  __arm64_fixed_initializer_div_inclusive \
  __arm64_fixed_divisor_div_inclusive \
  __arm64_fixed_initializer_div_descending \
  __arm64_fixed_divisor_div_descending \
  __arm64_fixed_initializer_div_descending_inclusive \
  __arm64_fixed_divisor_div_descending_inclusive \
  __arm64_fixed_initializer_add_descending_inclusive \
  __arm64_fixed_half_add_descending_inclusive \
  __arm64_args_reversed_add_gt_compare \
  __arm64_args_reversed_add_gt \
  __arm64_args_extra_add_gt \
  __arm64_args_add_gt_mul \
  __arm64_args_reversed_add_ge_compare \
  __arm64_args_reversed_add_ge \
  __arm64_args_extra_add_ge \
  __arm64_args_add_ge_mul \
  __arm64_args_mul_inclusive_reversed_compare \
  __arm64_args_mul_inclusive_reversed \
  __arm64_args_mul_inclusive_extra \
  __arm64_args_div_reversed_compare \
  __arm64_args_div_inclusive_reversed_compare \
  __arm64_args_div_reversed \
  __arm64_args_div_inclusive_reversed \
  __arm64_args_div_extra \
  __arm64_args_div_inclusive_extra \
  __arm64_args_div_descending_reversed_compare \
  __arm64_args_div_descending_reversed \
  __arm64_args_div_descending_inclusive_reversed \
  __arm64_args_div_descending_extra \
  __arm64_args_div_descending_inclusive_extra \
  __arm64_args_sub_lt \
  __arm64_args_sub_le; do
  case "$name" in
    __arm64_args_div_reversed|__arm64_args_div_inclusive_reversed|\
    __arm64_args_div_descending_reversed|\
    __arm64_args_div_descending_inclusive_reversed)
      expected_check=expect_short_loop ;;
    *) expected_check=expect_scalar_trace ;;
  esac
  test "$(grep -Fc "$expected_check(L, \"$name\");" \
    "$fixture_source")" -eq 1 || {
    echo "ARM64 dynamic-args NUM fixture lost exact admission identity: $name" >&2
    exit 1
  }
done
if grep -F 'expect_no_trace(L, "__arm64_args_gt");' \
    "$fixture_source" >/dev/null; then
  echo "ARM64 dynamic-args NUM fixture retained obsolete ADD_GT rejection" >&2
  exit 1
fi
if grep -F '"function __arm64_args_gt(' "$fixture_source" >/dev/null; then
  echo "ARM64 dynamic-args NUM fixture retained obsolete ADD_GT negative" >&2
  exit 1
fi
if grep -F 'expect_no_trace(L, "__arm64_args_add_ge");' \
    "$fixture_source" >/dev/null; then
  echo "ARM64 dynamic-args NUM fixture retained obsolete ADD_GE rejection" >&2
  exit 1
fi
if grep -F '"function __arm64_args_add_ge(' "$fixture_source" >/dev/null; then
  echo "ARM64 dynamic-args NUM fixture retained obsolete ADD_GE negative" >&2
  exit 1
fi
if grep -F 'test_mul_rejected' "$fixture_source" >/dev/null; then
  echo "ARM64 dynamic-args NUM fixture retained obsolete MUL_LT rejection" >&2
  exit 1
fi
if grep -F 'while x<limit do x=x*step end return x end' \
    "$fixture_source" >/dev/null; then
  echo "ARM64 dynamic-args NUM fixture retained obsolete exact MUL_LT negative" >&2
  exit 1
fi
if grep -F 'test_mul_inclusive_rejected' "$fixture_source" >/dev/null; then
  echo "ARM64 dynamic-args NUM fixture retained obsolete MUL_LE rejection" >&2
  exit 1
fi
if grep -F 'while x<=limit do x=x*step end return x end' \
    "$fixture_source" >/dev/null; then
  echo "ARM64 dynamic-args NUM fixture retained obsolete exact MUL_LE negative" >&2
  exit 1
fi
if grep -F 'test_div_rejected' "$fixture_source" >/dev/null; then
  echo "ARM64 dynamic-args NUM fixture retained obsolete DIV_LT rejection" >&2
  exit 1
fi
if grep -F 'while x<limit do x=x/step end return x end' \
    "$fixture_source" >/dev/null; then
  echo "ARM64 dynamic-args NUM fixture retained obsolete exact DIV_LT negative" >&2
  exit 1
fi
if grep -F 'expect_no_trace(L, "__arm64_args_div_inclusive");' \
    "$fixture_source" >/dev/null; then
  echo "ARM64 dynamic-args NUM fixture retained obsolete DIV_LE rejection" >&2
  exit 1
fi
if grep -F '"function __arm64_args_div_inclusive(' \
    "$fixture_source" >/dev/null; then
  echo "ARM64 dynamic-args NUM fixture retained obsolete exact DIV_LE negative" >&2
  exit 1
fi
if grep -F '__arm64_args_mul_inclusive_div' \
    "$fixture_source" >/dev/null; then
  echo "ARM64 dynamic-args NUM fixture retained stale DIV_LE-shaped MUL negative" >&2
  exit 1
fi
for obsolete in \
  __arm64_args_div_descending \
  __arm64_args_div_descending_inclusive \
  __arm64_args_add_gt_div \
  __arm64_args_add_ge_div \
  __arm64_args_descending_div \
  __arm64_args_descending_inclusive_div; do
  if grep -F "\"function $obsolete(" "$fixture_source" >/dev/null ||
     grep -F "expect_no_trace(L, \"$obsolete\");" \
       "$fixture_source" >/dev/null; then
    echo "ARM64 dynamic-args NUM fixture retained obsolete DIV_GT/DIV_GE alias: $obsolete" >&2
    exit 1
  fi
done

test "$(grep -Fc 'void *saved_cframe = L->cframe;' \
  "$fixture_source")" -eq 4 || {
  echo "ARM64 dynamic-args NUM lifecycle lost cframe baselines" >&2
  exit 1
}
test "$(grep -Fc 'assert(L->cframe == saved_cframe);' \
  "$fixture_source")" -eq 7 || {
  echo "ARM64 dynamic-args NUM lifecycle lost cframe restoration proof" >&2
  exit 1
}
test "$(grep -Fc 'assert(gc2_hs_leader_acq(g) == 0);' \
  "$fixture_source")" -eq 5 || {
  echo "ARM64 dynamic-args NUM lifecycle lost handshake cleanup proof" >&2
  exit 1
}

for required in \
  '/* LT       */ CC_GE + (CC_HS << 4),' \
  '/* GT    x  */ CC_LE + (CC_HS << 4),' \
  '/* GE    x  */ CC_LT + (CC_HI << 4),' \
  '/* LE       */ CC_GT + (CC_HI << 4),' \
  'asm_guardcc(as, (asm_compmap[ir->o] >> 4));' \
  'emit_nm(as, ai, left, right);' \
  'asm_fparith(as, ir, A64I_FADDd);' \
  'asm_fparith(as, ir, A64I_FSUBd);' \
  'asm_fparith(as, ir, A64I_FMULd);' \
  '#define asm_fpdiv(as, ir)' \
  'asm_fparith(as, ir, A64I_FDIVd)' \
  'emit_dnm(as, ai, (dest & 31), (left & 31), (right & 31));'; do
  grep -F "$required" "$backend_source" >/dev/null || {
    echo "ARM64 dynamic-args NUM FP lowering changed: $required" >&2
    exit 1
  }
done
grep -F 'CC_HS = CC_CS, CC_LO = CC_CC' "$target_source" >/dev/null || {
  echo "ARM64 dynamic-args NUM condition aliases changed" >&2
  exit 1
}
grep -F 'CC_HI, CC_LS, CC_GE, CC_LT, CC_GT, CC_LE, CC_AL' \
  "$target_source" >/dev/null || {
  echo "ARM64 inclusive dynamic-args condition codes changed" >&2
  exit 1
}

if test "${LJ_ARM64_PURE_NUMERIC_ARGS_SOURCE_ONLY:-}" = 1; then
  echo "arm64_jit_pure_numeric_args_contract source preflight OK: 37 ABI/SLOAD modes and scalar/short-loop proof bodies retained"
  exit 0
fi

acquire_lock
tmpdir=$(mktemp -d "${TMPDIR:-/tmp}/lj-arm64-dynamic-args-num.XXXXXX")
fixture=$tmpdir/t-arm64-jit-pure-numeric-args
fixture_obj=$tmpdir/t-arm64-jit-pure-numeric-args.o
pauth_fixture=$tmpdir/t-arm64-jit-pure-numeric-args-arm64e
pauth_obj=$tmpdir/t-arm64-jit-pure-numeric-args-arm64e.o
macros=$tmpdir/macros.txt
pauth_macros=$tmpdir/macros-arm64e.txt
entry_helper=$tmpdir/root-entry-helper.c

restore_needed=1
env MACOSX_DEPLOYMENT_TARGET="$minver" \
  make -C "$root/src" clean TARGET_FLAGS='-arch arm64' XCFLAGS="$xcflags"
env MACOSX_DEPLOYMENT_TARGET="$minver" \
  make -C "$root/src" -j"$jobs" TARGET_FLAGS='-arch arm64' \
    XCFLAGS="$xcflags"
test "$(lipo -archs "$archive")" = arm64
nm "$archive" | grep ' T _lj_trace_test_root_entry_reset$' >/dev/null
nm "$archive" | grep ' T _lj_trace_test_reset_exit_stats$' >/dev/null

awk '/^lj_trace_enter_root\(/ { copy=1 }
     copy { print }
     copy && /^}/ { exit }' "$root/src/lj_trace.c" >"$entry_helper"
test -s "$entry_helper"
final_pending=$(grep -n 'trace_root_entry_request_pending(tg)' \
  "$entry_helper" | sed -n '3p' | cut -d: -f1)
postadmission=$(grep -n 'LJ_TRACE_ROOT_ENTRY_PAUSE_POSTADMISSION' \
  "$entry_helper" | sed -n '1p' | cut -d: -f1)
tmpbuf=$(grep -n 'setsbufL(&tg->tmpbuf, L)' "$entry_helper" | \
  sed -n '1p' | cut -d: -f1)
test -n "$final_pending" && test -n "$postadmission" && test -n "$tmpbuf"
test "$final_pending" -lt "$postadmission"
test "$postadmission" -lt "$tmpbuf"
test "$(grep -Fc 'trace_root_entry_request_pending(tg)' \
  "$entry_helper")" = 3

# shellcheck disable=SC2086 # xcflags intentionally expands to arguments.
"$cc" -arch arm64 -mmacosx-version-min="$minver" $xcflags \
  -I"$root/src" -dM -E -x c -include lj_arch.h /dev/null >"$macros"
for setting in \
  'LJ_TARGET_ARM64 1' \
  'LJ_ARM64_JIT_ROOT_RECORDER_FAIL_CLOSED 0' \
  'LJ_ARM64_JIT_SIDE_RECORDER_FAIL_CLOSED 1' \
  'LJ_ARM64_JIT_LOOP_NATIVE_ENTRY_FAIL_CLOSED 0' \
  'LJ_ARM64_JIT_STITCH_NATIVE_ENTRY_FAIL_CLOSED 1'; do
  grep -E "^#define ${setting}$" "$macros" >/dev/null || {
    echo "ARM64 dynamic-args NUM gate mismatch: $setting" >&2
    exit 1
  }
done

# shellcheck disable=SC2086 # xcflags intentionally expands to arguments.
"$cc" -std=gnu11 -O2 -Wall -Wextra -Werror -arch arm64 \
  -mmacosx-version-min="$minver" $xcflags -I"$root/src" \
  -c "$fixture_source" -o "$fixture_obj"
"$cc" -arch arm64 -mmacosx-version-min="$minver" \
  "$fixture_obj" "$archive" -lm -pthread -o "$fixture"
"$fixture" direct
ordinary_runs=${LJ_ARM64_PURE_NUMERIC_ARGS_RUNS:-2}
run=1
while test "$run" -le "$ordinary_runs"; do
  LUAJIT_MCODE_TEST=R "$fixture" randomized
  run=$((run+1))
done

env MACOSX_DEPLOYMENT_TARGET="$minver" \
  make -C "$root/src" clean \
    TARGET_FLAGS='-arch arm64e -mbranch-protection=bti' \
    XCFLAGS="$pauth_xcflags"
env MACOSX_DEPLOYMENT_TARGET="$minver" \
  make -C "$root/src" -j"$jobs" \
    TARGET_FLAGS='-arch arm64e -mbranch-protection=bti' \
    XCFLAGS="$pauth_xcflags"

# shellcheck disable=SC2086 # pauth_xcflags intentionally expands.
"$cc" -arch arm64e -mbranch-protection=bti \
  -mmacosx-version-min="$minver" $pauth_xcflags -I"$root/src" \
  -dM -E -x c -include lj_arch.h /dev/null >"$pauth_macros"
for setting in \
  'LJ_TARGET_ARM64 1' \
  'LJ_ABI_PAUTH 1' \
  'LJ_ABI_BRANCH_TRACK 1' \
  'LJ_ARM64_JIT_ROOT_RECORDER_FAIL_CLOSED 0' \
  'LJ_ARM64_JIT_SIDE_RECORDER_FAIL_CLOSED 1' \
  'LJ_ARM64_JIT_LOOP_NATIVE_ENTRY_FAIL_CLOSED 0'; do
  grep -E "^#define ${setting}$" "$pauth_macros" >/dev/null || {
    echo "ARM64e dynamic-args NUM gate mismatch: $setting" >&2
    exit 1
  }
done

# shellcheck disable=SC2086 # pauth_xcflags intentionally expands.
"$cc" -std=gnu11 -O2 -Wall -Wextra -Werror -arch arm64e \
  -mbranch-protection=bti -mmacosx-version-min="$minver" $pauth_xcflags \
  -I"$root/src" -c "$fixture_source" -o "$pauth_obj"
"$cc" -arch arm64e -mbranch-protection=bti \
  -mmacosx-version-min="$minver" "$pauth_obj" "$archive" -lm -pthread \
  -o "$pauth_fixture"
otool -hv "$pauth_fixture" | grep -E 'ARM64[[:space:]]+E' >/dev/null
"$pauth_fixture" direct
pauth_runs=${LJ_ARM64_PURE_NUMERIC_ARGS_PAUTH_RUNS:-2}
run=1
while test "$run" -le "$pauth_runs"; do
  LUAJIT_MCODE_TEST=R "$pauth_fixture" randomized
  run=$((run+1))
done

actual_processes=$((2+ordinary_runs+pauth_runs))
actual_mode_executions=$((modes_per_process*actual_processes))
echo "arm64_jit_pure_numeric_args_contract OK: ADD_LT/ADD_LE/MUL_LT/MUL_LE/DIV_LT/DIV_LE/DIV_GT/DIV_GE/ADD_GT/ADD_GE/SUB_GT/SUB_GE dynamic-accumulator NUM/INT-step/INT-X roots plus exact ADD_LT INT-limit lifecycle proved on ARM64/arm64e; 37 modes/process, 222 default executions ($actual_mode_executions this run)"
