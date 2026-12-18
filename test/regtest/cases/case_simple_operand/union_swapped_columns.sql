-- The second branch swaps the columns: the shared CASE operand is renamed once.
SELECT * FROM (SELECT a, b FROM t UNION ALL SELECT b, a FROM t) v
WHERE CASE a - b WHEN -9 THEN true WHEN 18 THEN true ELSE false END ORDER BY 1, 2;
