WITH v AS (SELECT a.grp AS grp, max(a.id * b.id) AS m FROM t AS a JOIN t AS b ON a.tag = b.tag GROUP BY a.grp)
SELECT 'cte' AS input, count(*) AS cnt FROM v JOIN v AS w ON v.grp = w.grp - 1
UNION ALL SELECT 'limit', count(*) FROM (SELECT id FROM t LIMIT 100 OFFSET 30) AS x
UNION ALL SELECT 'offset past the end', count(*) FROM (SELECT id FROM t LIMIT 100 OFFSET 50) AS x
UNION ALL SELECT 'top-sort', count(*) FROM (SELECT id FROM t ORDER BY quad DESC, id LIMIT 6) AS x
UNION ALL SELECT 'window', count(*) FROM (SELECT sum(quad) OVER (PARTITION BY grp) AS s FROM t) AS x WHERE s > 0
UNION ALL SELECT 'window top-k', count(*) FROM (SELECT rank() OVER (PARTITION BY tag ORDER BY grp) AS r FROM t) AS x WHERE r <= 2
ORDER BY input;
