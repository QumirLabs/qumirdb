SELECT count(*) FROM HOP(events, ts, 5, 10) a, events b WHERE a.k = b.k;
