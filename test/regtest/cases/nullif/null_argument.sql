-- A NULL second argument never matches.
SELECT id, NULLIF(b, NULL) AS c FROM t ORDER BY id;
