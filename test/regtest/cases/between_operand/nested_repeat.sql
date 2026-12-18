-- a * b repeats inside the repeated abs(a * b + a * b): bound in the next round.
SELECT id, abs(a * b + a * b) BETWEEN 20 AND 80 AS x, abs(a * b + a * b) + 1 AS y FROM t ORDER BY id;
