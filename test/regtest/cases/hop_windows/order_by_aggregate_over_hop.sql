-- The sort is over all windows: ORDER BY does not add the window key.
-- DuckDB: SELECT v, count(*) AS c FROM e, generate_series(0, 100) g(n) WHERE ts >= 5 * n AND ts < 5 * n + 10 GROUP BY n, v ORDER BY c DESC, v;
SELECT v, count(*) AS c FROM HOP(e, ts, 5, 10) GROUP BY v ORDER BY c DESC, v;
