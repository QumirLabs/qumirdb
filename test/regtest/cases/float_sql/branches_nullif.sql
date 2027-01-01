-- REAL absorbs NUMERIC arithmetic also where NULLIF shares it between its comparison and its result.
SELECT id, CASE WHEN id > 1 THEN f ELSE NULLIF(k * 1.1, 4) END = CAST(1.1 AS REAL) AS shared_branch,
  coalesce(f, NULLIF(k * 1.1, 4)) AS co_shared
FROM (SELECT id, CAST(d AS REAL) AS f, k FROM t) q
ORDER BY id;
