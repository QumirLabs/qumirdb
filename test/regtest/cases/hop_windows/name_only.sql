-- Windows that carry neither the time column nor window_start: HOP outputs only name.
-- DuckDB: SELECT name FROM e, generate_series(0, 100) g(n) WHERE ts >= 5 * n AND ts < 5 * n + 10 AND k = 1;
SELECT name FROM HOP(e, ts, 5, 10) WHERE k = 1;
