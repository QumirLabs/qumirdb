# Building, running, benchmarking

## Build

Requirements:

- On x86-64, a CPU with AVX2 (x86-64-v3) to run the build and the packages
- CMake 3.30+
- C++23 compiler
- LLVM
- Apache Arrow and Parquet 25+ development packages discoverable via `pkg-config`
- Readline
- liburing (optional, Linux): enables the `uring` poller in coroio; the Debian packages are built with it
- GoogleTest
- With `-DQDB_ENABLE_KAFKA=ON` (default OFF, needs `-DQDB_BUILD_DAEMON=ON`): librdkafka (`rdkafka` in `pkg-config`), linked into `qdbd` only
- With `-DQDB_BUILD_PARQUET_READER_WASM=ON` (default OFF): clang with the
  WebAssembly target (the clang of the LLVM installation is found first) and
  `wasm-ld`, which build the browser's Parquet reader module from
  `qdb/kernel/parquet/decode.oz` and the `externals/zstd` submodule. Without it
  the browser reads Parquet with hyparquet

Configure and build:

```bash
cmake -S . -B build -G Ninja
cmake --build build
```

## Run tests

```bash
cmake -S . -B build -G Ninja -DQDB_BUILD_TESTS=ON
cmake --build build
ctest --test-dir build --output-on-failure
```

Run one test binary directly:

```bash
./build/test/test_sort
```

When Node.js is installed, CTest also runs the browser WASM runtime checks:
`test_reg_js` runs the shared SQL regression suites (see
[test/regtest/README.md](../test/regtest/README.md)),
`test_reg_js_wasm32` runs them with wasm32 pointers (needs the
`wasm32-unknown-unknown` Rust target),
`test_plan_export_integration` covers browser-only contracts, and
`test_parquet_reader_js` (with `QDB_BUILD_PARQUET_READER_WASM=ON`) checks the
Parquet reader module.

## External modules

Rust `CREATE MODULE` queries require a local toolchain whose LLVM bitcode is
compatible with QDB's linked LLVM. The current LLVM 22 CI build uses Rust 1.98.1
(the last release on LLVM 22; 1.99 moved to LLVM 23) with `rust-src` for wasm64
standard-library compilation. Service-user setup and toolchain troubleshooting
are documented in the project wiki.

## CLI

Run SQL against a directory of `<table>.parquet` files:

```bash
./build/bin/qdb --sql --data /path/to/pq1 -i query.sql
```

Without `-i`, `qdb` reads stdin: a terminal gets an interactive SQL prompt, other
stdin runs as an input file does. Statements end with `;`.
The prompt supports `\d <table>` for table description.

Common options:

```bash
--format console
--format csv
--format '<escape>csv'
--format null

--verbose
--config my.ini
--scheduler:mode=single
--scheduler:workers=8
--scan:max_tasks=8
--queue:debug_counters=true
--aggregate:partial=false
--join:runtime_filters=false
--join:force_runtime_filters=true
```

