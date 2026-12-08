SELECT 'exists string' AS kind, v FROM ws WHERE EXISTS (SELECT 1 FROM ts WHERE ts.k = ws.k)
UNION ALL
SELECT 'not exists string' AS kind, v FROM ws WHERE NOT EXISTS (SELECT 1 FROM ts WHERE ts.k = ws.k)
UNION ALL
SELECT 'in string' AS kind, v FROM ws WHERE k IN (SELECT k FROM ts)
UNION ALL
SELECT 'in int' AS kind, v FROM ws WHERE m IN (SELECT m FROM ts)
UNION ALL
SELECT 'in two keys' AS kind, v FROM ws WHERE EXISTS (SELECT 1 FROM ts WHERE ts.k = ws.k AND ts.m = ws.m)
UNION ALL
SELECT 'intersect string' AS kind, strlen(k) FROM (SELECT k FROM ws INTERSECT SELECT k FROM ts)
UNION ALL
SELECT 'except string' AS kind, coalesce(strlen(k), -1) FROM (SELECT k FROM ws EXCEPT SELECT k FROM ts)
UNION ALL
SELECT 'intersect int' AS kind, coalesce(m, -1) FROM (SELECT m FROM ws INTERSECT SELECT m FROM ts)
UNION ALL
SELECT 'except int' AS kind, coalesce(m, -1) FROM (SELECT m FROM ws EXCEPT SELECT m FROM ts);
