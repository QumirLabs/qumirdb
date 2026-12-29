-- The outer HOP windows the inner window starts, renamed: 10-unit windows of 5-unit ones.
-- DuckDB: SELECT 10 * m AS window_start, count(*) AS c FROM e, generate_series(0, 100) g(n), generate_series(0, 100) h(m) WHERE ts >= 5 * n AND ts < 5 * n + 10 AND 5 * n >= 10 * m AND 5 * n < 10 * m + 20 GROUP BY m;
SELECT window_start, count(*) AS c FROM HOP((SELECT window_start AS ws, v FROM HOP(e, ts, 5, 10)), ws, 10, 20) GROUP BY window_start;
