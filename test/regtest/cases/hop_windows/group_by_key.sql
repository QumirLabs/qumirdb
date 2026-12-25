-- DuckDB: SELECT k, count(*) AS c, sum(v) AS s, max(name) AS hi FROM e, generate_series(0, 100) g(n) WHERE ts >= 5 * n AND ts < 5 * n + 10 GROUP BY n, k;
SELECT k, count(*) AS c, sum(v) AS s, max(name) AS hi FROM HOP(e, ts, 5, 10) GROUP BY k;
