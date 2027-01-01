-- -0 and 0 are peers, so id DESC orders them.
SELECT id, f FROM (SELECT id, CAST(d AS REAL) AS f FROM t) q ORDER BY f, id DESC;
