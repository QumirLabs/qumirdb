-- DISTINCT is per window: a value is repeated once per window that holds it.
-- DuckDB: SELECT v FROM (SELECT DISTINCT n, v FROM e, generate_series(0, 100) g(n) WHERE ts >= 5 * n AND ts < 5 * n + 10) w;
SELECT DISTINCT v FROM HOP(e, ts, 5, 10);
