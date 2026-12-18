-- The operand runs before the bounds, as in PostgreSQL: abs(a) raises on row 5 before
-- the cast of the lower bound does.
SELECT id, abs(a) BETWEEN CAST(a AS DECIMAL(18,2)) AND 10 AS c FROM z ORDER BY id;
