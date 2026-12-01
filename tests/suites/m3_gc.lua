local utils = require("suite_utils")
local checks = require("suite_assert")
local build = require("suite_build")
local runtime = require("suite_runtime")

local make_clean = build.make_clean
local make_default = build.build_default
local compile_and_run_c = build.compile_and_run_c
local compile_and_run_sources = build.compile_and_run_sources
local run_c_fixtures = build.run_c_fixtures
local build_shared_library = build.build_shared_library
local capture_luajit = runtime.capture_luajit
local run_lua_test_case = runtime.run_lua_test_case
local run_luajit_script_jit_modes = runtime.run_luajit_script_jit_modes
local gc2_test_cflags = build.gc2_test_helper_flag

local function build_loadlib_stopreq_so(t)
  return build_shared_library(t, t:tmp("lj_t-loadlib-stopreq.so"),
                              "t-loadlib-stopreq-lib.c")
end

local function gc2_retired_symbol_gate(t, artifacts)
  local argv = {
    "sh", t:path("tools", "ci", "gc2_no_retired_symbols.sh")
  }
  for i = 1, #artifacts do argv[#argv + 1] = artifacts[i] end
  t:run(argv, { timeout = "30s" })
end

local m3_scaffold_deps = {
  "m3_gc_root_pending",
  "m3_gc_root_pending_race",
  "m3_gcflags_atomic",
  "m3_gc2_markword_token_model",
  "m3_gc2_root_gate_store_model",
  "m3_state_actor_carrier",
  "m3_gc2_table_store_guard",
  "m3_gc2_public_store_weak_window",
  "m3_gc2_sweep_public_table_rescan",
  "m3_gc2_sweep_leaf_publication",
  "m3_gc2_sweep_table_coalescing",
  "m3_gc2_weak_resize_retry",
  "m3_gc2_weak_helper_claim",
  "m3_gc2_activation_runtime",
  "m3_gc2_no_legacy_runtime",
  "m3_gc2_internal_allocator_only",
  "m3_gc2_recovery",
  "m3_gc2_sweep_edge_lease",
  "m3_gc2_small_lease_span",
  "m3_gc2_worker_scheduler",
  "m3_gc2_worker_sweep_bridge",
  "m3_gc2_constructor_defer",
  "m3_gc2_auto_control",
  "m3_gc2_mark_activation_progress",
  "m3_gc2_mark_close_progress",
  "m3_gc_active_thread_roots",
  "m3_safepoint_handshake",
  "m3_safepoint_native_completion",
  "m3_darwin_gc2_runtime",
  "m3_vmevent_native_stdio",
  "m3_vm_safepoint",
  "m3_interp_stock_joff",
  "m3_gc2_paranoia",
  "m2_arena_all",
  "m0_matrix"
}

local function vmevent_native_stdio_smoke()
  return [=[
jit.attach(function()
  error("vmevent native stdio smoke")
end, "bc")
local f = assert(loadstring("return 1"))
assert(f() == 1)
]=]
end

