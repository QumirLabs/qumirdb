-- An input column of HOP named $window_start is an ordinary column: the aggregate
-- groups by the window, not by it.
-- DuckDB: SELECT count(*) FROM e, generate_series(0, 100) g(n) WHERE ts >= 5 * n AND ts < 5 * n + 10 GROUP BY n;
SELECT count(*) FROM HOP((SELECT ts, k AS "$window_start" FROM e), ts, 5, 10);
