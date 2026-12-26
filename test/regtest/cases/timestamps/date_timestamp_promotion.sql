-- A DATE beside a TIMESTAMP is the TIMESTAMP of its midnight UTC in set operations, CASE and
-- COALESCE too, as in comparisons and join keys.
SELECT 'union' AS op, t FROM (SELECT d AS t FROM stamps UNION ALL SELECT ts FROM stamps) u
UNION ALL SELECT 'intersect', t FROM (SELECT d AS t FROM stamps INTERSECT SELECT ts FROM stamps) i
UNION ALL SELECT 'except', t FROM (SELECT ts AS t FROM stamps EXCEPT SELECT d FROM stamps) e
UNION ALL SELECT 'case', CASE WHEN id = 1 THEN d ELSE ts END FROM stamps
UNION ALL SELECT 'coalesce', coalesce(d, ts) FROM stamps
ORDER BY op, t;
