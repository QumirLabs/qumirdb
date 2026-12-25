-- No window holds a row, so even the aggregate without GROUP BY gives no row.
-- DuckDB: SELECT count(*) AS c, sum(v) AS s FROM e, generate_series(0, 100) g(n) WHERE ts >= 5 * n AND ts < 5 * n + 10 GROUP BY n;
SELECT count(*) AS c, sum(v) AS s FROM HOP(e, ts, 5, 10);
