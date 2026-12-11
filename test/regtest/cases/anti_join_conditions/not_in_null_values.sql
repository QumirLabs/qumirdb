SELECT 'null operand' AS form, id FROM t WHERE a NOT IN (SELECT k FROM s WHERE k > 1)
UNION ALL
SELECT 'null in list', id FROM t WHERE id NOT IN (SELECT k FROM w)
UNION ALL
SELECT 'empty list', id FROM t WHERE a NOT IN (SELECT k FROM s WHERE k > 100)
UNION ALL
SELECT 'string key', m FROM ts WHERE k NOT IN (SELECT k FROM ws WHERE m = 1);
