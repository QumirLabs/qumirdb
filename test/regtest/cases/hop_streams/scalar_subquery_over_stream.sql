SELECT k, (SELECT max(k) FROM events) FROM t;
