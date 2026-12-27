SELECT v FROM HOP((SELECT ts, v FROM HOP(e, ts, 5, 10)), ts, 5, 10);
