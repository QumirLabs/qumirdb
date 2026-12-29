-- The left branch is DISTINCT per window; set operations compare NULLs as equal.
-- DuckDB: SELECT v FROM (SELECT DISTINCT n, v FROM e, generate_series(0, 100) g(n) WHERE ts >= 5 * n AND ts < 5 * n + 10) w WHERE EXISTS (SELECT 1 FROM e x WHERE x.v IS NOT DISTINCT FROM w.v);
SELECT v FROM HOP(e, ts, 5, 10) INTERSECT SELECT v FROM e;
