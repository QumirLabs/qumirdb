-- As window_groups_at_the_cap with stream:max_window_groups one group lower: the last new group fails
-- the query, after the first batch's watermark at the window start.
SELECT window_start, k, count(*) AS n
FROM HOP(stalled, ts, INTERVAL '1' SECOND, INTERVAL '1' SECOND)
GROUP BY window_start, k
HAVING count(*) >= 5;
