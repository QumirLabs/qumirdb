-- A REAL compares with a numeric literal at double width, as in PostgreSQL: only 0.5 is exact.
SELECT id, NULLIF(r, 0.1) AS a, NULLIF(r, 3.1) AS b, NULLIF(r, 0.5) AS c, NULLIF(r, 0.1) IS NULL AS d FROM reals ORDER BY id;
