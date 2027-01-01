-- A COALESCE that comes down to a number literal is a value of its own type, not the literal: beside
-- a DECIMAL it is a DOUBLE or a BIGINT, beside an INTEGER a BIGINT.
SELECT id, CAST(id AS DECIMAL(10,2)) * COALESCE(NULL, 5.5) AS product,
  CAST(id AS DECIMAL(10,2)) + COALESCE(5.125, a) AS total,
  CAST(id AS DECIMAL(10,2)) - COALESCE(NULL, 5) AS difference,
  id + COALESCE(NULL, 2147483647) AS wide, id % COALESCE(NULL, 3) AS remainder
FROM t ORDER BY id;
