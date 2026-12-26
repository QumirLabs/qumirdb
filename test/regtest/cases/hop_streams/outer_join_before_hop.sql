SELECT count(*) FROM HOP((SELECT events.ts, t.v FROM events LEFT JOIN t ON events.k = t.k), ts, 5, 10);
