-- e has eight rows per key, but the aggregate of windows keeps e below the join whole.
-- DuckDB: SELECT s.k, count(*) AS c, sum(e.v) AS v FROM s, generate_series(0, 100) g(n), e WHERE s.ts >= 5 * n AND s.ts < 5 * n + 10 AND s.k = e.k GROUP BY n, s.k;
SELECT h.k, count(*) AS c, sum(e.v) AS v FROM HOP(s, ts, 5, 10) h JOIN e ON h.k = e.k GROUP BY h.k;
