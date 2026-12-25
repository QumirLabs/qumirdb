-- GROUP BY window_end and HAVING on it: one group per window.
-- DuckDB: SELECT 5 * n + 10 AS window_end, count(*) AS c, sum(v) AS s FROM e, generate_series(0, 100) g(n) WHERE ts >= 5 * n AND ts < 5 * n + 10 GROUP BY n HAVING 5 * n + 10 > 20;
SELECT window_end, count(*) AS c, sum(v) AS s FROM HOP(e, ts, 5, 10) GROUP BY window_end HAVING window_end > 20;
