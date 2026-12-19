-- BETWEEN uses its NULLIF operand twice; the kernel evaluates it once.
SELECT id, NULLIF(a * 10, b) BETWEEN 1 AND 50 AS c FROM t ORDER BY id;
