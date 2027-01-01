WITH a AS (SELECT v FROM r LIMIT 200), b AS (SELECT v FROM r LIMIT 200), c AS (SELECT v, v + 1 AS w FROM b),
    d AS (SELECT v FROM r OFFSET 200)
SELECT 'limit' AS definition, count(x.v) AS missing FROM a AS x WHERE NOT EXISTS (SELECT 1 FROM a AS y WHERE y.v = x.v)
UNION ALL
SELECT 'nested limit', count(x.v) FROM c AS x WHERE NOT EXISTS (SELECT 1 FROM c AS y WHERE y.v = x.v AND y.w = x.w)
UNION ALL
SELECT 'offset', count(x.v) FROM d AS x WHERE NOT EXISTS (SELECT 1 FROM d AS y WHERE y.v = x.v);
