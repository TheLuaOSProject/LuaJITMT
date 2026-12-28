local build = require("suite_build")

local flags = build.arm64_bootstrap_flags .. " " ..
  "-DLJ_API_ROOT_TEST_HELPERS -DLJ_TG_ROOT_TEST_HELPERS"

local function native_arm64_macos()
  local ok, jitmod = pcall(require, "jit")
  return ok and jitmod and jitmod.os == "OSX" and jitmod.arch == "arm64"
end

return function(add)
  add({
    name = "m5_arm64_capi_meta_roots",
    description = "ARM64 rooted C API meta paths and ownerless claim unwind",
    run = function(t)
      if not native_arm64_macos() then
        print("m5_arm64_capi_meta_roots SKIP: requires native macOS arm64")
        return
      end
      build.with_arm64_bootstrap_restore(t, function()
        t:build({ clean = true, quiet = true, xcflags = flags })
        build.compile_and_run_c(t, t:tmp("lj_t-arm64-capi-meta-roots"),
                                "arm64/t-arm64-capi-meta-roots.c", {
          cflags = flags,
          env = { LJ_TEST_ROOT = t.root },
          quiet = true,
          timeout = "60s"
        })
      end)
    end
  })

  add({
    name = "m5_arm64_capi_generic_meta_calls",
    description = "ARM64 ownerless generic C API metamethod call unwind",
    run = function(t)
      if not native_arm64_macos() then
        print("m5_arm64_capi_generic_meta_calls SKIP: requires native macOS arm64")
        return
      end
      build.with_arm64_bootstrap_restore(t, function()
        t:build({ clean = true, quiet = true, xcflags = flags })
        build.compile_and_run_c(t, t:tmp("lj_t-arm64-capi-generic-meta"),
                                "arm64/t-arm64-capi-generic-meta.c", {
          cflags = flags,
          env = { LJ_TEST_ROOT = t.root },
          quiet = true,
          timeout = "60s"
        })
      end)
    end
  })
end
