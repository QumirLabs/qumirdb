-- One window holds each partition: its 300000 rows less the late ones.
SELECT part, 300000 - count(*) AS late
FROM HOP(late, ts, INTERVAL '1000' SECOND, INTERVAL '1000' SECOND)
GROUP BY window_start, part;
