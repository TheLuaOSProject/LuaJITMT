#!/bin/sh
# run.sh — benchmark driver for LuaJIT-MT.
# Usage:
#   ./run.sh baseline <luajit-binary>          # record single-thread CSVs
#   ./run.sh compare  <old-binary> <new-binary>  # geomean regression check
#   ./run.sh scaling  <luajit-mt-binary>       # 1/2/4/8-thread curves
# Environment:
#   BENCH_SCALE=<factor>       reduce/expand iteration counts in Lua harnesses
#   BENCH_THREADS="1 2 4 8"    override scaling thread counts
#   BENCH_FILTER=<substring>   run matching cases only
set -eu
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROOT=$(CDPATH= cd -- "$HERE/.." && pwd)

lua_bin=${BENCH_LUA:-${LUA:-}}
if [ -z "$lua_bin" ]; then
  if [ -x "$ROOT/src/luajit" ]; then
    lua_bin=$ROOT/src/luajit
  elif command -v luajit >/dev/null 2>&1; then
    lua_bin=luajit
  elif command -v lua >/dev/null 2>&1; then
    lua_bin=lua
  else
    echo "benchmark: no Lua interpreter found" >&2
    exit 2
  fi
fi

export LUA_PATH="$ROOT/tests/lib/?.lua;$ROOT/src/?.lua;$ROOT/src/jit/?.lua;;"
exec "$lua_bin" "$HERE/bench_csv_cli.lua" run "$HERE" "$@"
