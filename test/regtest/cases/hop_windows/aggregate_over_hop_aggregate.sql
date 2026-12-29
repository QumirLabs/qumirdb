-- The outer aggregate groups the groups of each window.
-- DuckDB: SELECT max(c) FROM (SELECT n, v, count(*) AS c FROM e, generate_series(0, 100) g(n) WHERE ts >= 5 * n AND ts < 5 * n + 10 GROUP BY n, v) q GROUP BY n;
SELECT max(c) FROM (SELECT v, count(*) AS c FROM HOP(e, ts, 5, 10) GROUP BY v) q;
