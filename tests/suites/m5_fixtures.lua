local build = require("suite_build")
local runtime = require("suite_runtime")

local compile_and_run_c = build.compile_and_run_c

return function(add)
  add({
    name = "m5_arm64_bootstrap_gate",
    description = "native macOS ARM64 interpreter/FFI bootstrap gate",
    run = function(t)
      t:run({ "sh", t:path("tools", "ci",
                           "arm64/arm64_bootstrap_gate.sh") }, {
        env = { LJ_TEST_RUN_LOCK_HELD = "1" },
        timeout = os.getenv("LJ_ARM64_BOOTSTRAP_GATE_TIMEOUT") or "300s"
      })
    end
  })

  add({
    name = "m5_arm64_tab_pair_contract",
    description = "Apple ARM64 exact GCtab structural/weak pair contract",
    run = function(t)
      t:run({ "sh", t:path("tools", "ci",
                           "arm64/arm64_tab_pair_contract.sh") }, {
        timeout = "30s"
      })
    end
  })

  runtime.add_luajit_c_fixture_cases(add, {
    {
      name = "m5_itype_nan",
      description = "NaN TValue tag C fixture",
      output = "lj_t-itype-nan",
      cfile = "vm/t-itype-nan.c",
      message = "M5 NaN tag tests passed"
    },
    {
      name = "m5_itype_sentinel",
      description = "internal table sentinel TValue C fixture",
      output = "lj_t-itype-sentinel",
      cfile = "vm/t-itype-sentinel.c",
      message = "M5 internal table sentinel tag tests passed"
    },
    {
      name = "m5_bcdump_compat",
      description = "bytecode dump/load behavior C fixture",
      output = "lj_t-bcdump-current",
      cfile = "bytecode/t-bcdump-current.c",
      message = "M5 bytecode dump/load behavior tests passed"
    },
    {
      name = "m5_legacy_bytecode_cells",
      description = "original LuaJIT bytecode cell normalization and sharing",
      output = "lj_t-legacy-bytecode-cells",
      cfile = "bytecode/t-legacy-bytecode-cells.c",
      opts = { timeout = "120s" },
      message = "M5 original bytecode cell semantics passed"
    },
    {
      name = "m5_registry_root",
      description = "direct registry root publication C fixture",
      output = "lj_t-registry-root",
      cfile = "api/t-registry-root.c",
      message = "M5 registry root tests passed"
    },
    {
      name = "m5_nomm_cache",
      description = "metatable negative-cache policy C fixture",
      output = "lj_t-nomm-cache",
      cfile = "table/t-nomm-cache.c",
      message = "M5 nomm cache tests passed"
    },
    {
      name = "m5_strtab_prep",
      description = "string table representation prep C fixture",
      output = "lj_t-strtab-prep",
      cfile = "string/t-strtab-prep.c",
      message = "M5 string table representation prep tests passed"
    }
  })

  add({
    name = "m5_strtab_cas",
    description = "string table CAS publication, reclamation and rehashing",
    run = function(t)
      local out = t:tmp("lj_t-strtab-cas")
      local out_reclaim = t:tmp("lj_t-str-reclaim-sole")
      local out_rehash = t:tmp("lj_t-strtab-rehash")
      local strtab_cflags = "-DLJ_STR_TEST_HELPERS -DLJ_GC2_TEST_HELPERS"
      t:build({ clean = true, quiet = true,
                xcflags = strtab_cflags })
      compile_and_run_c(t, out, "string/t-strtab-cas.c", {
        cflags = strtab_cflags,
        timeout = "20s"
      })
      compile_and_run_c(t, out_reclaim, "string/t-str-reclaim-sole.c", {
        cflags = strtab_cflags,
        timeout = "20s"
      })
      compile_and_run_c(t, t:tmp("lj_t-strcanon-retire"),
                        "string/t-strcanon-retire.c", {
        cflags = strtab_cflags,
        timeout = "20s"
      })
      compile_and_run_c(t, t:tmp("lj_t-strtab-growth-oom"),
                        "string/t-strtab-growth-oom.c", {
        cflags = strtab_cflags, timeout = "20s",
        libs = { "-lm", "-ldl", "-pthread", "-Wl,--wrap=lj_arena_allocf" }
      })
      compile_and_run_c(t, t:tmp("lj_t-str-reclaim-cohort-step"),
                        "string/t-str-reclaim-cohort-step.c", {
        cflags = strtab_cflags,
        timeout = "20s"
      })
      if jit.os == "Linux" and jit.arch == "x64" and t.target_arch == "x64" then
        compile_and_run_c(t, t:tmp("lj_t-str-reclaim-active"),
                          "string/t-str-reclaim-active.c", {
          cflags = strtab_cflags,
          timeout = "30s"
        })
      end
      compile_and_run_c(t, out_rehash, "string/t-strtab-rehash.c", {
        cflags = strtab_cflags,
        timeout = "20s"
      })
      print("String table publication, reclamation and rehash tests passed")
    end
  })

  add({
    name = "m5_str_reclaim_auto",
    description = "allocation-only physical string reclamation with active native peers",
    run = function(t)
      t:build({ clean = true, quiet = true })
      compile_and_run_c(t, t:tmp("lj_t-str-reclaim-auto"),
                        "string/t-str-reclaim-auto.c", {
        timeout = "90s",
        libs = { "-lm", "-ldl", "-pthread", "-Wl,--wrap=munmap" }
      })
      if jit.os == "Linux" and t.target_arch == "x64" then
        for _, mode in ipairs({ "incremental", "generational" }) do
          runtime.luajit_script(t, "string/t-str-reclaim-auto-cli.lua", { mode },
                                { timeout = "60s" })
        end
      end
    end
  })

  runtime.add_luajit_script_cases(add, {
    {
      name = "m5_strtab_gc_stress",
      description = "string interning under concurrent string sweep",
      script = "string/t-strtab-gc-stress.lua",
      opts = {
	timeout = os.getenv("LJ_M5_STRTAB_GC_TIMEOUT") or "30s",
	env = {
	  LJ_M5_STRTAB_GC_THREADS =
	    os.getenv("LJ_M5_STRTAB_GC_THREADS") or "4",
	  LJ_M5_STRTAB_GC_ITERS =
	    os.getenv("LJ_M5_STRTAB_GC_ITERS") or "5000",
	  LJ_M5_STRTAB_GC_SHARED =
	    os.getenv("LJ_M5_STRTAB_GC_SHARED") or "384",
	  LJ_M5_STRTAB_GC_ROUNDS =
	    os.getenv("LJ_M5_STRTAB_GC_ROUNDS") or "384"
	}
      },
      message = "M5 string-table GC/interner stress passed"
    }
  })
end
