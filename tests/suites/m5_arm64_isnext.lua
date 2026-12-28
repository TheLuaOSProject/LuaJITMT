local build = require("suite_build")

return function(add)
  add({
    name = "m5_arm64_isnext_publication_contract",
    description = "ARM64 JIT-off ISNEXT source and object publication contract",
    run = function(t)
      t:run({ "sh", t:path("tools", "ci",
                           "arm64/arm64_isnext_publication_contract.sh") }, {
        timeout = "30s"
      })
    end
  })

  add({
    name = "m5_arm64_isnext_publication_runtime",
    description = "ARM64 failed-ISNEXT exact bytecode and generic rerun regression",
    run = function(t)
      if not build.check_arm64_bootstrap("m5_arm64_isnext_publication_runtime") then return end
      build.compile_and_run_c(t, t:tmp("lj_t-arm64-isnext-publication"),
                              "arm64/t-arm64-isnext-publication.c", {
        cflags = build.arm64_bootstrap_flags,
        quiet = true,
        timeout = "30s"
      })
    end
  })
end
