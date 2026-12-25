-- HOP is the larger input, so the join probes it and builds d.
-- DuckDB: SELECT d.label, count(*) AS c, sum(e.v) AS s FROM e, generate_series(0, 100) g(n), d WHERE e.ts >= 5 * n AND e.ts < 5 * n + 10 AND e.k = d.k GROUP BY n, d.label;
SELECT d.label, count(*) AS c, sum(h.v) AS s FROM HOP(e, ts, 5, 10) h JOIN d ON h.k = d.k GROUP BY d.label;
