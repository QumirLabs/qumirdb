-- As dedup_keys_at_the_cap with stream:max_dedup_keys one key lower: the second batch fails the query.
SELECT window_start, count(*) AS n
FROM HOP(stalled_keys, ts, INTERVAL '1' SECOND, INTERVAL '1' SECOND)
GROUP BY window_start;
