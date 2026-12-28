-- One key a second with a TTL of 10 s, all in one batch: the rows at 0, 11, 22, ... 99 s are kept.
SELECT window_start, count(*) AS n
FROM HOP(one_key, ts, INTERVAL '1' SECOND, INTERVAL '1' SECOND)
GROUP BY window_start;
