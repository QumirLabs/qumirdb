-- Both arguments may be computed.
SELECT id, NULLIF(b + 0, a * 10) AS c FROM t ORDER BY id;
