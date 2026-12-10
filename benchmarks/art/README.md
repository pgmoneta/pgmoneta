# Sequential ART baseline for #588

This standalone baseline runs against current main without containers. It does
**not** implement or validate thread safety. Concurrent shared-tree workloads
remain blocked on locating the OLC implementation discussed in #588; do not add
threads to this runner against the unsynchronized ART in main.

Build from the repository root:

```sh
cmake -S . -B build-art -DCMAKE_BUILD_TYPE=Release -DART_BENCHMARK=ON -DDOCS=OFF
cmake --build build-art --target pgmoneta-art-bench --parallel 4
git rev-parse HEAD
uname -sm
build-art/benchmarks/pgmoneta-art-bench 10000 1000000 10 5
```

Arguments are key count, operations per sample, write percentage (0–100), and
measured samples. Defaults are 10000, 1000000, 10, and 5. Limits are respectively
1000000, 100000000, 100, and 100; zero is accepted only for write percentage.

Each sample starts with a newly populated tree and seed 588. One complete sample
is discarded as warmup. Keys are fixed-width strings; xorshift32 chooses keys,
and the first write_percent operations of each 100-operation block update existing
values. Remaining operations read and check values. Initialization and final full
validation are outside timing; key selection and per-operation checks are inside.
This measures a validated workload, not isolated ART call latency. Short runs may
not realize the requested write ratio; use a multiple of 100 operations.

CSV reports each sample separately using a monotonic clock. Record the commit,
compiler, machine, and arguments with results. Compare medians on the same machine
and build configuration. Do not commit machine-specific results or claim OLC
scalability from this sequential baseline. There are no insert/delete churn or
multithreaded workloads yet.
