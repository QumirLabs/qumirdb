SELECT id, x = 'a' AS eq FROM (SELECT NULL AS x, id FROM t) q
WHERE id < 3 OR x IN ('a', 'b')
ORDER BY id;
