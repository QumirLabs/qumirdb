SELECT 'semi' AS kind, v FROM w WHERE EXISTS (SELECT 1 FROM t WHERE t.a = w.k)
UNION ALL
SELECT 'anti' AS kind, v FROM w WHERE NOT EXISTS (SELECT 1 FROM t WHERE t.a = w.k)
UNION ALL
SELECT 'semi two keys' AS kind, v FROM w WHERE EXISTS (SELECT 1 FROM t WHERE t.a = w.k AND t.id = w.v)
UNION ALL
SELECT 'anti two keys' AS kind, v FROM w WHERE NOT EXISTS (SELECT 1 FROM t WHERE t.a = w.k AND t.id = w.v)
UNION ALL
SELECT 'semi empty' AS kind, v FROM w WHERE EXISTS (SELECT 1 FROM t WHERE t.a = w.k AND t.id * t.b < 0)
UNION ALL
SELECT 'anti empty' AS kind, v FROM w WHERE NOT EXISTS (SELECT 1 FROM t WHERE t.a = w.k AND t.id * t.b < 0);
