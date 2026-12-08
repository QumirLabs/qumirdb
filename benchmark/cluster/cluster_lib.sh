# Shared by run_suite.sh and run_tpch_cluster.sh; source it, do not run it.

# cluster_start <cluster.sh dir> <nodes> <threads>: start the cluster and stop it when the script exits.
# On a failed start the tails of the node logs go to stderr.
cluster_start() {
    local dir="$1" nodes="$2" threads="$3"
    trap "bash '$dir/cluster.sh' stop" EXIT
    if ! bash "$dir/cluster.sh" start "$nodes" "$threads"; then
        tail -n 30 "$CLUSTER_DIR"/node*.log >&2
        return 1
    fi
}

# cluster_query <sql file> <output> <headers file> <timeout s> <plan width> <host:port>:
# POST the query to /api/run, print "<http code> <total seconds>"; curl's exit code is returned.
cluster_query() {
    curl -sS -o "$2" -D "$3" -H "X-Qdb-Plan-Width: $5" -w '%{http_code} %{time_total}' --max-time "$4" \
        --data-binary "@$1" "http://$6/api/run"
}
