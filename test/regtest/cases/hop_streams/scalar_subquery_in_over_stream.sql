SELECT k, (SELECT max(k) FROM t x WHERE x.k IN (SELECT k FROM events)) FROM t;
