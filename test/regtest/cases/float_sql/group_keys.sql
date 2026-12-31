-- Float keys beside integer ones: -0 joins 0 and NaN of either sign is one key there too.
WITH v AS (SELECT id, d FROM t WHERE id > 1 UNION ALL SELECT id, -d FROM t WHERE id IN (3, 4, 5))
SELECT 'double' AS kind, k, d + 0 AS v, count(*) AS c, sum(id) AS s FROM (SELECT id, id % 2 AS k, d FROM v) q
GROUP BY k, d
UNION ALL
SELECT 'real', k, f + CAST(0 AS REAL), count(*), sum(id) + b
FROM (SELECT id, id % 2 AS k, CAST(d AS REAL) AS f, CAST(id % 2 * 100 AS BIGINT) AS b FROM v) q
GROUP BY k, f, b
ORDER BY kind, k, v;
