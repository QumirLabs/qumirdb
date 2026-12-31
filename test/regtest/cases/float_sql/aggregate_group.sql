-- The states are DOUBLE PRECISION: with states of REAL the mean of n would be 4194307.
SELECT id % 2 AS grp, sum(g) AS s, avg(g) AS a, min(g) AS lo, max(g) AS hi,
  sum(f) AS sf, avg(n) AS an, min(h) AS loh, max(h) AS hih
FROM (SELECT id, CAST(e AS REAL) AS g, CAST(d AS REAL) AS f, CAST(k + 1 AS REAL) AS n,
  CASE WHEN id <> 5 THEN CAST(d AS REAL) END AS h FROM t WHERE id > 1) q
GROUP BY grp ORDER BY grp;
