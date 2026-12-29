-- The row is in two windows, and LIMIT keeps one copy.
-- DuckDB: SELECT name FROM e, generate_series(0, 100) g(n) WHERE ts >= 5 * n AND ts < 5 * n + 10 AND k = 3 AND v IS NULL LIMIT 1;
SELECT name FROM HOP(e, ts, 5, 10) WHERE k = 3 AND v IS NULL LIMIT 1;
