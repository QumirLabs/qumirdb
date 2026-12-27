SELECT count(*) FROM s FULL JOIN HOP(e, ts, 5, 10) h ON h.v = s.w;
