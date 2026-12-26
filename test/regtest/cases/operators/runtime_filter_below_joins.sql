-- The filter of b is tested below the anti join, whose work it saves, but above
-- the join with a, whose own filter already drops most rows of the scan.
SELECT 'below' AS place, t.m, count(*) AS n
FROM (SELECT t.m FROM t LEFT JOIN r ON t.k = r.rk WHERE r.rk IS NULL) t JOIN t b ON t.m = b.m
WHERE b.k = 4 GROUP BY t.m
UNION ALL
SELECT 'above' AS place, t.m, count(*) AS n
FROM t JOIN t a ON t.k = a.k JOIN t b ON t.m = b.m
WHERE a.m = 'MAIL' AND a.n = 'COD' AND b.k = 4 GROUP BY t.m;
