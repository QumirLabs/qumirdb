-- As dedup_after_eviction, with times that go back by up to 20 ms past a lateness of 5 ms: the late
-- rows at the start of the second batch are dropped as late and keep no key, so the next row of their
-- key is kept (keys 0 and 8 of partition 0, keys 5, 6 and 9 of partition 1).
SELECT part, k, count(*) AS n, min(ts) AS first_ts, max(ts) AS last_ts
FROM HOP(late_repeats, ts, INTERVAL '1000' SECOND, INTERVAL '1000' SECOND)
GROUP BY window_start, part, k;
