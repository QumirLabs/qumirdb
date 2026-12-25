-- Unqualified window names over an INTEGER time: window_end = window_start + size in
-- the time type. Without GROUP BY the window start is the key, the end follows from it.
-- DuckDB: SELECT CAST(3 + 4 * n AS INTEGER) AS window_start, CAST(3 + 4 * n + 8 AS INTEGER) AS window_end, count(*) AS c, sum(v) AS s FROM e, generate_series(0, 100) g(n) WHERE ts >= 3 + 4 * n AND ts < 3 + 4 * n + 8 GROUP BY n;
SELECT window_start, window_end, count(*) AS c, sum(v) AS s FROM HOP((SELECT CAST(ts AS INTEGER) AS t, v FROM e), t, 4, 8, 3);
