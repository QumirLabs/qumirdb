-- A user column named $window_start beside HOP: the window column is internal, so
-- the two do not clash and the aggregate groups by the window.
-- DuckDB: SELECT count(*) FROM d, e, generate_series(0, 100) g(n) WHERE ts >= 5 * n AND ts < 5 * n + 10 GROUP BY n;
SELECT count(*) FROM (SELECT k AS "$window_start" FROM d), (SELECT k FROM HOP(e, ts, 5, 10)) s;
