SELECT 'semi' AS kind, v FROM w WHERE EXISTS (SELECT 1 FROM t WHERE t.a = w.k)
UNION ALL
SELECT 'anti' AS kind, v FROM w WHERE NOT EXISTS (SELECT 1 FROM t WHERE t.a = w.k)
UNION ALL
SELECT 'semi two keys' AS kind, v FROM w WHERE EXISTS (SELECT 1 FROM t WHERE t.a = w.k AND t.id = w.v)
UNION ALL
SELECT 'anti two keys' AS kind, v FROM w WHERE NOT EXISTS (SELECT 1 FROM t WHERE t.a = w.k AND t.id = w.v)
UNION ALL
SELECT 'semi residual' AS kind, v FROM w WHERE EXISTS (SELECT 1 FROM t WHERE t.id = w.v AND t.a <> w.k)
UNION ALL
SELECT 'anti residual' AS kind, v FROM w WHERE NOT EXISTS (SELECT 1 FROM t WHERE t.id = w.v AND t.a <> w.k)
UNION ALL
SELECT 'semi empty' AS kind, v FROM w WHERE EXISTS (SELECT 1 FROM t WHERE t.a = w.k AND t.id * t.b < 0)
UNION ALL
SELECT 'anti empty' AS kind, v FROM w WHERE NOT EXISTS (SELECT 1 FROM t WHERE t.a = w.k AND t.id * t.b < 0)
UNION ALL
SELECT 'in string' AS kind, v FROM ws WHERE k IN (SELECT k FROM ts)
UNION ALL
SELECT 'not exists string' AS kind, v FROM ws WHERE NOT EXISTS (SELECT 1 FROM ts WHERE ts.k = ws.k)
UNION ALL
SELECT 'exists string and int' AS kind, v FROM ws WHERE EXISTS (SELECT 1 FROM ts WHERE ts.k = ws.k AND ts.m = ws.m)
UNION ALL
SELECT 'intersect string' AS kind, strlen(k) FROM (SELECT k FROM ws INTERSECT SELECT k FROM ts)
UNION ALL
SELECT 'except string' AS kind, coalesce(strlen(k), -1) FROM (SELECT k FROM ws EXCEPT SELECT k FROM ts);
