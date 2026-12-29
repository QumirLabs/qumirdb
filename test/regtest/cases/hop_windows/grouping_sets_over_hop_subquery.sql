-- The subquery hides the window start, and it is still in every grouping set.
-- DuckDB: SELECT k, v, count(*) AS c FROM e, generate_series(0, 100) g(n) WHERE ts >= 5 * n AND ts < 5 * n + 10 GROUP BY n, GROUPING SETS ((k), (v));
SELECT k, v, count(*) AS c FROM (SELECT k, v FROM HOP(e, ts, 5, 10)) q GROUP BY GROUPING SETS ((k), (v));
