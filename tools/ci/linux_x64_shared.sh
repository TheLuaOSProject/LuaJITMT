#!/bin/sh
# Exercise the built Linux executable with an independent stock bytecode producer.
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
bin=$root/src/luajit
if ! stock=$(command -v "${LUAJIT_STOCK:-luajit}"); then
  echo "Set LUAJIT_STOCK to a stock LuaJIT 2.1 binary, or run make test for source tests." >&2
  exit 2
fi
case $stock in
  /*) LUAJIT_STOCK=$stock ;;
  *)  LUAJIT_STOCK=$PWD/$stock ;;
esac
export LUAJIT_STOCK
export LUA_PATH="$root/src/?.lua;$root/tests/lib/?.lua;;"

"$bin" -e 'assert(jit.os == "Linux" and jit.arch == "x64" and jit.status() and require("ffi").abi("gc64"))'
"$LUAJIT_STOCK" -e 'assert(string.dump(function() end):sub(1, 4) == "\27LJ\2", "expected an original LuaJIT v2 bytecode producer")'
timeout 180 "$root/tools/ci/smoke.sh"
(
  cd "$root/tests/stock/test"
  for mode in -jon -joff; do
    echo "Stock LuaJIT bytecode tests ($mode)"
    timeout 180 "$bin" "$mode" "$root/tools/ci/stock_bytecode_corpus.lua"
  done
)

cd "$root"
# Check inherited captures with and without debug information. The stock
# suite also checks line numbers and local names, so it needs unstripped dumps.
for strip in false true; do
  "$LUAJIT_STOCK" -e "
    local fn = assert(loadfile('tests/jit/t-jit-fnew-inherited.lua'))
    io.write(string.dump(fn, $strip))
  " | timeout 30 "$bin" -e '
    local dump = io.read("*a")
    assert(dump:sub(1, 4) == "\27LJ\2")
    local fn = assert(loadstring(dump))
    fn()
    assert(loadstring(string.dump(fn)))()
  '
done

for script in \
    gc/t-gc-workers library/t-buffer-serial-errors \
    jit/t-jit-fnew-inherited jit/t-jit-secondary jit/t-jit-option-race \
    jit/t-jit-flush-thread-stress jit/t-jit-util-flush-race \
    jit/t-jit-park-vmevent-reentrant jit/t-x64-jit-rooted-upvalue \
    jit/t-x64-jit-side-upvalue jit/t-x64-jit-boxed-arithmetic \
    jit/t-x64-jit-next-scalar ffi/t-ffi-callxs-production \
    ffi/t-ffi-clib-errors ffi/t-ffi-callback-runtime \
    ffi/t-ffi-jit-cnew-alloc ffi/t-ffi-cdata-shared-hammer \
    ffi/t-ffi-cparse-handler ffi/t-ffi-derived-layout \
    gc/t-weak-modes string/t-strtab-gc-stress; do
  echo "$script"
  timeout 180 "$bin" "tests/$script.lua"
done
for jit in -jon -joff; do
  timeout 90 "$bin" "$jit" tests/threading/t-channel-mpmc.lua
  timeout 90 "$bin" "$jit" tests/threading/t-threading-parked-finalizers.lua
done
LJ_M5_TAB_RESIZE_STRESS_CASES=jitstore,jitread,jititer \
  timeout 180 "$bin" tests/table/t-tab-resize-stress.lua
LJ_MT_SOAK_SECONDS=0 timeout 180 "$bin" -jon tests/stress/kitchen.lua 8 4 2 19
LJ_MT_SOAK_SECONDS=0 LJ_MT_SOAK_GC=continuous \
  timeout 180 "$bin" -joff tests/stress/kitchen.lua 8 4 0 71
LJ_MT_SOAK_SECONDS=0 LJ_MT_SOAK_GC=continuous LJ_MT_SOAK_SHUTDOWN=1 \
  timeout 90 "$bin" -jon tests/stress/kitchen.lua 2 4 2 19
timeout 180 "$bin" bench/jit-parity.lua
