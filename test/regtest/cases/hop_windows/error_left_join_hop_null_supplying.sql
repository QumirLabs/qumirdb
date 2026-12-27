SELECT count(*) FROM s LEFT JOIN HOP(e, ts, 5, 10) h ON h.v = s.w;
