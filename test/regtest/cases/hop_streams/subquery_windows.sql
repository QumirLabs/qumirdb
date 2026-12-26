SELECT window_start, count(*) FROM HOP(events, ts, 5, 10) GROUP BY window_start HAVING count(*) > (SELECT count(*) FROM t);
