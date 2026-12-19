-- The first argument of NULLIF runs first, as in PostgreSQL, also next to a NULL one.
SELECT id, NULLIF(abs(a), lo) AS c FROM z ORDER BY id;
