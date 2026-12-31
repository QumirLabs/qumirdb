-- Window sum and max of REAL are REAL, avg is DOUBLE PRECISION; the states of sum and avg are
-- DOUBLE PRECISION, or the last running sum of n would be 16777226 and the sum of eight tenths 0.8000001.
SELECT id, sum(g) OVER (ORDER BY id) AS run_sum, max(g) OVER (ORDER BY id) AS run_max,
  avg(g) OVER (PARTITION BY id % 2) AS part_avg, sum(g) OVER (PARTITION BY id % 2) AS part_sum,
  sum(n) OVER (ORDER BY id) AS run_n, max(h) OVER (ORDER BY id DESC) AS run_max_h,
  sum(f) OVER (PARTITION BY id = 8) AS sum_f, avg(f) OVER (PARTITION BY id = 8) AS avg_f,
  avg(n) OVER (PARTITION BY id = 8) AS avg_n, sum(CAST(0.1 AS REAL)) OVER (PARTITION BY id = 8) AS tenths
FROM (SELECT id, CAST(e AS REAL) AS g, CAST(d AS REAL) AS f, CAST(k AS REAL) AS n,
  CASE WHEN id <> 5 THEN CAST(d AS REAL) END AS h FROM t WHERE id > 1) q
ORDER BY id;
