local build = require("suite_build")

local function run_contract(t)
  t:run({ "sh", t:path("tools", "ci",
                        "arm64/arm64_pcall_anchor_contract.sh") }, {
    timeout = "30s"
  })
end

return function(add)
  add({
    name = "m5_arm64_pcall_anchor_contract",
    description = "ARM64 fast-protected-call checkpoint source/object contract",
    run = function(t)
      run_contract(t)
    end
  })

  add({
    name = "m5_arm64_pcall_anchor_runtime",
    description = "ARM64 nonzero-anchor pcall/xpcall unwind and tail fallback",
    deps = { "m5_arm64_pcall_anchor_contract" },
    run = function(t)
      if not build.check_arm64_bootstrap("m5_arm64_pcall_anchor_runtime") then return end
      run_contract(t)  -- The fixture links the exact inspected archive.
      build.compile_and_run_c(t, t:tmp("lj_t-arm64-pcall-anchor"),
                              "arm64/t-arm64-pcall-anchor.c", {
        cflags = build.arm64_bootstrap_flags,
        quiet = true,
        timeout = "30s"
      })
    end
  })
end