Engine settings are not command-line flags of their own. They live in an ini
file and are validated against one table of known sections and keys; an unknown
key or a bad value stops `qdb` with a message that lists what is accepted.
`qdb --help` lists every section and key with its type and default, and the
[Settings reference](https://github.com/QumirLabs/qumirdb/wiki/Settings-reference)
describes them. The sources apply in this order, later ones overriding earlier
ones: the built-in defaults, `$XDG_CONFIG_HOME/qdb/qdb.ini` (else
`~/.config/qdb/qdb.ini`) if it exists, the file given by `--config`, and the
`--section:key=value` arguments:

```ini
# my.ini
[scheduler]
mode = threaded
workers = 8

[scan]
max_tasks = 8
```

`--verbose` prints the effective settings, so a log records what ran.

Execution defaults to the threaded scheduler with one worker per logical CPU
reported by the system (at least one if the count is unknown). Scheduler settings
can be omitted; `[scheduler] mode = single` and `workers = N` override these
defaults. `[scheduler] plan_width` is the number of workers a query plan is cut for: by default
`workers` in `qdb`, and the nodes times `workers` in `qdbd`, where the `X-Qdb-Plan-Width` header of a
query (`--plan-width` of `qdb --connect`) overrides it.

When `[scan] max_tasks` is not set (it is 0), the threaded scheduler chooses a limit for each
Parquet source using its surviving row groups, row count and uncompressed bytes
of selected columns. Small scans stay serial. Large scans feeding a join are
capped at the worker count; other scans may use up to twice that count. An
explicit `max_tasks = N` overrides this choice, including `N=1`. The single
scheduler defaults to one scan task. `--verbose` reports each automatic choice.
See [Scan parallelism](arch/scan_parallelism.md) for the sizing rule and its limits.

The scheduler can add a local grouped aggregate before hash repartition. It
does this when row-count and NDV statistics show a large drop in rows. Use
`--aggregate:partial=false` to keep the raw-row plan for an A/B test. See
[Aggregation](arch/aggregation.md#partial-aggregate-plan) for the rule and the two
physical plans.

Use `--join:runtime_filters=false` for an A/B run against automatic runtime-filter
selection. `--join:force_runtime_filters=true` bypasses the filter benefit estimate;
it is useful for measuring joins that the estimate currently skips.

Example:

```bash
./build/bin/qdb \
  --sql \
  --data ~/Projects/tpch/pq1 \
  --scheduler:mode=single \
  --format '<escape>csv' \
  -i benchmark/tpch/queries/sql/q1.sql
```

## Web workbench

The workbench is what [db.qumir.dev](https://db.qumir.dev) serves. To run your
own instance, build and start the web server:

```bash
cmake -S . -B build -G Ninja -DQDB_BUILD_SERVICE=ON
cmake --build build --target qdb_web
./build/service/qdb_web --port 8080 --data /path/to/pq1 --cache /path/to/jit-cache
```

Open:

```text
http://localhost:8080
```

`--data <dir>` registers a server-side dataset. Queries against these datasets
run natively through `qdb` on the server.

`--cache <dir>` enables the symbol-granular wasm object cache used while the
service exports browser execution plans.

The workbench can also run queries in the browser. Browser datasets live in
OPFS. You can create them in the UI by uploading `.parquet` files.

### Downloadable local data

Use `--local-data <dir>` to expose a local parquet directory as a downloadable
dataset in the UI:

```bash
./build/service/qdb_web \
  --port 8080 \
  --data ~/Projects/tpch/pq1 \
  --local-data ~/Projects/tpch/pq1
```

### Dataset map

Instead of listing every directory on the command line, point `--data-dir <dir>`
at a directory holding a `datasets.map` descriptor:

```text
# <kind> <path> [alias]
# kind: server | local

server  data/sample          sample
local   ~/Projects/tpch/pq1  tpch_scale1

# remote <url-template> [alias]
remote  https://example.com/data/trips_{2024-01..2024-12}.parquet  trips

# queries <dir> [name]
queries queries/trips  Trips
```

Lines starting with `#` are comments, relative paths are resolved against the
directory holding the map, and `~` is expanded. The packaged systemd unit uses
`--data-dir /var/lib/qumirdb-data`, so a deployment is configured by editing
`/var/lib/qumirdb-data/datasets.map` rather than the unit file.

### Remote datasets

A `remote` line describes files that live on another host. `{A..B}` expands to
a range: `{2024-01..2024-12}` for months, `{1..12}` or `{01..12}` for integers
(the zero padding of the start is kept). Several groups in one template are
combined, the result is limited to 1000 files, and every file name must end in
`.parquet`.

The UI lists the files of a remote dataset with their sizes and checkboxes, and
downloads the selected ones into the browser like a `local` dataset. The browser
only talks to the QumirDB server: on the first request for a file the server
fetches it with `curl`, checks that it is a Parquet file, caches it under
`--cache <dir>/remote` (the system temp directory when `--cache` is not given)
and serves the copy afterwards. This needs no CORS headers on the remote host.
Only URLs produced by a template in `datasets.map` can be fetched, never a URL
sent by a client. Deleting the cache directory is safe, files are fetched again
when needed. Each file becomes one table named after the file, for example
`"yellow_tripdata_2024-01"`.

### Example queries

The workbench ships no example queries: the server serves the tree of examples
from its configuration. A `queries <dir> [name]` line adds one folder to the
query tree, named `name` (the directory name when omitted):

```text
queries  queries/tpch  TPC-H
```

Every `*.sql` file in the directory (up to 500 files of 256 KiB each) is one
query, in natural order (`q2` before `q10`). A query is titled after its file
name with `_` shown as a space, or by a first line `-- name: <title>`, which is
not part of the SQL. A leading line `-- dataset: <dataset name>` (in any order
with `-- name:`) names the dataset the query is written for: selecting the query
activates that dataset, or the browser's copy of it. The folder id is the directory name and a query id is
`<folder id>-<file name without .sql>`, so a browser's saved copy of a query
stays in its folder across restarts and a query dropped from the configuration
disappears from the browser too.

The directories are read on each page load, so adding or editing a query needs
no restart. A browser keeps its own copy of a query once it has been shown, so
later edits to a file reach only browsers that have not seen it yet.

`--local-data` does not run queries directly. The UI shows a download action;
pressing it downloads the parquet files from the server into browser OPFS and
creates a normal browser dataset. Download progress is byte-based and downloads
multiple files concurrently. The UI also exposes a delete action for removing
the OPFS copy.

Browser UI state is persisted per saved query and dataset pair. Persisted state
includes graph/plans/details/result rows and the exec plan. Wasm payloads are
not persisted, and result persistence is capped at 1000 data rows plus the
header.

## Plan export

`qdb --plan-export` is the bridge used by the web workbench. It accepts JSON on
stdin and can emit logical/physical graphs plus browser runtime bundles.

The service spawns the same `qdb` binary in this mode, and it is also useful
when debugging plan generation:

```bash
./build/bin/qdb --plan-export \
  --stdin-json --stdout-json --cache /path/to/jit-cache < request.json
```

With `"options": {"graphsOnly": true}` in the request, the bundle leaves out
`exec`, `artifacts`, `plans.physicalText` and the `artifacts` references of the
graph nodes. A caller that only draws `graphs` reads a small bundle. The plan is
still built and lowered, so errors are the same as without the option.

The cache stores reusable wasm64 objects per cacheable symbol; the
query-specific object and final `.wasm` module are rebuilt for every request.

## TPC-H

The benchmark runner expects a base directory containing `pq<N>/` directories,
for example:

```text
/path/to/tpch/
  pq1/
    lineitem.parquet
    orders.parquet
    ...
  pq10/
    ...
```

Run all discovered scales (`MODE=sexpr` runs the s-expression plans instead of SQL):

```bash
benchmark/tpch/run_tpch.sh /path/to/tpch
```

Run SF1 SQL query 21 with the single-threaded scheduler:

```bash
QDB_ARGS="--scheduler:mode=single" \
benchmark/tpch/run_tpch.sh /path/to/tpch 1 21
```

Run several queries:

```bash
benchmark/tpch/run_tpch.sh /path/to/tpch 1 1,4,21
```

Benchmark logs are written to `./results/` by default. Override with `OUT_DIR`.

## ClickBench

The ClickBench runner expects the official `hits.parquet`, either directly in
the supplied directory or under `pq1/`:

```bash
benchmark/clickbench/run_clickbench.sh /path/to/clickbench
benchmark/clickbench/run_clickbench.sh /path/to/clickbench 0,7,42
```

Use `QDB_ARGS` and `OUT_DIR` as with the other benchmark runners. Queries that
require unsupported string operations are skipped unless
`ALLOW_UNSUPPORTED=1` is set.
