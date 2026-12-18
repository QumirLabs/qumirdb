-- The second branch swaps the columns: the shared NULLIF operand is renamed once.
SELECT * FROM (SELECT a, b FROM t UNION ALL SELECT b, a FROM t) v
WHERE NULLIF(a * 2, b) BETWEEN 1 AND 50 ORDER BY 1, 2;
