-- Keys 0 to 9 repeat within the TTL of 300 s, longer than the stream: each partition keeps the first
-- row of each key, in row order, and drops its repeats; a key of the other partition is kept.
SELECT part, k, count(*) AS n, min(ts) AS first_ts, max(ts) AS last_ts
FROM HOP(repeats, ts, INTERVAL '1000' SECOND, INTERVAL '1000' SECOND)
GROUP BY window_start, part, k;
