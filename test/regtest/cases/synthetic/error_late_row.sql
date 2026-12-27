-- late = fail: the first late row fails the query, naming the watermark and the lateness.
SELECT window_start, count(*) AS n
FROM HOP(strict, ts, INTERVAL '10' SECOND, INTERVAL '10' SECOND)
GROUP BY window_start;
