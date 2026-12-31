SELECT 'exists' AS kind, t.value FROM t
WHERE EXISTS (SELECT 1 FROM u WHERE u.value = t.value AND u.key = u.key)
UNION ALL
SELECT 'not exists', t.value FROM t
WHERE NOT EXISTS (SELECT 1 FROM u WHERE u.value = t.value AND u.key = u.key);
