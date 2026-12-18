-- A computed operand is evaluated once and compared with both bounds.
SELECT id, b * 2 BETWEEN 30 AND 60 AS c FROM t ORDER BY id;
