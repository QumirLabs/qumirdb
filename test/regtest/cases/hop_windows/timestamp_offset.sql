-- Window n covers [0.5 + 2n, 4.5 + 2n) seconds after 1970-01-01T00:00:00Z.
-- DuckDB: SELECT make_timestamp(500000 + 2000000 * n) AS window_start, count(*) AS c, max(ts) AS hi FROM (SELECT ts, unnest(generate_series(CASE WHEN epoch_us(ts) - 500000 < 4000000 THEN 0 ELSE (epoch_us(ts) - 4500000) // 2000000 + 1 END, (epoch_us(ts) - 500000) // 2000000)) AS n FROM stamps WHERE epoch_us(ts) >= 500000) GROUP BY n;
SELECT window_start, count(*) AS c, max(ts) AS hi FROM HOP(stamps, ts, INTERVAL '2' SECOND, INTERVAL '4' SECOND, INTERVAL '500' MILLISECOND);
