SELECT a.v FROM HOP(e, ts, 5, 10) a JOIN HOP(s, ts, 5, 10) b ON a.v = b.w;
