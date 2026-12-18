-- The operand of a simple CASE runs first, as in PostgreSQL, also next to a NULL comparand.
SELECT id, CASE abs(a) WHEN lo THEN 1 WHEN 7 THEN 2 ELSE 0 END AS c FROM z ORDER BY id;
