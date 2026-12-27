SELECT count(*) FROM HOP(e, ts, 5, 10) a, HOP(s, ts, 5, 10) b WHERE a.v = b.w;
