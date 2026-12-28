-- A TTL of 100 s: before the second 2^18-row batch, at W 262.143 s, the keys kept below 162.143 s are
-- evicted, so the batch keeps the first row of each key again; within a batch no key is evicted.
SELECT part, k, count(*) AS n, min(ts) AS first_ts, max(ts) AS last_ts
FROM HOP(evicted, ts, INTERVAL '1000' SECOND, INTERVAL '1000' SECOND)
GROUP BY window_start, part, k;
