-- A literal under a minus is a literal of its own digits, and a divisor that is not zero.
SELECT id, CAST(n AS DECIMAL(10,2)) / -0.5 AS a, CAST(n AS DECIMAL(10,2)) / -2 AS b,
  CAST(n AS DECIMAL(10,2)) % -2 AS c, CAST(n AS DECIMAL(10,2)) % -0.375 AS d, n % -2 AS e
FROM t ORDER BY id;
