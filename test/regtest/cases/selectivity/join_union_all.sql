WITH c AS (SELECT k FROM (SELECT id AS k FROM t UNION ALL SELECT w FROM t) AS v WHERE k < 10)
SELECT 'one column' AS input, count(*) AS cnt
FROM (SELECT tag AS k FROM t WHERE id < 20 UNION ALL SELECT tag FROM t WHERE id >= 20) AS u JOIN t AS d ON k = d.tag
UNION ALL SELECT 'one range', count(*)
FROM (SELECT quad AS k FROM t UNION ALL SELECT u FROM skewed) AS u JOIN t AS d ON k = d.quad
UNION ALL SELECT 'two ranges', count(*)
FROM (SELECT id AS k FROM t WHERE id < 20 UNION ALL SELECT id FROM t WHERE id >= 20) AS u JOIN t AS d ON k = d.id
UNION ALL SELECT 'cut branches', count(*)
FROM (SELECT id AS k FROM t WHERE id < 10 UNION ALL SELECT id FROM t WHERE id BETWEEN 5 AND 14) AS u JOIN t AS d ON k = d.id WHERE d.tag = 'red'
UNION ALL SELECT 'one CTE', count(*)
FROM (SELECT k FROM c UNION ALL SELECT k FROM c) AS u JOIN t AS d ON k = d.id WHERE d.tag = 'red'
ORDER BY input;
