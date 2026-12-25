-- Window n covers [3 + 4n, 11 + 4n).
-- DuckDB: SELECT k, count(*) AS c, min(ts) AS lo FROM e, generate_series(0, 100) g(n) WHERE ts >= 3 + 4 * n AND ts < 3 + 4 * n + 8 GROUP BY n, k;
SELECT k, count(*) AS c, min(ts) AS lo FROM HOP(e, ts, 4, 8, 3) GROUP BY k;
