-- HOP over join lanes partitioned by k keeps their partitions, so the aggregate by
-- the window and k needs no exchange. The join keeps the time order of e, its probe side.
-- DuckDB: SELECT e.k, count(*) AS c, sum(e.v) AS s FROM e, d, generate_series(0, 100) g(n) WHERE e.k = d.k AND e.ts >= 5 * n AND e.ts < 5 * n + 10 GROUP BY n, e.k;
SELECT k, count(*) AS c, sum(v) AS s FROM HOP((SELECT e.ts, e.k, e.v FROM e JOIN d ON e.k = d.k), ts, 5, 10) GROUP BY k;
