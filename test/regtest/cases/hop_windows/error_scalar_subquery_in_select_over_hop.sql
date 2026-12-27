SELECT v, (SELECT count(*) FROM HOP(s, ts, 5, 10)) FROM e;
