-- A TTL of 100 s over 300 s: a repeat more than 100 s after the last kept row of its key is kept,
-- so each key is kept 3 times in each partition.
SELECT part, k, count(*) AS n, min(ts) AS first_ts, max(ts) AS last_ts
FROM HOP(past_ttl, ts, INTERVAL '1000' SECOND, INTERVAL '1000' SECOND)
GROUP BY window_start, part, k;
