-- -0 and 0 form one group, NaN of either sign one group; `+ 0` prints the zero group as 0.
WITH v AS (SELECT d FROM t UNION ALL SELECT -d FROM t WHERE id IN (3, 4, 5))
SELECT 'real' AS kind, f + CAST(0 AS REAL) AS v, count(*) AS c
FROM (SELECT CAST(d AS REAL) AS f FROM v) q GROUP BY f
UNION ALL
SELECT 'double', d + 0, count(*) FROM v GROUP BY d
ORDER BY kind, v;
