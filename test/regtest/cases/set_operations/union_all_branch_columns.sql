-- Every branch has the names and types of the union. A filter drops the first branch, and one or two
-- are left; then a condition needs the type of the union in each branch, also in one with a NULL.
SELECT x, y || '1' AS y, z * 2000000000 AS z
FROM (SELECT 1 AS x, 'l' AS y, a AS z FROM l
      UNION ALL (SELECT b AS y, 'rc' AS x, 2 AS p FROM rc EXCEPT SELECT a, 'rc', 2 FROM lc))
WHERE x = 2
UNION ALL
SELECT x, y || '2', z * 2000000000
FROM (SELECT 1 AS x, 'l' AS y, a AS z FROM l
      UNION ALL SELECT a AS p, NULL AS q, 2 AS r FROM rc
      UNION ALL SELECT a, 'r', 3 FROM r)
WHERE x = 2
UNION ALL
SELECT x, y || '3', z
FROM (SELECT a AS x, 'l' AS y, CAST(a AS INTEGER) AS z FROM l UNION ALL SELECT a, NULL, a FROM r)
WHERE z * 2000000000 > 5000000000 AND y || '3' = 'l3';
