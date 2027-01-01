WITH l AS (SELECT CAST(a AS DECIMAL(18,4)) AS x FROM t),
     r AS (SELECT CAST(a AS DECIMAL(9,2)) AS m, CAST(CASE WHEN a < 0 THEN 0 ELSE a END AS DECIMAL(38,2)) AS s FROM t)
SELECT 'left' AS kind, x, m, s FROM l LEFT JOIN r ON x = m AND x = s
UNION ALL
SELECT 'left, no other key', x, m, s FROM l LEFT JOIN r ON x = s
UNION ALL
SELECT 'full', x, m, s FROM l FULL JOIN r ON x = m AND x = s
UNION ALL
SELECT 'full, no other key', x, m, s FROM l FULL JOIN r ON x = s;
