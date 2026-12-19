-- The operand runs only on the rows the guard keeps: row 5 never reaches abs(a).
SELECT id FROM z WHERE a > -10 AND abs(a) BETWEEN lo AND 7 ORDER BY id;
