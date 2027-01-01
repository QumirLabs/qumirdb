-- A call with a nullable argument in a query that also reads a DECIMAL column.
SELECT id, p, NULLIF(round(coalesce(d, 1.0)), 3) AS rounded
FROM l WHERE round(coalesce(d, 1.0)) BETWEEN 0 AND 50 AND p > 0
ORDER BY id;
