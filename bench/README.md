# Benchmarks

Build LuaJIT-MT and run these commands from the repository root. Use the
same machine, compiler options, workload scale and CPU placement when
comparing results. Keep the machine idle during timed runs.

    make -j4
    stock=/path/to/stock/luajit
    bench/run.sh compare "$stock" src/luajit
    BENCH_COLUMN=interp_ns_per_op bench/run.sh compare "$stock" src/luajit

The driver reports the ratio of new to old nanoseconds per operation.
Values above 1 indicate a slowdown. It exits unsuccessfully if cases are
missing or the geometric mean exceeds `BENCH_GEOMEAN_MAX` (default 1.10).
The default column, `jit_ns_per_op`, enables the JIT. The interpreter
comparison runs both executables with `-joff`.

## Focused and multithreaded runs

    BENCH_FILTER=tab_hash BENCH_SCALE=0.1 bench/run.sh compare "$stock" src/luajit
    BENCH_THREADS="1 2 4 8" bench/run.sh scaling src/luajit
    BENCH_THREADS="2 4" BENCH_FILTER=chan_pingpong bench/run.sh scaling src/luajit

`BENCH_FILTER` selects matching workloads in [bench.lua](bench.lua) or
[bench_mt.lua](bench_mt.lua). `BENCH_SCALE` multiplies the iteration count.
Use short runs for smoke tests and full runs for comparisons. Channel
ping-pong requires an even number of workers.

## Saving results

Save both JIT modes together for later comparison.

    BASELINE_OUT=/tmp/stock.csv bench/run_baseline.sh "$stock"
    BASELINE_OUT=/tmp/current.csv bench/run_baseline.sh src/luajit
    bench/compare_baseline.sh /tmp/stock.csv /tmp/current.csv
    BENCH_COLUMN=interp_ns_per_op bench/compare_baseline.sh /tmp/stock.csv /tmp/current.csv

Without `BASELINE_OUT`, the script writes `bench/baseline_<host>.csv`.
`bench/run.sh baseline src/luajit` writes separate JIT and interpreter
CSVs. These machine-specific results are ignored by Git.
