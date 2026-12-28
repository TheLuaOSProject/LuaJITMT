local build = require("suite_build")
local runtime = require("suite_runtime")

local build_and_run_c = build.build_and_run_c
local compile_and_run_sources = build.compile_and_run_sources

local M2_ORDER = {
  "m2_arena_bitmap",
  "m2_arena_publication",
  "m2_arena_map",
  "m2_arena_alloc",
  "m2_allocator_embedding",
  "m2_arena_bin_capacity",
  "m2_arena_rebuild_bump",
  "m2_arena_plain_late",
  "m2_arena_plain_progress",
  "m2_arena_plain_shrink",
  "m2_arena_worker_reap_retry",
  "m2_arena_worker_storage",
  "m2_arena_hugetab",
  "m2_arena_huge_tail",
  "m2_arena_sweep",
  "m2_arena_empty_reclaimed",
  "m2_arena_empty_reclaimed_runtime",
  "m2_arena_state",
  "m2_arena_gcmark",
  "m2_arena_gcverify",
  "m2_arena_gcclose",
  "m2_arena_gcsweep",
  "m2_arena_gcphase"
}

local function arena_sources(t, cfile)
  return {
    t:path("tests", cfile),
    t:path("tests", "arena/t-arena-tls-stub.c"),
    t:path("src", "lj_arena.c"),
    t:path("src", "lj_prng.c")
  }
end

local function run_standalone_fixture(t, out, cfile)
  compile_and_run_sources(t, out, arena_sources(t, cfile), {
    cflags = "-DLUAJIT_SECURITY_PRNG=0",
    link_luajit = false,
    libs = {}
  })
end

local function run_luajit_fixture(t, out, cfile, opts)
  opts = opts or {}
  opts.pthread = false
  if opts.clean == nil then opts.clean = true end
  if opts.quiet == nil then opts.quiet = true end
  build_and_run_c(t, out, cfile, opts)
end

