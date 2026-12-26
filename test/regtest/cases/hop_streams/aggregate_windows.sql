SELECT sum(n) FROM (SELECT k, count(*) AS n FROM HOP(events, ts, 5, 10) GROUP BY k) w;
