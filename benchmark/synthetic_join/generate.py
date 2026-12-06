#!/usr/bin/env python3
"""Generate the 10 GiB join workload measured in query.sql and fixed.sql."""

import argparse
import csv
import io
import json
import math
from pathlib import Path
import subprocess
import tempfile

FULL_ROWS = {
    "customer": 5_000_000,
    "product": 4_000_000,
    "seller": 1_500_000,
    "orders": 48_000_000,
    "shipment": 32_000_000,
    "lineitem": 110_000_000,
}


def expressions(counts):
    # Make shipment order IDs unique for any supported scale.
    shipment_stride = 37 if math.gcd(37, counts["orders"]) == 1 else 1
    return {
        "customer": [
            "i AS customer_id",
            "(hash(i, 1) % 10)::BIGINT AS region_id",
            "(hash(i, 2) % 4)::BIGINT AS account_tier",
            "(hash(i, 3) % 100 < 99)::BIGINT AS active",
            "(hash(i, 4) % 10)::BIGINT AS segment_id",
        ],
        "product": [
            "i AS product_id",
            "(hash(i, 5) % 24)::BIGINT AS category_id",
            "(hash(i, 6) % 10000)::BIGINT AS brand_id",
            "(hash(i, 7) % 100 < 99)::BIGINT AS active",
            "(hash(i, 8) % 12)::BIGINT AS tax_class",
        ],
        "seller": [
            "i AS seller_id",
            "(hash(i, 9) % 6)::BIGINT AS market_id",
            "(hash(i, 10) % 5)::BIGINT AS risk_class",
            "(hash(i, 11) % 100 < 99)::BIGINT AS active",
        ],
        "orders": [
            "i AS order_id",
            f"(hash(i, 12) % {counts['customer']})::BIGINT AS customer_id",
            "19000 + (hash(i, 13) % 1000)::BIGINT AS order_day",
            "(order_day - 19000) // 28 AS order_week",
            "(hash(i, 14) % 4)::BIGINT AS sales_channel",
            "order_day + 2 + (hash(i, 15) % 15)::BIGINT AS promised_day",
            "order_day + 1 + (hash(i, 16) % 3)::BIGINT AS ship_not_before_day",
        ],
        "shipment": [
            f"({shipment_stride} * i + 13) % {counts['orders']} AS order_id",
            "(hash(i, 18) % 64)::BIGINT AS carrier_id",
            "19000 + (hash(order_id, 13) % 1000)::BIGINT + (hash(i, 19) % 19)::BIGINT AS delivered_day",
            "199 + (hash(i, 20) % 2001)::BIGINT AS freight_cents",
            "(hash(i, 21) % 4096)::BIGINT AS warehouse_id",
            "(hash(i, 22) % 100 < 92)::BIGINT AS shipment_state",
        ],
        "lineitem": [
            f"(hash(i, 23) % {counts['orders']})::BIGINT AS order_id",
            f"(hash(i, 24) % CASE WHEN hash(i, 25) % 100 < 65 THEN {counts['product'] // 20} "
            f"ELSE {counts['product']} END)::BIGINT AS product_id",
            f"(hash(i, 26) % {counts['seller']})::BIGINT AS seller_id",
            "1 + (hash(i, 27) % 12)::BIGINT AS quantity",
            "25 + (hash(i, 28) % 99976)::BIGINT AS unit_cents",
            "(hash(i, 29) % 4101)::BIGINT AS discount_bps",
            "(hash(i, 30) % 100 < 4)::BIGINT AS returned",
        ],
    }


def quote(value):
    return "'" + str(value).replace("'", "''") + "'"


def describe_columns(duckdb, settings, query, names):
    counts = ", ".join(f'COUNT(DISTINCT "{name}") AS "{name}"' for name in names)
    result = subprocess.run(
        [*duckdb, "-csv", "-header", "-c", f"{settings} SELECT COUNT(*) AS row_count, {counts} FROM ({query});"],
        check=True, capture_output=True, text=True,
    )
    row = next(csv.DictReader(io.StringIO(result.stdout)))
    return {
        "row_count": int(row["row_count"]),
        "columns": [{"name": name, "ndv": int(row[name]), "ndv_exact": True} for name in names],
    }


def generate(duckdb, data, divisor, threads, ndv):
    counts = {name: count // divisor for name, count in FULL_ROWS.items()}
    settings = f"SET threads = {threads}; SET preserve_insertion_order = false;"
    report = {}
    for name, cols in expressions(counts).items():
        path = data / f"{name}.parquet"
        query = f"SELECT {', '.join(cols)} FROM range({counts[name]}) t(i)"
        options = (
            "FORMAT PARQUET, COMPRESSION 'UNCOMPRESSED', PARQUET_VERSION 'V1', "
            "DICTIONARY_SIZE_LIMIT 0, WRITE_BLOOM_FILTER false, ROW_GROUP_SIZE 262144"
        )
        print(f"Generating {name} ({counts[name]:,} rows)", flush=True)
        if ndv:
            # QDB reads the TPC-H stats JSON from the Parquet key-value metadata.
            names = [col.rsplit(" AS ", 1)[1] for col in cols]
            stats = describe_columns(duckdb, settings, query, names)
            options += f", KV_METADATA {{stats: {quote(json.dumps(stats, separators=(',', ':')))}}}"
        subprocess.run(
            [*duckdb, "-c", f"{settings} COPY ({query}) TO {quote(path)} ({options});"],
            check=True,
        )
        report[name] = {"bytes": path.stat().st_size, "rows": counts[name]}
    manifest = {"scale_divisor": divisor, "ndv": ndv, "tables": report}
    (data / "dataset.json").write_text(json.dumps(manifest, indent=2) + "\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path, help="New directory for the six Parquet files")
    parser.add_argument("--duckdb", default="duckdb", help="DuckDB CLI (measured with v1.5.5)")
    parser.add_argument("--threads", type=int, default=12)
    parser.add_argument("--scale-divisor", type=int, default=1, help="Divide each table's row count for a smaller dataset")
    parser.add_argument("--ndv", action="store_true", help="Write exact NDV in the TPC-H stats format")
    args = parser.parse_args()
    if args.threads < 1:
        parser.error("--threads must be positive")
    if not 1 <= args.scale_divisor <= FULL_ROWS["product"] // 20:
        parser.error("--scale-divisor must be between 1 and 200000")
    output = args.output.resolve()
    if output.exists():
        parser.error(f"Output directory already exists: {output}")
    output.parent.mkdir(parents=True, exist_ok=True)
    duckdb = [args.duckdb, "-no-init", "-batch", "-bail", "-no-stdin"]
    try:
        with tempfile.TemporaryDirectory(dir=output.parent) as temporary:
            data = Path(temporary) / "data"
            data.mkdir()
            generate(duckdb, data, args.scale_divisor, args.threads, args.ndv)
            data.rename(output)
    except (OSError, subprocess.CalledProcessError) as error:
        raise SystemExit(getattr(error, "stderr", None) or str(error)) from error
    print(f"Dataset written to {output}")


if __name__ == "__main__":
    main()
