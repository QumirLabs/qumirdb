-- The window start is in every grouping set.
-- DuckDB: SELECT v, count(*) FROM e, generate_series(0, 100) g(n) WHERE ts >= 5 * n AND ts < 5 * n + 10 GROUP BY n, ROLLUP(v);
SELECT v, count(*) FROM HOP(e, ts, 5, 10) GROUP BY ROLLUP(v);
