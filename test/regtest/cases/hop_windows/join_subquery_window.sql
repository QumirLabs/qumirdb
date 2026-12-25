-- HOP over a join subquery, aggregated by a column of the join, with the window start selected.
-- DuckDB: SELECT 5 * n AS window_start, d.label, count(*) AS c, sum(e.v) AS s FROM e JOIN d ON e.k = d.k, generate_series(0, 100) g(n) WHERE e.ts >= 5 * n AND e.ts < 5 * n + 10 GROUP BY n, d.label;
SELECT window_start, label, count(*) AS c, sum(v) AS s FROM HOP((SELECT e.ts, e.v, d.label FROM e JOIN d ON e.k = d.k), ts, 5, 10) GROUP BY label;
