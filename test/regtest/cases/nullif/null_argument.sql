-- A NULL second argument never matches; an untyped NULL first argument gives NULL.
SELECT id, NULLIF(b, NULL) AS c, NULLIF(NULL, a) AS d, NULLIF(NULL, NULL) AS e FROM t ORDER BY id;
