-- A TIMESTAMP time with INTERVAL slide and size: window n covers [2n, 2n + 2) seconds after
-- 1970-01-01T00:00:00Z, and window_end is the TIMESTAMP window_start + 2 s. The row before 1970
-- and the NULL time are in no window.
-- DuckDB: SELECT make_timestamp(2000000 * n) AS window_start, make_timestamp(2000000 * n + 2000000) AS window_end, count(*) AS c, sum(v) AS s FROM (SELECT v, epoch_us(ts) // 2000000 AS n FROM stamps WHERE ts >= TIMESTAMP '1970-01-01') GROUP BY n;
SELECT window_start, window_end, count(*) AS c, sum(v) AS s FROM HOP(stamps, ts, INTERVAL '2' SECOND, INTERVAL '2' SECOND);
