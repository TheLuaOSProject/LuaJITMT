# Testing LuaJIT-MT

Run these commands from the repository root. On x86-64 Linux, start with
the stock source tests and threading smoke tests in both JIT modes.

    make -j4
    make test

For the extended Linux checks, provide a separate **stock LuaJIT 2.1**
executable with the same frame layout (GC64 for the default build).

    export LUAJIT_STOCK=/path/to/stock/luajit
    make test-shared

This also runs the stock suite through a v2 bytecode producer, tests
stripped and unstripped closures and their v4 round trips, and exercises
shared tables, upvalues, channels, GC, FFI and JIT traces. The full stock
suite keeps debug information because some checks use line numbers and
local names.

## Focused checks

Use the launcher to select tests by their stable names. It can build a
local runner if needed. Set `LUA` to a separate LuaJIT executable to keep
the runner independent of rebuilds in `src/`.

    tools/ci/lua_test.sh --list
    JOBS=4 tools/ci/lua_test.sh m4_threading_api m4_threading_join_lifetime
    LUA="$LUAJIT_STOCK" tools/ci/lua_test.sh m3_gc2_worker_sweep_bridge

Many suites rebuild the VM with assertions or test helpers. The launcher
serializes runs in one checkout, creates a private temporary directory and
checks the build flags and hashes of the executable and static library
before reusing them. Use separate checkouts for concurrent builds. Run
`make clean` before switching back to a regular build by hand.

| Area | Example selection |
| --- | --- |
| Build and compatibility | `m0_matrix` |
| Arena and GC | `m2_arena_all`, `m3_gc2_scaffold` |
| Threads and shared objects | `m4_threading_stress`, `m5_concurrent_objects` |
| Tracing and native calls | `m6_jit`, `m7_ffi` |
| Weak references, telemetry and GC modes | `m8_weak`, `m9_m10_gc` |

Fixtures live under the directory for their subsystem. The suite modules
in [suites/](suites/) select build flags, timeouts and platform checks.
Use [lib/](lib/) for shared build and runtime helpers. Register new suites
in [suites/init.lua](suites/init.lua). The ARM64 probes and their build
scripts live in [arm64/](arm64/) and [tools/ci/arm64/](../tools/ci/arm64/).

## Native ARM64 checks

Run the experimental JIT tests on macOS from a native ARM64 shell with the
Xcode command line tools installed. This command builds the interpreter
and JIT components it tests, including the helper functions for each probe.

    MACOSX_DEPLOYMENT_TARGET=13.0 JOBS=4 LJ_TEST_REQUIRE_NATIVE=1 \
      sh tools/ci/arm64/arm64_jit_fail_closed_gate.sh

The gate exercises trace admission, exits, garbage collection, shared
objects and native calls. It rebuilds the VM several times and restores
an assertion-enabled ARM64 JIT build when it finishes. Run `make clean`
before switching profiles. Setting `LJ_TEST_REQUIRE_NATIVE=1` makes a
missing native host a failure. A cross-build alone cannot exercise
Apple's JIT write protection, calling convention or pointer authentication.

## Shared-heap stress

The arguments to [kitchen.lua](stress/kitchen.lua) are batch count, Lua
workers, GC workers and seed. A positive `LJ_MT_SOAK_SECONDS` runs whole
batches for the given duration. Set `LJ_MT_SOAK_GC=continuous` to add a
mutator requesting full collections.

    src/luajit -jon tests/stress/kitchen.lua 8 4 2 19
    LJ_MT_SOAK_SECONDS=60 LJ_MT_SOAK_GC=continuous \
      src/luajit -joff tests/stress/kitchen.lua 8 4 0 71

Record the build flags, seed, JIT mode and worker counts with any failure.
The seed reproduces the input sequence. Thread scheduling can still vary.

## Upstream inputs

The original runtime baseline is [LuaJIT 2.1.1780076327](https://github.com/LuaJIT/LuaJIT/commit/b925b3e3fc6771171602323b45fbe9fb8fc90369).
The [stock suite](stock/test/) comes from
[LuaJIT-test-cleanup](https://github.com/LuaJIT/LuaJIT-test-cleanup/commit/014708bceb70550a3ab8d539cff14d9085ca9cb8).
Its `lib/contents.lua` expectations reflect the pinned library surface,
which includes `table.move` and omits `math.mod` and `string.gfind`.
Keep the upstream [attribution](stock/README) with the tests.

The [legacy bytecode fixtures](fixtures/) include both byte orders,
stripped debug data, shared captures, frame layout checks and wide line
tables. Verify them with the pinned little-endian upstream compiler
using FR2. The generator uses deterministic dumps so the compiler's hash
seed does not affect the result.

    python3 tools/ci/generate_legacy_bytecode_fixtures.py --check "$LUAJIT_STOCK"

Omit `--check` to regenerate the fixtures and review the changes.
