-- Times go back by up to 20 ms, past the lateness of 5 ms: the rows of the second 2^18-row batch
-- below the watermark of the first, its max time less 5 ms, are dropped.
SELECT window_start, part, count(*) AS n, min(ts) AS first_ts, max(ts) AS last_ts, sum(v) AS total
FROM HOP(late, ts, INTERVAL '10' SECOND, INTERVAL '10' SECOND)
GROUP BY window_start, part;
