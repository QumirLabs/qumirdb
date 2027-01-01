-- HOP over s is the smaller input, so the join builds it and probes e. The window [5, 15) starts at the second row of its
-- batch, so the NULL mask of n starts inside a byte.
-- DuckDB: SELECT e.name, count(*) AS c, sum(s.w) AS w, sum(s.n) AS n FROM s, generate_series(0, 100) g(n), e WHERE s.ts >= 5 * g.n AND s.ts < 5 * g.n + 10 AND s.k = e.k GROUP BY g.n, e.name;
SELECT e.name, count(*) AS c, sum(h.w) AS w, sum(h.n) AS n FROM HOP(s, ts, 5, 10) h JOIN e ON h.k = e.k GROUP BY e.name;
