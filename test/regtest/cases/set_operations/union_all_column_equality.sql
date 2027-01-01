-- The columns of a branch go by position, whatever their names are.
SELECT 'join' AS kind, x, y, r.a AS z
FROM (SELECT a AS x, b AS y FROM lc UNION ALL SELECT a, b FROM rc) JOIN r ON x = r.a AND y = r.a
UNION ALL
SELECT 'where', x, y, z
FROM (SELECT a AS x, b AS y, 1 AS z FROM rc
      UNION ALL
      (SELECT a AS y, b AS z, 1 AS x FROM lc INTERSECT SELECT a, b, 1 FROM lc))
WHERE x = y;
