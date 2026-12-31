-- Every lane folds its rows before the combine: a lane without rows must not change the answer,
-- and a GROUP BY of a constant over no rows gives no row.
SELECT 'values' AS part, count(*) AS c, count(n) AS cn, sum(n) AS s, min(n) AS mn, max(n) AS mx, avg(n) AS a FROM t
UNION ALL SELECT 'one lane', count(*), count(n), sum(n), min(n), max(n), avg(n) FROM t WHERE n * n > 10
UNION ALL SELECT 'no rows', count(*), count(n), sum(n), min(n), max(n), avg(n) FROM t WHERE n * n > 100
UNION ALL SELECT 'nulls', count(*), count(n), sum(n), min(n), max(n), avg(n) FROM t WHERE n IS NULL
UNION ALL SELECT 'not null', count(*), count(n), sum(n), min(n), max(n), avg(n)
FROM (SELECT coalesce(n, 0) AS n FROM t) q
UNION ALL SELECT 'not null, no rows', count(*), count(n), sum(n), min(n), max(n), avg(n)
FROM (SELECT coalesce(n, 0) AS n FROM t) q WHERE n * n > 100
UNION ALL SELECT 'group', count(*), count(n), sum(n), min(n), max(n), avg(n) FROM t WHERE n * n > 100 GROUP BY 1 + 1;
