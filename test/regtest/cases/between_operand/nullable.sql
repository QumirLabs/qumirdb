-- A NULL operand gives NULL; a NULL bound gives FALSE when the other bound already fails.
SELECT id, a + 0 BETWEEN 1 AND 1 AS c, a + 0 BETWEEN NULL AND 1 AS d, a + 0 BETWEEN 2 AND NULL AS e FROM t ORDER BY id;
