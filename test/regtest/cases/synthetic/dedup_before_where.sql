-- The scan drops the repeats before the query filters: the row at 0 s is filtered out but still
-- keeps its key, so the rows at 11, 22, ... 99 s are kept, not those at 1, 12, ... 89 s.
SELECT window_start, count(*) AS n
FROM HOP(one_key, ts, INTERVAL '1' SECOND, INTERVAL '1' SECOND)
WHERE ts > TIMESTAMP '2026-01-01T00:00:00Z'
GROUP BY window_start;
