SELECT count(*) FROM HOP(e, ts, 5, 10) h FULL JOIN s ON h.v = s.w;