return function(add)
  local cases, register = utils.case_registry(add)

  register({
    name = "m3_gc2_markword_token_model",
    description = "epoch markword and typed activation standalone model",
    run = function(t)
      compile_and_run_sources(t, t:tmp("lj_t-gc2-markword-token"),
        { t:path("tests", "t-gc2-markword-token.c") }, {
        default_cflags = false,
        include_src = true,
        link_luajit = false,
        libs = {},
        cflags = t:with_target_arch_flags(
          "-std=gnu11 -O2 -Wall -Wextra -Werror -pthread")
      })
      print("M3 GC2 markword and activation model passed")
    end
  })

  register({
    name = "m3_gc2_root_gate_store_model",
    description = "exhaustive root-gate and scalar table-store cutover model",
    run = function(t)
      compile_and_run_sources(t, t:tmp("lj-t-gc2-root-gate-store-model"),
        { t:path("tests", "t-gc2-root-gate-store-model.c") }, {
        default_cflags = false,
        include_src = true,
        link_luajit = false,
        libs = {},
        cflags = t:with_target_arch_flags(
          "-std=gnu11 -O2 -Wall -Wextra -Werror -pthread")
      })
      print("M3 GC2 root-gate/store exhaustive model passed")
    end
  })

  register({
    name = "m3_state_actor_carrier",
    description = "physical actor identity and packed state-claim authority",
    run = function(t)
      local flags = gc2_test_cflags .. " -DLUA_USE_ASSERT"
      build.with_default_build_restore(t, function()
        build.clean_build(t, { quiet = true, xcflags = flags })
        local fixture_flags, libs = flags, nil
        if jit.os == "Linux" then
          fixture_flags = flags .. " -DLJ_TEST_ACTOR_NO_MALLOC"
          libs = { "-lm", "-ldl", "-pthread", "-Wl,--wrap=malloc" }
        end
        compile_and_run_c(t, t:tmp("lj-t-state-actor-carrier"),
                          "t-state-actor-carrier.c", {
          cflags = fixture_flags, libs = libs,
          timeout = "20s"
        })
      end)
      print("M3 physical actor carrier regression passed")
    end
  })

  register({
    name = "m3_gc2_table_store_guard",
    description = "table-store root guard substrate transition contract",
    run = function(t)
      local flags = gc2_test_cflags ..
                    " -DLJ_TAB_TEST_HELPERS -DLUA_USE_ASSERT"
      build.with_default_build_restore(t, function()
        build.clean_build(t, { quiet = true, xcflags = flags })
        compile_and_run_c(t, t:tmp("lj-t-gc2-table-store-guard"),
                          "t-gc2-table-store-guard.c", {
          cflags = flags,
          timeout = "20s"
        })
      end)
      print("M3 GC2 table-store root guard substrate passed")
    end
  })

  register({
    name = "m3_gc2_public_store_weak_window",
    description = "public scalar stores release weak tokens before retries",
    run = function(t)
      local flags = gc2_test_cflags ..
                    " -DLJ_TAB_TEST_HELPERS -DLUA_USE_ASSERT"
      build.with_default_build_restore(t, function()
        build.clean_build(t, { quiet = true, xcflags = flags })
        compile_and_run_c(t, t:tmp("lj-t-gc2-public-store-weak-window"),
                          "t-gc2-public-store-weak-window.c", {
          cflags = flags,
          timeout = "20s"
        })
      end)
      print("M3 public scalar weak-window regression passed")
    end
  })

  register({
    name = "m3_gc2_sweep_public_table_rescan",
    description = "public SWEEP rescans and observational FINREG membership",
    run = function(t)
      if jit.os ~= "Linux" then
        print("M3 public SWEEP rescan fixture requires Linux linker wrappers")
        return
      end
      local flags = gc2_test_cflags .. " -DLUA_USE_ASSERT"
      build.with_default_build_restore(t, function()
        build.clean_build(t, { quiet = true, xcflags = flags })
        compile_and_run_c(t, t:tmp("lj-t-gc2-sweep-public-table-rescan"),
                          "t-gc2-sweep-public-table-rescan.c", {
          cflags = flags,
          libs = {
            "-lm", "-ldl", os.getenv("PTHREAD") or "-pthread",
            "-Wl,--wrap=lj_ctype_fin_istab"
          },
          timeout = "20s"
        })
      end)
      print("M3 public SWEEP table rescan regression passed")
    end
  })

  register({
    name = "m3_gc2_sweep_leaf_publication",
    description = "SWEEP leaves preserve lifetime without creating graph work",
    run = function(t)
      local flags = gc2_test_cflags .. " -DLUA_USE_ASSERT"
      build.with_default_build_restore(t, function()
        build.clean_build(t, { quiet = true, xcflags = flags })
        compile_and_run_c(t, t:tmp("lj-t-gc2-sweep-leaf-publication"),
                          "t-gc2-sweep-leaf-publication.c", {
          cflags = flags,
          timeout = "30s"
        })
        compile_and_run_c(t, t:tmp("lj-t-gc2-vm-root-transfer"),
                          "t-gc2-vm-root-transfer.c", { cflags = flags, timeout = "30s" })
      end)
      print("M3 SWEEP leaf publication regression passed")
    end
  })

  register({
    name = "m3_gc2_sweep_table_coalescing",
    description = "SWEEP coalescing, persistent overflow proof and paused publisher progress",
    run = function(t)
      if jit.os ~= "Linux" then
        print("M3 SWEEP coalescing protected-memory fixture requires Linux")
        return
      end
      local flags = gc2_test_cflags ..
                    " -DLJ_ARENA_TEST_HELPERS -DLUA_USE_ASSERT"
      build.with_default_build_restore(t, function()
        build.clean_build(t, { quiet = true, xcflags = flags })
        compile_and_run_c(t, t:tmp("lj-t-gc2-sweep-table-coalescing"),
                          "t-gc2-sweep-table-coalescing.c", {
          cflags = flags .. " -DLJ_TEST_WRAP_CALLOC",
          libs = {
            "-lm", "-ldl", os.getenv("PTHREAD") or "-pthread",
            "-Wl,--wrap=calloc"
          },
          timeout = "90s"
        })
      end)
      print("M3 SWEEP table coalescing regression passed")
    end
  })

  register({
    name = "m3_gc2_weak_helper_claim",
    description = "weak bridge helper claims graph ownership and preserves refused work",
    run = function(t)
      if jit.os ~= "Linux" then
        print("M3 weak bridge worker-claim fixture requires Linux")
        return
      end
      local flags = gc2_test_cflags .. " -DLUA_USE_ASSERT -DLUA_USE_APICHECK"
      build.with_default_build_restore(t, function()
        build.clean_build(t, { quiet = true, xcflags = flags })
        compile_and_run_c(t, t:tmp("lj-t-gc2-weak-helper-claim"),
                          "t-gc2-traverse.c", {
          cflags = flags .. " -DLJ_GC2_TEST_WEAK_ONLY -Wno-unused-function",
          timeout = "60s"
        })
      end)
      print("M3 weak bridge worker claim, retry and release passed")
    end
  })

  register({
    name = "m3_gc2_weak_resize_retry",
    description = "weak clear replays array/hash resize generation cutovers",
    run = function(t)
      local flags = gc2_test_cflags .. " -DLUA_USE_ASSERT"
      build.with_default_build_restore(t, function()
        build.clean_build(t, { quiet = true, xcflags = flags })
        compile_and_run_c(t, t:tmp("lj-t-gc2-weak-resize-retry"),
                          "t-gc2-weak-resize-retry.c", {
          cflags = flags,
          timeout = "20s"
        })
      end)
      print("M3 GC2 weak resize replay regression passed")
    end
  })

  register({
    name = "m3_gc2_activation_runtime",
    description = "veto-only typed GC2 activation runtime migration",
    run = function(t)
      make_clean(t)
      make_default(t, { jobs = false })
      compile_and_run_c(t, t:tmp("lj_t-gc2-activation-veto"),
                        "t-gc2-activation-veto.c", {
        cflags = gc2_test_cflags,
        timeout = "60s"
      })
      print("M3 veto-only GC2 activation runtime migration passed")
    end
  })

  register({
    name = "m3_gcflags_atomic",
    description = "concurrent GC header flag read/modify/write regression",
    run = function(t)
      make_clean(t)
      make_default(t, { jobs = false })
      compile_and_run_c(t, t:tmp("lj_t-gcflags-atomic"),
                        "t-gcflags-atomic.c")
      print("M3 atomic GC header flags passed")
    end
  })

  register({
    name = "m3_gc_root_pending",
    description = "per-TG pending GC root publication fixture",
    run = function(t)
      make_clean(t)
      make_default(t, { jobs = false })
      compile_and_run_c(t, t:tmp("lj_t-gc-root-pending"),
                        "t-gc-root-pending.c")
      compile_and_run_c(t, t:tmp("lj_t-gc-root-pending-sweep"),
                        "t-gc-root-pending-sweep.c", { timeout = "30s" })
      if jit.os == "Linux" then
        compile_and_run_c(t, t:tmp("lj_t-coroutine-entry-publication"),
                          "t-coroutine-entry-publication.c", {
          libs = { "-lm", "-ldl", os.getenv("PTHREAD") or "-pthread",
                   "-Wl,--wrap=lj_gc_publishobj_header" },
          timeout = "30s"
        })
      end
      print("M3 pending GC root publication test passed")
    end
  })

  register({
    name = "m3_gc_root_pending_race",
    description = "pending-root load/xchg/CAS activation-race regression",
    run = function(t)
      build.with_default_build_restore(t, function()
        build.build_and_run_c(t, t:tmp("lj_t-gc-root-pending-race"),
                              "t-gc-root-pending-race.c",
                              build.gc2_test_helper_opts({
          jobs = false,
          timeout = "30s"
        }))
        compile_and_run_c(t, t:tmp("lj_t-gc2-independent-readers"),
                          "t-gc2-independent-readers.c", build.gc2_test_helper_opts({
          timeout = "30s"
        }))
      end, { jobs = false })
      print("M3 pending-root activation-race CAS test passed")
    end
  })

  register({
    name = "m3_gc2_no_legacy_runtime",
    description = "GC2-only runtime/shutdown and retired-symbol absence",
    run = function(t)
      build.with_default_build_restore(t, function()
        make_clean(t)
        make_default(t, { jobs = false })
        gc2_retired_symbol_gate(t, {
          t:path("src", "lj_gc.o"),
          t:path("src", "libluajit.a")
        })
        compile_and_run_c(t, t:tmp("lj_t-gc2-no-legacy-runtime"),
                          "t-gc2-no-legacy-runtime.c", {
          timeout = "60s"
        })

        make_clean(t)
        t:make({ "amalg" }, { quiet = true, jobs = false })
        gc2_retired_symbol_gate(t, {
          t:path("src", "ljamalg.o"),
          t:path("src", "libluajit.a")
        })
        compile_and_run_c(t, t:tmp("lj_t-gc2-no-legacy-runtime-amalg"),
                          "t-gc2-no-legacy-runtime.c", {
          timeout = "60s"
        })
      end, { jobs = false })
    end
  })

  register({
    name = "m3_gc2_internal_allocator_only",
    description = "platform allocator policy in default and sysmalloc builds",
    run = function(t)
      local sysmalloc = "-DLUAJIT_USE_SYSMALLOC -DLUA_USE_APICHECK"
      local source = "t-gc2-internal-allocator-only.c"
      local pthread
      if jit.os == "Linux" and jit.arch == "x64" then
        source = "t-allocator-embedding.c"
        pthread = os.getenv("PTHREAD") or "-pthread"
      end
      make_clean(t)
      make_default(t, { jobs = false })
      compile_and_run_c(t, t:tmp("lj_t-gc2-allocator-policy"), source, {
        cflags = pthread,
        timeout = "60s"
      })
      build.with_default_build_restore(t, function()
        make_clean(t)
        make_default(t, {
          jobs = false,
          args = { "XCFLAGS=" .. sysmalloc }
        })
        compile_and_run_c(t,
                          t:tmp("lj_t-gc2-allocator-policy-sysmalloc"),
                          source, {
          cflags = pthread and sysmalloc .. " " .. pthread or sysmalloc,
          timeout = "60s"
        })
      end, { jobs = false })
    end
  })

  register({
    name = "m3_gc2_worker_scheduler",
    description = "staged GC2 parked-worker scheduler behavior and fixtures",
    run = function(t)
      local pthread = os.getenv("PTHREAD") or "-pthread"
      make_clean(t)
      make_default(t, { jobs = false })

      compile_and_run_c(t, t:tmp("lj_t-gc2-worker-scheduler"),
                        "t-gc2-worker-scheduler.c", {
        cflags = gc2_test_cflags,
        libs = {
          "-lm", "-ldl", pthread,
          "-Wl,--wrap=pthread_create", "-Wl,--wrap=pthread_join"
        }
      })
      if jit.os == "Linux" and jit.arch == "x64" then
        compile_and_run_c(t, t:tmp("lj_t-gc2-worker-control"),
                          "t-gc2-worker-control.c", {
          libs = { "-lm", "-ldl", pthread, "-Wl,--wrap=pthread_create",
                   "-Wl,--wrap=pthread_join", "-Wl,--wrap=lj_trace_flushall_hs_noevent",
                   "-Wl,--wrap=lj_jit_token_acquire_wait" },
          timeout = "30s"
        })
        compile_and_run_c(t, t:tmp("lj_t-gc2-worker-queues"),
                          "t-gc2-worker-queues.c", {
          libs = { "-lm", "-ldl", pthread,
                   "-Wl,--wrap=lj_mem_new_tg_nothrow", "-Wl,--wrap=lj_mem_free" },
          timeout = "30s"
        })
      end
      run_luajit_script_jit_modes(t, "t-gc-workers.lua")

      print("M3 GC2 worker scheduler test passed")
    end
  })

  register({
    name = "m3_gc2_worker_sweep_bridge",
    description = "workers finish SWEEP preparation and retain native action lifetime during stop",
    run = function(t)
      if jit.os ~= "Linux" or jit.arch ~= "x64" then
        print("M3 worker SWEEP fixtures require Linux x64 and GNU ld wrapping")
        return
      end
      local opts = build.trace_helper_opts()
      build.clean_build(t, opts)
      local env = {
        LUA_PATH = t:path("src", "?.lua") .. ";;",
        RETENTION_JIT = "0"
      }
      local function run(name, modes, wraps, timeout)
        local out = t:tmp("lj_" .. name)
        local libs = { "-Wl,-E", "-lm", "-ldl", os.getenv("PTHREAD") or "-pthread" }
        for _, symbol in ipairs(wraps or {}) do
          libs[#libs + 1] = "-Wl,--wrap=" .. symbol
        end
        t:cc(out, { t:path("tests", name .. ".c") }, {
          cflags = "-g -Wall -Wextra -Werror " .. opts.cflags,
          link_luajit = true, libs = libs
        })
        for _, mode in ipairs(modes) do
          local argv = { out }
          for _, value in ipairs(mode) do argv[#argv + 1] = value end
          t:run(argv, { env = env, timeout = timeout or "35s" })
        end
      end
      local stop_modes = {}
      for action = 0, 1 do
        for workers = 1, 2 do
          for api = 0, 1 do
            stop_modes[#stop_modes + 1] = {
              tostring(action), tostring(workers), tostring(api)
            }
          end
        end
      end
      local resumable = "lj_safepoint_resumable_epoch_try"
      local scan = "lj_gc2_scan_cycle_owner_tg_roots_native_parked"
      local prepare = "lj_arena_alloc_prepare_sweep_kind"
      run("t-gc2-sweep-step-close", { {} })
      run("t-gc2-sweep-quantum", { {} })
      run("t-gc2-sweep-deferred-debt", { {} })
      run("t-gc2-auto-sweep-start", {
        {}, { "reset" }, { "roots" }, { "pool-reset" }, { "pool-roots" },
        { "pool-reset", "stop" }, { "pool-roots", "stop" },
        { "grace1" }, { "grace2" }, { "pool-grace1" }, { "pool-grace2" },
        { "restart-grace" }, { "pool-restart-grace" },
        { "late-roots" }, { "pool-late-roots" },
        { "pool-reset", "publish" }, { "pool-roots", "publish" },
        { "close-flush" }, { "close-idle" }, { "close-gen" },
        { "pool-close-flush" }, { "pool-close-idle" }, { "pool-close-gen" },
        { "pool-close-flush", "stop" }, { "pool-close-idle", "stop" }
      }, {
        "lj_safepoint_handshake", resumable, "lj_str_gc2_sweep_step",
        "lj_str_gc2_sweep_finish"
      })
      run("t-gc2-idle-policy-setter", { {} })
      run("t-gc2-idle-string-step", { {}, { "pool" }, { "pool-native" } }, {
        "lj_str_gc2_reclaim_checkpoint"
      })
      run("t-worker-bridge-stop", stop_modes, { resumable })
      run("t-worker-bridge-detach", { { "0" }, { "1" } }, {
        resumable, "lj_gc2_flush_ssb_detach", scan, prepare
      })
      run("t-worker-bridge-consumed", { { "0" }, { "1" } }, {
        resumable, "lj_native_leave_tg", "lj_tg_detach", scan, prepare
      })
      run("t-worker-bridge-quiet", { { "1" }, { "2" } }, {
        resumable, "lj_gc_sweep_gc2_unmarked"
      })
      local automatic_modes = {}
      for peer = 0, 1 do
        for _, workers in ipairs({ 0, 2 }) do
          automatic_modes[#automatic_modes + 1] = {
            "0", tostring(peer), tostring(workers), t:path("tests", "peer-control.lua")
          }
        end
      end
      run("t-string-retention", automatic_modes, {}, "50s")
      print("M3 worker SWEEP completion and native action lifetime passed")
    end
  })

  register({
    name = "m3_gc2_constructor_defer",
    description = "retained constructors defer collection while other TGs receive sweep turns",
    run = function(t)
      if jit.os ~= "Linux" or jit.arch ~= "x64" then
        print("M3 constructor deferral fixtures require Linux x64")
        return
      end
      local flags = table.concat({
        "-DLUA_USE_APICHECK", "-DLUA_USE_ASSERT", "-DLJ_FUNC_TEST_HELPERS",
        "-DLJ_GC2_TEST_HELPERS", "-DLJ_TAB_TEST_HELPERS", "-DLJ_ARENA_TEST_HELPERS",
        "-DLJ_TRACE_TEST_HELPERS", "-DLJ_XSAVE_TEST_HELPERS",
        "-DLJ_UDATA_TEST_HELPERS", "-DLJ_STR_TEST_HELPERS"
      }, " ")
      local env = {
        LUA_PATH = t:path("src", "?.lua") .. ";" ..
                   t:path("tests", "lib", "?.lua") .. ";;"
      }
      build.with_default_build_restore(t, function()
        build.clean_build(t, { xcflags = flags })
        local function run(name, modes)
          local out = t:tmp("lj_" .. name)
          t:cc(out, { t:path("tests", name .. ".c") }, {
            cflags = flags, link_luajit = true,
            libs = { "-Wl,-E", "-lm", "-ldl", os.getenv("PTHREAD") or "-pthread" }
          })
          for _, mode in ipairs(modes) do
            local argv = { out }
            for _, value in ipairs(mode) do argv[#argv + 1] = value end
            t:run(argv, {
              env = env, timeout = name == "t-func-construction-anchor" and "20s" or "60s"
            })
          end
        end
        run("t-func-construction-anchor", { {} })
        run("t-gc2-constructor-defer", { { "publish" }, { "cancel" }, { "automatic" } })
        run("t-gc2-constructor-mixed", { { "0", "1" }, { "2", "1" } })
        run("t-gc2-constructor-fairness", {
          { "0", "1", "1" }, { "0", "3", "1" }, { "0", "3", "64" },
          { "2", "3", "64" }, { "0", "3", "1", "detach" }
        })
      end)
      print("M3 constructor retention, deferral and TG fairness passed")
    end
  })

  register({
    name = "m3_gc2_auto_control",
    description = "automatic requests and public STOP/RESTART survive attachment and finalizers",
    run = function(t)
      if jit.os ~= "Linux" or jit.arch ~= "x64" then
        print("M3 automatic-control overlap fixtures require Linux x64")
        return
      end
      make_clean(t)
      make_default(t, { jobs = false })
      local pthread = os.getenv("PTHREAD") or "-pthread"
      local env = {
        LUA_PATH = t:path("src", "?.lua") .. ";" ..
                   t:path("tests", "lib", "?.lua") .. ";;",
        RETENTION_JIT = "0"
      }
      local function compile(name, wrapper)
        local out = t:tmp("lj_" .. name)
        local libs = { "-Wl,-E", "-lm", "-ldl", pthread }
        if wrapper then libs[#libs + 1] = "-Wl,--wrap=" .. wrapper end
        t:cc(out, { t:path("tests", name .. ".c") }, {
          cflags = "-g", link_luajit = true, libs = libs
        })
        return out
      end
      local stop = compile("t-stop-first-attach", "lj_vm_cpcall")
      t:run({ stop }, { env = env, timeout = "25s" })
      local numeric = compile("t-auto-restart-numeric-max")
      t:run({ numeric }, { env = env, timeout = "25s" })

      -- These two schedules single-step the GCC threshold-store paths.
      -- Clang retains the first-live STOP and sequential attachment coverage.
      local macros = t:tmp("lj_auto-control-compiler-macros.txt")
      t:run(t.compiler .. " -dM -E -x c /dev/null > " ..
            utils.shell_quote(macros), { quiet = true, timeout = "25s" })
      local definitions = utils.read_file(macros)
      if definitions:find("#define __GNUC__ ", 1, true) and
         not definitions:find("#define __clang__ ", 1, true) then
        local first = compile("t-restart-first-attach", "lj_vm_cpcall")
        local last = compile("t-restart-last-detach")
        t:run({ first }, { env = env, timeout = "25s" })
        t:run({ last }, { env = env, timeout = "25s" })
      end

      local finalizers = compile("t-auto-finalizer-controls-v3")
      for peer = 0, 1 do
        for inner_error = 0, 1 do
          for outer_error = 0, 1 do
            for outer_stop = 0, 1 do
              t:run({ finalizers, tostring(peer), tostring(inner_error),
                      tostring(outer_error), tostring(outer_stop), "1" }, {
                env = env, timeout = "25s"
              })
            end
          end
        end
      end
      local major = compile("t-gc-finalizer-major",
                            "lj_tg_root_anchor_reserve_nothrow")
      t:run({ major }, { env = env, timeout = "30s" })
      for _, script in ipairs({ "t-gc-reentrant-finalizers.lua",
                                "t-m8-finalizer-spawn-live.lua",
                                "t-finalizer-spawn-query-enabled.lua" }) do
        run_luajit_script_jit_modes(t, script, nil, {
          env = env, timeout = "40s"
        })
      end

      local control = compile("t-auto-controls-v2", "lj_native_enter")
      local function run_control(mode, boundary, peer)
        t:run({ control, tostring(mode), tostring(boundary), tostring(peer),
                "0", t:path("tests", "peer-control.lua"),
                t:path("tests", "control-boundaries.lua") }, {
          env = env, timeout = "50s"
        })
      end
      for boundary = 0, 5 do run_control(0, boundary, 1) end
      for _, mode in ipairs({ 1, 3, 4 }) do
        for peer = 0, 1 do run_control(mode, 0, peer) end
      end
      run_control(2, 0, 1)
      print("M3 automatic GC control and finalizer query passed")
    end
  })

  register({
    name = "m3_gc2_mark_activation_progress",
    description = "ordinary allocation resumes while a managed owner delays MARK or WEAK",
    run = function(t)
      local pthread = os.getenv("PTHREAD") or "-pthread"
      make_default(t, { jobs = false })
      compile_and_run_c(t, t:tmp("lj_t-gc2-auto-mark-activation"),
                        "t-gc2-auto-mark-activation.c", {
        libs = { "-lm", "-ldl", pthread },
        timeout = "25s"
      })
    end
  })

  register({
    name = "m3_gc2_mark_close_progress",
    description = "paused GC owner does not block automatic MARK close or spin workers",
    run = function(t)
      local pthread = os.getenv("PTHREAD") or "-pthread"
      make_default(t, { jobs = false })
      compile_and_run_c(t, t:tmp("lj_t-gc2-mark-close-progress"),
                        "t-gc2-mark-close-progress.c", {
        libs = {
          "-lm", "-ldl", pthread,
          "-Wl,--wrap=lj_native_enter", "-Wl,--wrap=lj_thr_retry_yield"
        },
        timeout = "20s"
      })
    end
  })

  register({
    name = "m3_gc_active_thread_roots",
    description = "active thread GC roots and explicit GC assistance",
    run = function(t)
      make_clean(t)
      make_default(t, { jobs = false })
      compile_and_run_c(t, t:tmp("lj_t-gc-active-collect-assist"),
                        "t-gc-active-collect-assist.c", {
        cflags = gc2_test_cflags
      })
      run_luajit_script_jit_modes(t, "t-gc-active-thread-roots.lua", nil,
                                  { timeout = "60s" })
      runtime.luajit_script(t, "t-gc2-sweep-active-reader.lua", nil,
                            { timeout = "30s" })
      print("M3 active thread root GC regression passed")
    end
  })

  register({
    name = "m3_darwin_gc2_runtime",
    description = "Darwin huge-tail lifetime and real remote-root completion waits",
    run = function(t)
      if jit.os ~= "OSX" or jit.arch ~= "arm64" then
        print("M3 Darwin GC2 runtime fixtures require native macOS ARM64")
        return
      end
      local base = "-DLUAJIT_MT_ARM64_BOOTSTRAP -DLUA_USE_ASSERT"
      local flags = base .. " -DLUAJIT_MT_ARM64_JIT_EXPERIMENTAL" ..
        " -DLJ_GC2_TEST_HELPERS -DLJ_ARENA_TEST_HELPERS"
      local restore = base .. (jit.opt and
        " -DLUAJIT_MT_ARM64_JIT_EXPERIMENTAL" or " -DLUAJIT_DISABLE_JIT")
      build.with_default_build_restore(t, function()
        build.clean_build(t, { xcflags = flags })
        compile_and_run_c(t, t:tmp("lj_t-safepoint-consumed-wake-darwin"),
          "t-safepoint-consumed-wake.c", { cflags = flags, timeout = "25s" })
        compile_and_run_c(t, t:tmp("lj_t-arena-huge-tail-darwin"), {
          t:path("tests", "t-arena-huge-tail.c"),
          t:path("tests", "lib", "arena_huge_tail_darwin.c")
        }, { cflags = flags, timeout = "60s" })
        local exe = t:tmp("lj_t-remote-completion-darwin")
        t:cc(exe, {
          t:path("tests", "t-safepoint-remote-root-completion.c"),
          t:path("tests", "lib", "safepoint_completion_darwin.c")
        }, { cflags = flags, link_luajit = true,
             libs = { "-lm", "-ldl", "-pthread" } })
        for mode = 0, 5 do t:run({ exe, tostring(mode) }, { timeout = "25s" }) end
        compile_and_run_c(t, t:tmp("lj_t-native-duplicate-darwin"), {
          t:path("tests", "t-safepoint-local-native-duplicate.c"),
          t:path("tests", "lib", "safepoint_completion_darwin.c"),
          t:path("tests", "lib", "gc2_native_duplicate_darwin.c")
        }, { cflags = flags, timeout = "25s" })
        exe = t:tmp("lj_t-native-root-hold-darwin")
        t:cc(exe, {
          t:path("tests", "t-safepoint-native-root-hold.c"),
          t:path("tests", "lib", "safepoint_root_hold_darwin.c")
        }, { cflags = flags, link_luajit = true,
             libs = { "-lm", "-ldl", "-pthread" } })
        for mode = 0, 3 do t:run({ exe, tostring(mode) }, { timeout = "25s" }) end
      end, { xcflags = restore })
      print("M3 Darwin huge-tail, remote completion and native root holds passed")
    end
  })

  register({
    name = "m3_safepoint_native_completion",
    description = "remote owner-root completion and retained local/scanner holds",
    run = function(t)
      if jit.os ~= "Linux" or jit.arch ~= "x64" then
        print("M3 native completion fixtures require Linux/x64 and GNU ld wrapping")
        return
      end
      local flags = gc2_test_cflags .. " -DLUA_USE_ASSERT"
      build.with_default_build_restore(t, function()
        build.clean_build(t, { xcflags = flags })
        local fixtures = {
          { name = "t-safepoint-consumed-wake", modes = { false, "clear" }, wraps = {} },
          { name = "t-safepoint-remote-root-completion", modes = { "0", "1", "2", "3", "4", "5" },
            wraps = { "lj_gc2_scan_cycle_owner_tg_roots_native_parked" } },
          { name = "t-safepoint-local-native-duplicate", modes = { false },
            wraps = { "lj_gc2_scan_cycle_owner_tg_roots_native_parked", "lj_lex_gc2_markroots" } },
          { name = "t-safepoint-native-root-hold", modes = { "0", "1", "2", "3" },
            wraps = { "lj_gc2_scan_cycle_owner_tg_roots_native_parked",
                      "lj_gc2_scan_cycle_global_roots", "lj_gc2_flush_ssb" } }
        }
        for _, fixture in ipairs(fixtures) do
          local exe = t:tmp("lj_" .. fixture.name)
          local libs = { "-lm", "-ldl", "-pthread" }
          for _, symbol in ipairs(fixture.wraps) do
            libs[#libs + 1] = "-Wl,--wrap=" .. symbol
          end
          t:cc(exe, { t:path("tests", fixture.name .. ".c") }, {
            cflags = flags, link_luajit = true, libs = libs
          })
          for _, mode in ipairs(fixture.modes) do
            local argv = { exe }
            if mode then argv[#argv + 1] = mode end
            t:run(argv, { timeout = "25s" })
          end
        end
      end)
      print("M3 remote completion and required native holds passed")
    end
  })

  register({
    name = "m3_safepoint_handshake",
    description = "C-level safepoint handshake fixture",
    run = function(t)
      local pthread = os.getenv("PTHREAD") or "-pthread"
      local loadlib_so = build_loadlib_stopreq_so(t)

      make_clean(t)
      make_default(t)
      compile_and_run_c(t, t:tmp("lj_t_safepoint_handshake"),
                        "t-safepoint-handshake.c", {
        cflags = { gc2_test_cflags, pthread },
        pthread = pthread,
        env = { LJ_LOADLIB_STOPREQ_SO = loadlib_so }
      })
      compile_and_run_c(t, t:tmp("lj_t-safepoint-independent-states"),
                        "t-safepoint-independent-states.c", {
        pthread = pthread, timeout = "30s"
      })

      print("M3 safepoint handshake tests passed")
    end
  })

  register({
    name = "m3_vmevent_native_stdio",
    description = "VM-event failure reporting uses native stdio boundary",
    run = function(t)
      local out = t:tmp("lj_m3_vmevent_native_stdio.out")
      t:build({ quiet = true })
      compile_and_run_c(t, t:tmp("lj_t-vmevent-native-stopreq"),
                        "t-vmevent-native-stopreq.c", { timeout = "20s" })
      capture_luajit(t, { "-e", vmevent_native_stdio_smoke() }, out, {
        stderr_to_stdout = true
      })
      checks.assert_output_all_contains("VM-event native stdio output",
                                        t:read(out), {
        "VM handler failed: ",
        "vmevent native stdio smoke"
      }, "captured output")
      print("M3 VM-event native stdio behavior passed")
    end
  })

  register({
    name = "m3_vm_safepoint",
    description = "focused x64 VM safepoint poll fixture",
    run = function(t)
      make_clean(t)
      make_default(t)
      compile_and_run_c(t, t:tmp("lj_t_vm_safepoint"),
                        "t-vm-safepoint.c", { timeout = "20s" })
    end
  })

  register({
    name = "m3_interp_stock_joff",
    description = "interpreter-only stock LuaJIT suite under -joff",
    run = function(t)
      make_default(t, { jobs = false })
      runtime.run_stock(t, { "-joff", "test.lua", "--quiet" }, {
	timeout = "240s"
      })
      print("M3 interpreter-only stock suite passed under -joff")
    end
  })

  register({
    name = "m3_gc2_small_lease_span",
    description = "small allocation minimum leases preserve full spans and deferred frees",
    run = function(t)
      t:build({ quiet = true })
      compile_and_run_c(t, t:tmp("lj_t-gc2-small-lease-span"),
                        "t-gc2-small-lease-span.c", { timeout = "30s" })
    end
  })

  register({
    name = "m3_gc2_sweep_edge_lease",
    description = "SWEEP TValue edges reuse exact admission through marking and retry",
    run = function(t)
      if jit.os ~= "Linux" then
        print("M3 SWEEP edge admission fixture requires Linux linker wrappers")
        return
      end
      local flags = gc2_test_cflags .. " -DLUA_USE_ASSERT"
      build.with_default_build_restore(t, function()
        build.build_and_run_c(t, t:tmp("lj_t-gc2-sweep-edge-lease"),
                              "t-gc2-sweep-edge-lease.c",
                              build.gc2_test_helper_opts({
          jobs = false,
          xcflags = flags,
          cflags = flags,
          libs = {
            "-lm", "-ldl", os.getenv("PTHREAD") or "-pthread",
            "-Wl,--wrap=lj_arena_rescue_enter",
            "-Wl,--wrap=lj_arena_hugetab_rescue_enter",
            "-Wl,--wrap=lj_arena_hugetab_reader_cdata_range_acquire",
            "-Wl,--wrap=lj_arena_hugetab_mark_cdata_range_reader_acquire",
            "-Wl,--wrap=lj_arena_hugetab_mark",
            "-Wl,--wrap=lj_arena_hugetab_reader_release"
          },
          timeout = "30s"
        }))
        compile_and_run_c(t, t:tmp("lj_t-gc2-huge-reader-sweep"),
                          "t-gc2-huge-reader-sweep.c", {
          cflags = flags, timeout = "30s"
        })
        compile_and_run_c(t, t:tmp("lj_t-gc2-retained-reader"),
                          "t-gc2-retained-reader.c", {
          cflags = flags, timeout = "30s",
          libs = { "-lm", "-ldl", os.getenv("PTHREAD") or "-pthread",
                   "-Wl,--wrap=lj_str_gc2_sweep_step",
                   "-Wl,--wrap=lj_str_gc2_sweep_finish" }
        })
      end, { jobs = false })
    end
  })

  register({
    name = "m3_gc2_recovery",
    description = "GC2 allocation-free no-drop recovery and replay protocol",
    run = function(t)
      local paranoia_flags = gc2_test_cflags .. " " ..
        build.gc2_paranoia_flags
      build.with_default_build_restore(t, function()
        build.build_and_run_c(t, t:tmp("lj_t-gc2-recovery"),
                              "t-gc2-recovery.c",
                              build.gc2_test_helper_opts({
          jobs = false,
          timeout = "60s"
        }))

        build.clean_build(t, {
          jobs = false,
          quiet = true,
          xcflags = paranoia_flags
        })
        compile_and_run_c(t, t:tmp("lj_t-gc2-recovery-paranoia"),
                          "t-gc2-recovery.c", {
          cflags = paranoia_flags,
          timeout = "60s"
        })
      end, { jobs = false })
      print("M3 GC2 no-drop recovery protocol passed")
    end
  })

  register({
    name = "m3_gc2_paranoia",
    description = "GC2 paranoia build, oracle fixtures, and stock tests",
    run = function(t)
      build.with_default_build_restore(t, function()
        make_default(t, {
          args = { "XCFLAGS=" .. build.gc2_paranoia_flags }
        })
        run_c_fixtures(t, {
          "t-gc2-paranoia",
          "t-gc2-phase",
          "t-gc2-markbits",
          "t-gc2-traverse"
        }, {
          output_suffix = "_paranoia",
          cflags = build.gc2_paranoia_flags
        })
        runtime.run_stock(t, { "test.lua", "--quiet" })

        make_clean(t)
        make_default(t, {
          args = {
            "BUILDMODE=static",
            "XCFLAGS=" .. build.gc2_paranoia_nojit_flags
          }
        })
        runtime.run_stock(t, { "test.lua", "--quiet", "-jit" })
      end)
    end
  })

  register({
    name = "m3_gc2_scaffold",
    description = "focused M3 GC2 scaffold tests and dependent gates",
    deps = m3_scaffold_deps,
    run = function(t)
      make_clean(t)
      make_default(t, {
        jobs = false,
        args = { "XCFLAGS=" .. gc2_test_cflags }
      })

      run_c_fixtures(t, {
        "t-gcflags-atomic",
        "t-gc2-phase",
        "t-gc2-markbits",
        "t-gc2-traverse"
      }, {
        cflags = gc2_test_cflags
      })

      utils.run_case(cases, t, "m3_gc2_markword_token_model")
      utils.run_case(cases, t, "m3_gc2_sweep_public_table_rescan")
      utils.run_case(cases, t, "m3_gc2_sweep_leaf_publication")
      utils.run_case(cases, t, "m3_gc2_sweep_table_coalescing")
      utils.run_case(cases, t, "m3_gc2_weak_helper_claim")
      utils.run_case(cases, t, "m3_gc2_recovery")
      utils.run_case(cases, t, "m3_gc2_sweep_edge_lease")
      utils.run_case(cases, t, "m3_gc2_worker_scheduler")
      utils.run_case(cases, t, "m3_gc2_worker_sweep_bridge")
      utils.run_case(cases, t, "m3_gc2_constructor_defer")
      utils.run_case(cases, t, "m3_gc2_mark_activation_progress")
      utils.run_case(cases, t, "m3_gc2_mark_close_progress")
      utils.run_case(cases, t, "m3_gc_active_thread_roots")
      utils.run_case(cases, t, "m3_safepoint_handshake")
      utils.run_case(cases, t, "m3_vm_safepoint")
      utils.run_case(cases, t, "m3_interp_stock_joff")
      utils.run_case(cases, t, "m3_gc2_paranoia")
      runtime.run_lua_test_case(t, "m2_arena_all")

      make_clean(t)
      make_default(t, { jobs = false })
      make_clean(t)
      t:make({ "amalg" }, { quiet = true, jobs = false })

      run_lua_test_case(t, "m0_matrix")
      print("M3 GC2 scaffold tests passed")
    end
  })
end
