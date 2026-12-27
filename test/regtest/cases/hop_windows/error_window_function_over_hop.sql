SELECT v, rank() OVER (ORDER BY ts) FROM HOP(e, ts, 5, 10);
