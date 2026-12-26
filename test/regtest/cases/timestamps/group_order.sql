SELECT CAST(ts AS DATE) AS day, min(ts) AS lo, max(ts_ns) AS hi, max(ts - ts_ms) AS longest, count(*) AS c
FROM stamps GROUP BY CAST(ts AS DATE) ORDER BY lo DESC;
