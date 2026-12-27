SELECT v FROM e WHERE v > (SELECT max(w) FROM HOP(s, ts, 5, 10) h WHERE h.w = e.v);
