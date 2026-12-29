-- DuckDB: SELECT 5 * n AS window_start, name FROM e, generate_series(0, 100) g(n) WHERE ts >= 5 * n AND ts < 5 * n + 10 ORDER BY window_start DESC, name LIMIT 4 OFFSET 1;
SELECT window_start, name FROM HOP(e, ts, 5, 10) ORDER BY window_start DESC, name LIMIT 4 OFFSET 1;
