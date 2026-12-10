SELECT 'count' AS q, t.c AS c FROM t WHERE EXISTS (SELECT count(*) FROM v WHERE v.a = t.a)
UNION ALL
SELECT 'no count', t.c FROM t WHERE NOT EXISTS (SELECT count(*) FROM v WHERE v.a = t.a)
UNION ALL
SELECT 'max over none', t.c FROM t WHERE EXISTS (SELECT max(v.e) FROM v WHERE v.a = t.a AND v.e > 1000)
UNION ALL
SELECT 'window', t.c FROM t WHERE EXISTS (SELECT sum(count(*)) OVER () FROM v WHERE v.a = t.a AND v.e > 1000)
UNION ALL
SELECT 'grouped', t.c FROM t
WHERE NOT EXISTS (SELECT * FROM (SELECT count(*) AS n FROM v WHERE v.e > 1000 GROUP BY v.a) g);
