-- A NULL comparand gives NULL without the operand, as in PostgreSQL: no abs overflow.
SELECT id, CASE abs(v) WHEN NULL THEN 1 ELSE 0 END AS c, abs(v) BETWEEN NULL AND NULL AS d FROM t ORDER BY id;
