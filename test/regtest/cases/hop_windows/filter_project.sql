-- Without an aggregate a row comes once per window that holds it; strings pass through.
-- DuckDB: SELECT ts, name, v + 1 AS w FROM e, generate_series(0, 100) g(n) WHERE ts >= 5 * n AND ts < 5 * n + 10 AND k <> 2;
SELECT ts, name, v + 1 AS w FROM HOP(e, ts, 5, 10) WHERE k <> 2;
