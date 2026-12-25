-- With an alias, the window columns are h.window_start and h.window_end, like the input columns.
-- DuckDB: SELECT k, ts, 5 * n AS window_start, 5 * n + 10 AS window_end FROM e, generate_series(0, 100) g(n) WHERE ts >= 5 * n AND ts < 5 * n + 10 AND k <> 2 AND 5 * n + 10 <= 20;
SELECT h.k, h.ts, h.window_start, h.window_end FROM HOP(e, ts, 5, 10) AS h WHERE h.k <> 2 AND h.window_end <= 20;
