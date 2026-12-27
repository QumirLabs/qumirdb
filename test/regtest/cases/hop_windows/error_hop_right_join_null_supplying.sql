SELECT count(*) FROM HOP(e, ts, 5, 10) h RIGHT JOIN s ON h.v = s.w;
