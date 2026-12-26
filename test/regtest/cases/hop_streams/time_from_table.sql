SELECT count(*) FROM HOP((SELECT t.id AS ts, events.k FROM events JOIN t ON events.k = t.k), ts, 5, 10);
