SELECT window_start, count(*) AS n FROM HOP(events, ts, 5, 10) GROUP BY window_start ORDER BY n;
