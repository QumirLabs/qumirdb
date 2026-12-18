-- Strings compare by value; a NULL first argument stays NULL.
SELECT id, NULLIF(name, 'abc') AS c FROM names ORDER BY id;
