-- A new key a second, dedup_ttl 10 s: past each batch of 262144 rows the lane keeps the 11 keys at
-- or above W_p less the TTL, those that can still match, which is what stream:max_dedup_keys counts.
-- Every window keeps its 10 rows.
SELECT window_start, count(*) AS n
FROM HOP(advancing_keys, ts, INTERVAL '10' SECOND, INTERVAL '10' SECOND)
GROUP BY window_start
HAVING count(*) <> 10 OR window_start < TIMESTAMP '2026-01-01 00:00:30';
