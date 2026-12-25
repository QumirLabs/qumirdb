-- One row per non-empty window: the aggregate groups by $window_start first. Rows
-- before the first window and rows with a NULL time are in no window.
-- DuckDB: SELECT count(*) AS c, count(v) AS cv, sum(v) AS s, min(name) AS lo FROM e, generate_series(0, 100) g(n) WHERE ts >= 5 * n AND ts < 5 * n + 10 GROUP BY n;
SELECT count(*) AS c, count(v) AS cv, sum(v) AS s, min(name) AS lo FROM HOP(e, ts, 5, 10);
