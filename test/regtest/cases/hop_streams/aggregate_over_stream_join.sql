SELECT t.k, count(*) FROM events s JOIN t ON s.k = t.k GROUP BY t.k;