return function(add)
  add({
    name = "m2_arena_bitmap",
    description = "arena bitmap scaffold C fixture",
    run = function(t)
      run_standalone_fixture(t, t:tmp("lj_t_arena_bitmap"),
                             "arena/t-arena-bitmap.c")
    end
  })

  add({
    name = "m2_arena_publication",
    description = "arena header/mark-before-block publication regression",
    run = function(t)
      local pthread = os.getenv("PTHREAD") or "-pthread"
      local out = t:tmp("lj_t_arena_publication")
      compile_and_run_sources(t, out .. ".publication",
        arena_sources(t, "arena/t-arena-publication.c"), {
        cflags = "-DLUAJIT_SECURITY_PRNG=0 " .. pthread,
        link_luajit = false,
        libs = { pthread }
      })
      compile_and_run_sources(t, out .. ".remote_pending",
        arena_sources(t, "arena/t-arena-remote-pending.c"), {
        cflags = "-DLUAJIT_SECURITY_PRNG=0 -DLJ_ARENA_TEST_HELPERS " ..
                 pthread,
        link_luajit = false,
        libs = { pthread }
      })
    end
  })

  add({
    name = "m2_arena_map",
    description = "arena mmap and huge-object scaffold C fixtures",
    run = function(t)
      local out = t:tmp("lj_t_arena_map")
      run_standalone_fixture(t, out .. ".map", "arena/t-arena-map.c")
      run_standalone_fixture(t, out .. ".huge", "arena/t-arena-huge.c")
    end
  })

  add({
    name = "m2_arena_alloc",
    description = "arena allocation, reallocation, and allocf C fixtures",
    run = function(t)
      local out = t:tmp("lj_t_arena_alloc")
      run_standalone_fixture(t, out .. ".alloc", "arena/t-arena-alloc.c")
      run_standalone_fixture(t, out .. ".realloc", "arena/t-arena-realloc.c")
      run_standalone_fixture(t, out .. ".allocf", "arena/t-arena-allocf.c")
    end
  })

  add({
    name = "m2_allocator_embedding",
    description = "allocator bootstrap, replacement, parallel callbacks and directory failures",
    run = function(t)
      if jit.os ~= "Linux" or jit.arch ~= "x64" then return end
      build_and_run_c(t, t:tmp("lj_t_allocator_embedding"),
                      "arena/t-allocator-embedding.c", { timeout = "30s" })
      build.compile_and_run_c(t, t:tmp("lj_t_arena_directory_oom"),
                              "arena/t-arena-directory-oom.c", {
        timeout = "30s",
        libs = { "-lm", "-ldl", "-pthread", "-Wl,--wrap=lj_arena_hugetab_init" }
      })
    end
  })

  add({
    name = "m2_arena_worker_reap_retry",
    description = "restored Lua allocation retries detached worker reclamation",
    run = function(t)
      if jit.os ~= "Linux" or jit.arch ~= "x64" then return end
      build_and_run_c(t, t:tmp("lj_t_tg_reap_alloc_retry"),
                      "threading/t-tg-reap-alloc-retry.c", {
        timeout = "30s",
        libs = { "-lm", "-ldl", "-pthread", "-Wl,--wrap=lj_safepoint_vm_checkpoint" }
      })
    end
  })

  add({
    name = "m2_arena_worker_storage",
    description = "cross-thread growth and detached worker storage while a peer remains live",
    run = function(t)
      if jit.os ~= "Linux" or jit.arch ~= "x64" then return end
      build.build_default(t)
      build.run_c_fixtures(t, { "arena/t-arena-foreign-grow", "threading/t-thread-live-slots" },
                           { timeout = "30s" })
      local function run_embedding_hosts(out, timeout)
        for _, host in ipairs({ "independent", "joined" }) do
          t:run({ out }, { env = { LJ_TEST_STORAGE_HOST = host, POOL = "0",
                                   JIT = "off" }, timeout = timeout })
          t:run({ out }, { env = { LJ_TEST_STORAGE_HOST = host, POOL = "2",
                                   JIT = "on", SPIN = "1" }, timeout = timeout })
        end
      end
      local auto = t:tmp("threading/t-tg-auto-reap")
      t:cc(auto, { t:path("tests", "threading/t-tg-auto-reap.c") },
           { link_luajit = true, libs = { "-lm", "-ldl", "-pthread" } })
      for _, pool in ipairs({ "0", "2" }) do
        for _, jit_mode in ipairs({ "off", "on" }) do
          t:run({ auto }, { env = { POOL = pool, JIT = jit_mode }, timeout = "60s" })
        end
        t:run({ auto }, { env = { POOL = pool, JIT = "on", SPIN = "1" },
                          timeout = "60s" })
      end
      run_embedding_hosts(auto, "60s")
      for _, name in ipairs({ "arena/t-arena-dead-plain", "threading/t-tg-dead-empty-live" }) do
        local out = t:tmp(name)
        local opts = { env = { POOL = "0" }, timeout = "30s",
                       libs = { "-lm", "-ldl", "-pthread", "-Wl,--wrap=munmap" } }
        build.compile_and_run_c(t, out, name .. ".c", opts)
        t:run({ out }, { env = { POOL = "2" }, timeout = "30s" })
        if name == "threading/t-tg-dead-empty-live" then
          run_embedding_hosts(out, "30s")
          for _, pool in ipairs({ "0", "2" }) do
            for _, jit_mode in ipairs({ "off", "on" }) do
              t:run({ out }, { env = { POOL = pool, SPIN = "1", JIT = jit_mode },
                               timeout = "30s" })
            end
          end
        end
      end
    end
  })

  add({
    name = "m2_arena_bin_capacity",
    description = "long free bins retain capacity and expose fitting tail runs",
    run = function(t)
      if jit.os ~= "Linux" then return end
      local pthread = os.getenv("PTHREAD") or "-pthread"
      compile_and_run_sources(t, t:tmp("lj_t_arena_bin_capacity"),
        arena_sources(t, "arena/t-arena-bin-capacity.c"), {
        cflags = "-DLUAJIT_SECURITY_PRNG=0 -DLJ_ARENA_TEST_HELPERS " .. pthread,
        link_luajit = false,
        libs = { pthread }, timeout = "120s"
      })
    end
  })

  add({
    name = "m2_arena_rebuild_bump",
    description = "rebuild preserves free capacity outside the private bump window",
    run = function(t)
      if jit.os ~= "Linux" then return end
      local pthread = os.getenv("PTHREAD") or "-pthread"
      compile_and_run_sources(t, t:tmp("lj_t_arena_rebuild_bump"),
        arena_sources(t, "arena/t-arena-rebuild-bump.c"), {
        cflags = "-DLUAJIT_SECURITY_PRNG=0 -DLJ_ARENA_TEST_HELPERS " .. pthread,
        link_luajit = false,
        libs = { pthread }, timeout = "120s"
      })
    end
  })

  add({
    name = "m2_arena_plain_late",
    description = "plain storage frees wait for readers and then permit bounded reuse",
    run = function(t)
      if jit.os ~= "Linux" then return end
      local flags = "-DLJ_ARENA_TEST_HELPERS -DLUA_USE_ASSERT"
      build.with_default_build_restore(t, function()
        build.clean_build(t, { quiet = true, xcflags = flags })
        build.compile_and_run_c(t, t:tmp("lj_t-arena-plain-late"),
                               "arena/t-arena-plain-late.c", {
          cflags = flags, timeout = "65s",
          libs = { "-lm", "-ldl", os.getenv("PTHREAD") or "-pthread" }
        })
      end)
    end
  })

  add({
    name = "m2_arena_plain_progress",
    description = "unrelated raw readers and bin allocations progress through paused plain writers",
    run = function(t)
      if jit.os ~= "Linux" then return end
      local pthread = os.getenv("PTHREAD") or "-pthread"
      compile_and_run_sources(t, t:tmp("lj_t_arena_plain_bin_progress"),
        arena_sources(t, "arena/t-arena-plain-bin-progress.c"), {
        cflags = "-DLUAJIT_SECURITY_PRNG=0 -DLJ_ARENA_TEST_HELPERS " .. pthread,
        link_luajit = false,
        libs = { pthread }, timeout = "65s"
      })
      local flags = "-DLJ_ARENA_TEST_HELPERS -DLUA_USE_ASSERT"
      build.with_default_build_restore(t, function()
        build.clean_build(t, { quiet = true, xcflags = flags })
        build.compile_and_run_c(t, t:tmp("lj_t_arena_plain_progress"),
                               "arena/t-arena-plain-progress.c", {
          cflags = flags, timeout = "65s", libs = { "-lm", "-ldl", pthread }
        })
      end)
    end
  })

  add({
    name = "m2_arena_plain_shrink",
    description = "plain shrink preserves readers without allocation and recovers its full extent",
    run = function(t)
      if jit.os ~= "Linux" then return end
      local flags = "-DLJ_ARENA_TEST_HELPERS -DLUA_USE_ASSERT"
      build.with_default_build_restore(t, function()
        build.clean_build(t, { quiet = true, xcflags = flags })
        build.compile_and_run_c(t, t:tmp("lj_t_arena_plain_shrink"),
                               "arena/t-arena-plain-shrink.c", {
          cflags = flags, timeout = "65s",
          libs = { "-lm", "-ldl", os.getenv("PTHREAD") or "-pthread" }
        })
      end)
    end
  })

  add({
    name = "m2_arena_huge_tail",
    description = "Huge overflow tail geometry, failure, reader and realloc lifetime",
    run = function(t)
      if jit.os ~= "Linux" then
        print("M2 Huge-tail fixture requires Linux mmap64 and linker wrappers")
        return
      end
      local flags = "-DLJ_ARENA_TEST_HELPERS -DLUA_USE_ASSERT"
      build.with_default_build_restore(t, function()
        build.clean_build(t, { quiet = true, xcflags = flags })
        build.compile_and_run_c(t, t:tmp("lj-t-arena-huge-tail"),
                               "arena/t-arena-huge-tail.c", {
          cflags = flags,
          libs = {
            "-lm", "-ldl", os.getenv("PTHREAD") or "-pthread",
            "-Wl,--wrap=mmap", "-Wl,--wrap=mmap64", "-Wl,--wrap=munmap",
            "-Wl,--wrap=calloc", "-Wl,--wrap=free"
          },
          timeout = "60s"
        })
        build.compile_and_run_c(t, t:tmp("lj-t-stack-overflow-shrink"),
                               "arena/t-stack-overflow-shrink.c", {
          cflags = flags, timeout = "20s",
          libs = { "-lm", "-ldl", os.getenv("PTHREAD") or "-pthread" }
        })
      end)
    end
  })

  add({
    name = "m2_arena_hugetab",
    description = "huge-object side-table scaffold C fixture",
    run = function(t)
      local pthread = os.getenv("PTHREAD") or "-pthread"
      compile_and_run_sources(t, t:tmp("lj_t_arena_hugetab"),
        arena_sources(t, "arena/t-arena-hugetab.c"), {
        cflags = "-DLUAJIT_SECURITY_PRNG=0 -DLJ_ARENA_TEST_HELPERS " ..
                 pthread,
        link_luajit = false,
        libs = { pthread }
      })
    end
  })

  add({
    name = "m2_arena_sweep",
    description = "owner-local arena sweep scaffold C fixture",
    run = function(t)
      compile_and_run_sources(t, t:tmp("lj_t_arena_sweep"),
        arena_sources(t, "arena/t-arena-sweep.c"), {
        cflags = "-DLUAJIT_SECURITY_PRNG=0 -DLJ_ARENA_TEST_HELPERS",
        link_luajit = false,
        libs = {}
      })
    end
  })

  add({
    name = "m2_arena_empty_reclaimed",
    description = "terminal empty arena retention, races, and eventual reuse",
    run = function(t)
      local pthread = os.getenv("PTHREAD") or "-pthread"
      compile_and_run_sources(t, t:tmp("lj_t_arena_empty_reclaimed"),
        arena_sources(t, "arena/t-arena-empty-reclaimed.c"), {
        cflags = "-DLUAJIT_SECURITY_PRNG=0 -DLJ_ARENA_TEST_HELPERS " ..
                 pthread,
        link_luajit = false,
        libs = { pthread }
      })
    end
  })

  add({
    name = "m2_arena_empty_reclaimed_runtime",
    description = "empty arena accounting and stale runtime publisher rejection",
    run = function(t)
      local flags = "-DLJ_GC2_TEST_HELPERS -DLJ_ARENA_TEST_HELPERS " ..
                    "-DLUA_USE_ASSERT"
      run_luajit_fixture(t, t:tmp("lj_t_arena_empty_reclaimed_runtime"),
        "arena/t-arena-empty-reclaimed-runtime.c", {
          clean = true, xcflags = flags, cflags = flags
        })
    end
  })

  add({
    name = "m2_arena_state",
    description = "arena-backed lua_State lifecycle C fixture",
    run = function(t)
      run_luajit_fixture(t, t:tmp("lj_t_arena_state"),
                         "arena/t-arena-state.c")
    end
  })

  add({
    name = "m2_arena_gcmark",
    description = "arena metadata mark mirror C fixture",
    run = function(t)
      run_luajit_fixture(t, t:tmp("lj_t_arena_gcmark"),
                         "arena/t-arena-gcmark.c")
    end
  })

  add({
    name = "m2_arena_gcverify",
    description = "arena GC metadata verifier path under assertions",
    run = function(t)
      run_luajit_fixture(t, t:tmp("lj_t_arena_gcverify"),
                         "arena/t-arena-gcmark.c", build.assert_opts())
    end
  })

  add({
    name = "m2_arena_gcclose",
    description = "lua_close proto/closure churn under assertions",
    run = function(t)
      run_luajit_fixture(t, t:tmp("lj_t_arena_gcclose"),
                         "arena/t-arena-gcclose.c", build.assert_opts())
    end
  })

  add({
    name = "m2_arena_gcsweep",
    description = "runtime traversable arena sweep bridge C fixture",
    run = function(t)
      run_luajit_fixture(t, t:tmp("lj_t_arena_gcsweep"),
                         "arena/t-arena-gcsweep.c",
                         build.gc2_test_helper_opts())
    end
  })

  add({
    name = "m2_arena_gcphase",
    description = "arena allocation-color GC phase C fixture",
    run = function(t)
      run_luajit_fixture(t, t:tmp("lj_t_arena_gcphase"),
                         "arena/t-arena-gcphase.c")
    end
  })

  add({
    name = "m2_arena_all",
    description = "all focused M2 arena scaffold tests",
    deps = M2_ORDER,
    run = function(t)
      runtime.run_lua_test_cases(t, M2_ORDER)
      print("M2 arena focused tests passed")
    end
  })
end
