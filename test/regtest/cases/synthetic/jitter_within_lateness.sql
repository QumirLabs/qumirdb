-- Times go back by up to 5 ms, as far as the lateness reaches: no row is late, and the windows hold
-- every row, also across the 2^18-row batch boundary.
SELECT window_start, part, count(*) AS n, min(ts) AS first_ts, max(ts) AS last_ts, sum(v) AS total
FROM HOP(jittered, ts, INTERVAL '5' SECOND, INTERVAL '10' SECOND)
GROUP BY window_start, part;
