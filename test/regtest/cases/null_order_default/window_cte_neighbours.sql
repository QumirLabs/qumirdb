-- The shape of TPC-DS Q47: a CTE with group means and a rank, joined with itself on the neighbour ranks.
-- The outlier filter runs over DECIMAL and over DOUBLE PRECISION, where a NULL measure never passes.
WITH v AS (
    SELECT g, id, f, x, avg(x) OVER (PARTITION BY g, id % 2) AS mean_x, avg(f) OVER (PARTITION BY g, id % 2) AS mean_f,
        rank() OVER (PARTITION BY g ORDER BY id) AS rn
    FROM (SELECT g, id, f, CAST(id * id AS DECIMAL(15, 2)) AS x FROM t) q
)
SELECT 'decimal' AS kind, v.id AS id, v.x AS x, v.mean_x AS mean_x, v.mean_f AS mean_f, prev.x AS before, next.x AS after
FROM v, v AS prev, v AS next
WHERE v.g = prev.g AND v.g = next.g AND v.rn = prev.rn + 1 AND v.rn = next.rn - 1 AND v.id > 2 AND v.mean_x > 0
    AND CASE WHEN v.mean_x > 0 THEN abs(v.mean_x - v.x) / v.mean_x ELSE NULL END > 3e-1
UNION ALL
SELECT 'double', id, x, mean_x, mean_f, NULL, NULL FROM v
WHERE CASE WHEN mean_f > 0 THEN abs(f - mean_f) / mean_f ELSE NULL END > 0.1
ORDER BY kind, id;
