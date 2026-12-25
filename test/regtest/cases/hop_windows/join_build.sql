-- HOP over s is the smaller input, so the join builds it and probes e.
-- DuckDB: SELECT e.name, count(*) AS c, sum(s.w) AS w FROM s, generate_series(0, 100) g(n), e WHERE s.ts >= 5 * n AND s.ts < 5 * n + 10 AND s.k = e.k GROUP BY n, e.name;
SELECT e.name, count(*) AS c, sum(h.w) AS w FROM HOP(s, ts, 5, 10) h JOIN e ON h.k = e.k GROUP BY e.name;
