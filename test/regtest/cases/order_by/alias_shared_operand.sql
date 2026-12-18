-- The parser shares the operand of a two-WHEN simple CASE, NULLIF and BETWEEN;
-- each use of the alias reads its expression.
SELECT id, a + 1 AS x FROM t
ORDER BY CASE x WHEN 2 THEN 0 WHEN 4 THEN 0 ELSE 1 END, NULLIF(x, 3) DESC, x BETWEEN 1 AND 3, id;
