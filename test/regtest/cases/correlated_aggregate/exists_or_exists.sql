SELECT t.c FROM t
WHERE t.a IN (1, 2) AND (EXISTS (SELECT count(*) FROM v WHERE v.a = t.a) OR EXISTS (SELECT 1 FROM v WHERE v.a = t.a));
