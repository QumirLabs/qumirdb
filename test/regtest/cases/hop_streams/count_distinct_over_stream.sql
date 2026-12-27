SELECT count(DISTINCT k) FROM HOP(events, ts, 5, 10);
