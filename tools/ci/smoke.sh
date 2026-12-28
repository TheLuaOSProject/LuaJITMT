#!/bin/sh
# Check a default build without requiring a second LuaJIT installation.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
cd "$root"
bin=$root/src/luajit
export LUA_PATH="$root/src/?.lua;$root/tests/lib/?.lua;;"

for mode in -jon -joff; do
  echo "Stock LuaJIT source tests ($mode)"
  (cd tests/stock/test && "$bin" "$mode" test.lua --quiet)
  "$bin" "$mode" tests/threading/t-threading-api.lua
  "$bin" "$mode" tests/threading/t-threading-join-lifetime.lua
done
