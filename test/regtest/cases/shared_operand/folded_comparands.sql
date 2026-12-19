-- NULL comparands fold the comparisons away, as in PostgreSQL: nothing uses the operand.
SELECT id, CASE abs(a) WHEN NULL THEN 1 ELSE 0 END AS c, abs(a) BETWEEN NULL AND NULL AS d FROM z ORDER BY id;
