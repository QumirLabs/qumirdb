-- NULLIF returns NULL when its arguments are equal and the first argument otherwise.
-- A NULL first argument stays NULL: NULL = x is not true.
SELECT id, NULLIF(a, 1) AS c FROM t ORDER BY id;
