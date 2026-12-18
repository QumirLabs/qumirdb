-- NULLIF in a filter and inside another expression.
SELECT id, coalesce(NULLIF(a, 1), -1) AS c FROM t WHERE NULLIF(b, 20) IS NOT NULL ORDER BY id;
