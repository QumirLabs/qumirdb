-- GROUP BY window_start names the window key that an aggregate over HOP has anyway: one key.
-- DuckDB: SELECT 5 * n AS window_start, count(*) AS c, sum(v) AS s FROM e, generate_series(0, 100) g(n) WHERE ts >= 5 * n AND ts < 5 * n + 10 GROUP BY n;
SELECT window_start, count(*) AS c, sum(v) AS s FROM HOP(e, ts, 5, 10) GROUP BY window_start;
