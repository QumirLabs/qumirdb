-- A size that is not a multiple of the slide: a row is in two or three windows.
-- DuckDB: SELECT count(*) AS c, min(ts) AS lo, max(ts) AS hi FROM e, generate_series(0, 100) g(n) WHERE ts >= 3 * n AND ts < 3 * n + 7 GROUP BY n;
SELECT count(*) AS c, min(ts) AS lo, max(ts) AS hi FROM HOP(e, ts, 3, 7);
