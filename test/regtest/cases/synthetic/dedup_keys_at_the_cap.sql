-- Event time stalls at the start (10^12 rows a virtual second) while keys come from a million values:
-- no key is evicted, and the lane keeps 259243 keys, as many as stream:max_dedup_keys allows.
SELECT window_start, count(*) AS n
FROM HOP(stalled_keys, ts, INTERVAL '1' SECOND, INTERVAL '1' SECOND)
GROUP BY window_start;
