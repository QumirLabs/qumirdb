SELECT k FROM HOP((SELECT ts, k FROM HOP(events, ts, 5, 10)), ts, 5, 10);
