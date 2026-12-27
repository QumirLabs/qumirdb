SELECT s.k FROM events s JOIN HOP((SELECT v AS ts, k FROM t), ts, 5, 10) h ON s.k = h.k;
