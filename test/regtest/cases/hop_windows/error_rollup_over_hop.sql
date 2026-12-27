SELECT v, count(*) FROM HOP(e, ts, 5, 10) GROUP BY ROLLUP(v);
