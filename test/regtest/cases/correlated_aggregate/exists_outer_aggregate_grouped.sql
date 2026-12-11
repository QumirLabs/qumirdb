SELECT t.a, NOT EXISTS (SELECT max(t.c) FROM v WHERE v.a = t.a) FROM t GROUP BY t.a ORDER BY t.a;
