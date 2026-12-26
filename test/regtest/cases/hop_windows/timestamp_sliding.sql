-- Sliding windows of 3 s every second; the size is a constant expression, folded as any other.
-- DuckDB: SELECT make_timestamp(1000000 * n) AS window_start, k, count(*) AS c, min(name) AS lo FROM (SELECT k, name, unnest(generate_series(CASE WHEN epoch_us(ts) < 3000000 THEN 0 ELSE (epoch_us(ts) - 3000000) // 1000000 + 1 END, epoch_us(ts) // 1000000)) AS n FROM stamps WHERE ts >= TIMESTAMP '1970-01-01') GROUP BY n, k;
SELECT window_start, k, count(*) AS c, min(name) AS lo FROM HOP(stamps, ts, INTERVAL '1' SECOND, 3 * INTERVAL '1' SECOND) GROUP BY window_start, k;
