-- Batches of three rows: out of time order, with a NULL time, and in order (#1271). The
-- window [0, 4) holds the times 0 and 3 only, not 6 and 9.
-- DuckDB: SELECT 2 * n AS window_start, count(*) AS c, min(t) AS lo, max(t) AS hi, min(name) AS lo_name FROM u, generate_series(0, 100) g(n) WHERE t >= 2 * n AND t < 2 * n + 4 GROUP BY n;
SELECT window_start, count(*) AS c, min(t) AS lo, max(t) AS hi, min(name) AS lo_name FROM HOP(u, t, 2, 4) GROUP BY window_start;
