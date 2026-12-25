-- Without an alias the window columns are hop.window_start and hop.window_end, and the
-- input columns keep their qualifier.
-- DuckDB: SELECT e.name, 5 * n AS window_start, 5 * n + 10 AS window_end FROM e, generate_series(0, 100) g(n) WHERE ts >= 5 * n AND ts < 5 * n + 10 AND e.k = 3;
SELECT e.name, hop.window_start, hop.window_end FROM HOP(e, ts, 5, 10) WHERE e.k = 3;
