-- GROUP BY another column with the window selected: the window start is the first key.
-- DuckDB: SELECT 5 * n AS window_start, 5 * n + 10 AS window_end, k, count(*) AS c, max(name) AS hi FROM e, generate_series(0, 100) g(n) WHERE ts >= 5 * n AND ts < 5 * n + 10 GROUP BY n, k;
SELECT window_start, window_end, k, count(*) AS c, max(name) AS hi FROM HOP(e, ts, 5, 10) GROUP BY k;
