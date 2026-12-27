SELECT k, count(*) FROM HOP(events, ts, 5, 10) GROUP BY ROLLUP(k);
