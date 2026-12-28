-- Event time stalls at the start, so the one window stays open while keys from a million values make
-- 259243 groups, as many as stream:max_window_groups allows; HAVING on the count, which stays above the
-- aggregate, keeps the answer short.
SELECT window_start, k, count(*) AS n
FROM HOP(stalled, ts, INTERVAL '1' SECOND, INTERVAL '1' SECOND)
GROUP BY window_start, k
HAVING count(*) >= 5;
