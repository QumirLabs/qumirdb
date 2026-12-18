-- The operand of BETWEEN runs first, as in PostgreSQL, also next to a NULL bound:
-- abs(a) raises on row 5. The two conjuncts of the filter evaluate it once.
SELECT id FROM z WHERE abs(a) BETWEEN lo AND 7 ORDER BY id;
