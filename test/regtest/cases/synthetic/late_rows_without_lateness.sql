-- late = drop with lateness 0: a row of the second 2^18-row batch below the max time of the first is
-- dropped; a time below the row before it within a batch is not late.
SELECT part, 300000 - count(*) AS late
FROM HOP(unbounded, ts, INTERVAL '1000' SECOND, INTERVAL '1000' SECOND)
GROUP BY window_start, part;
