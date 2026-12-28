local build = require("suite_build")

local function run_contract(t)
  t:run({ "sh", t:path("tools", "ci",
                        "arm64/arm64_meta_publication_contract.sh") }, {
    timeout = "30s"
  })
end

return function(add)
  add({
    name = "m5_arm64_meta_publication_contract",
    description = "ARM64 metamethod/metatable source and object contract",
    run = function(t)
      run_contract(t)
    end
  })

  add({
    name = "m5_arm64_meta_publication_runtime",
    description = "ARM64 metamethod/metatable semantics and root retention",
    deps = { "m5_arm64_meta_publication_contract" },
    run = function(t)
      if not build.check_arm64_bootstrap("m5_arm64_meta_publication_runtime") then return end
      -- Standalone runtime selection must never link a stale archive. The
      -- contract checks source/object/archive/executable freshness first.
      run_contract(t)
      build.compile_and_run_c(t, t:tmp("lj_t-arm64-meta-publication"),
                              "arm64/t-arm64-meta-publication.c", {
        cflags = build.arm64_bootstrap_flags,
        env = { LJ_TEST_ROOT = t.root },
        quiet = true,
        timeout = "45s"
      })
    end
  })
end
