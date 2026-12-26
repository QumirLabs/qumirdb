SELECT count(*) FROM HOP((SELECT ts + 1 AS ts, k FROM events), ts, 5, 10);
