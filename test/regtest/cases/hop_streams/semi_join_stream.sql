SELECT count(*) FROM t LEFT SEMI JOIN HOP(events, ts, 5, 10) h ON t.k = h.k;
