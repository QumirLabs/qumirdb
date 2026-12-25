-- Columns named like the temporaries of generated kernels: of a nullable operand (__nx0)
-- and of a shared operand (__shared0__).
-- DuckDB: the same query over kernel_locals.
SELECT n, i + "__nx0" AS a, (n + i) BETWEEN "__shared0__" AND 8 AS b,
       CASE n + i WHEN 2 THEN 1 WHEN 4 THEN 2 ELSE 0 END + "__shared0__" AS c
FROM (SELECT n, i, rowset AS "__nx0", "__arena__" AS "__shared0__" FROM kernel_locals)
ORDER BY n;
