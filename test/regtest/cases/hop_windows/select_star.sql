-- * gives the input columns, then window_start and window_end: they are columns of the relation.
-- DuckDB: SELECT ts, k, v, name, 5 * n AS window_start, 5 * n + 10 AS window_end FROM e, generate_series(0, 100) g(n) WHERE ts >= 5 * n AND ts < 5 * n + 10 AND k = 1;
SELECT * FROM HOP(e, ts, 5, 10) AS h WHERE h.k = 1;
