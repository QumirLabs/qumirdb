WITH c AS (SELECT NULL AS x, id FROM t)
SELECT 'distinct' AS q, id FROM (SELECT DISTINCT NULL AS x, id FROM t) d WHERE id < 2 OR x = 'a'
UNION ALL SELECT 'group', id FROM (SELECT NULL AS x, id FROM t GROUP BY 1, 2) g WHERE id < 2 OR x = 'a'
UNION ALL SELECT 'limit', id FROM (SELECT NULL AS x, id FROM t ORDER BY id LIMIT 3) l WHERE id < 2 OR x = 'a'
UNION ALL SELECT 'cte', id FROM c WHERE id < 2 OR x IN ('a', 'b')
UNION ALL SELECT 'union', id FROM (SELECT NULL AS x, id FROM t UNION ALL SELECT NULL, 9) u WHERE id < 2 OR x = 'a'
ORDER BY 1, 2;
