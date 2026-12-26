SELECT w.n, t.v FROM (SELECT k, count(*) AS n FROM HOP(events, ts, 5, 10) GROUP BY k) w JOIN t ON w.k = t.k;
