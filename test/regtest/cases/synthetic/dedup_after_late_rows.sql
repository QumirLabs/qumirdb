-- Times go back by up to 20 ms past a lateness of 5 ms, with a TTL of 262.137 s: the late rows of key
-- 0 in partition 0 and of keys 5 and 6 in partition 1, at the start of the second 2^18-row batch, are
-- the first rows past the TTL. They are dropped as late and keep no key, so the next row of their key
-- is kept.
SELECT part, k, count(*) AS n, min(ts) AS first_ts, max(ts) AS last_ts
FROM HOP(late_repeats, ts, INTERVAL '1000' SECOND, INTERVAL '1000' SECOND)
GROUP BY window_start, part, k;
