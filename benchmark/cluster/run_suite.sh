#!/usr/bin/env bash
# run_suite.sh <suite> <queries dir> <data dir> <out dir> [qdbd args...] — run every query of tpch or tpcds on a local qdbd cluster.
# The extra arguments (e.g. --actors:threads=2 --kernel:backend=llvm) go to every qdbd.
# Same contract as qumirdb-heavy tools/run_suite.sh: writes <out>/<q>.csv, <q>.err and <q>.rc
# (exit code, "timeout" or the HTTP status), to be checked with compare.py.
# Env: QDBD_BIN (default qdbd), NODES (default 2), THREADS (workers per node, default 2),
#      QUERY_TIMEOUT (seconds, default 300), ONLY (comma separated queries).
set -u

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
[[ $# -ge 4 ]] || { echo "Usage: $0 <suite> <queries dir> <data dir> <out dir> [qdbd args...]" >&2; exit 1; }
suite="$1" queries="$2" data="$(cd "$3" && pwd)" out="$4"
shift 4
nodes="${NODES:-2}" threads="${THREADS:-2}" limit="${QUERY_TIMEOUT:-300}"
http_port=$((${HTTP_PORT_BASE:-8100} + 1))
mkdir -p "$out"
out="$(cd "$out" && pwd)"

case "$suite" in
    tpch) ready="SELECT count(*) FROM lineitem" ;;
    tpcds) ready="SELECT count(*) FROM store_sales" ;;
    *) echo "unknown suite $suite" >&2; exit 1 ;;
esac

export DATA_DIR="$data/$suite/sf1" QDBD_BIN="${QDBD_BIN:-qdbd}" CLUSTER_DIR="$out/cluster" READY_QUERY="$ready"
export QDBD_ARGS="$*"
source "$HERE/cluster_lib.sh"
cluster_start "$HERE" "$nodes" "$threads" || exit 1

for q in "$queries"/q*.sql; do
    name="$(basename "$q" .sql)"
    if [[ -n "${ONLY:-}" && ",$ONLY," != *",$name,"* ]]; then
        continue
    fi
    code_time="$(cluster_query "$q" "$out/$name.csv" /dev/null "$limit" "$((nodes * threads))" "127.0.0.1:$http_port" 2> "$out/$name.err")"
    curl_rc=$?
    code="${code_time%% *}"
    if [[ $curl_rc -eq 28 ]]; then
        rc=timeout
    elif [[ $curl_rc -ne 0 ]]; then
        rc=$curl_rc
        # 18: the answer was aborted after its first rows; its error text ends the body.
        if [[ $curl_rc -eq 18 ]]; then
            tail -c 2000 "$out/$name.csv" >> "$out/$name.err"
            : > "$out/$name.csv"
        fi
    elif [[ "$code" == 200 ]]; then
        rc=0
    else
        rc="http-$code"
        cp "$out/$name.csv" "$out/$name.err"
        : > "$out/$name.csv"
    fi
    echo "$rc" > "$out/$name.rc"
done
