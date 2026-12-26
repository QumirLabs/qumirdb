-- A bare NULL takes the type of the other column in INTERSECT, EXCEPT and IN, as in UNION.
SELECT 'intersect' AS op, d, ts FROM (SELECT d, ts FROM stamps INTERSECT SELECT NULL, NULL) i
UNION ALL SELECT 'except', d, ts FROM (SELECT d, ts FROM stamps EXCEPT SELECT NULL, NULL) e
UNION ALL SELECT 'in', d, ts FROM stamps WHERE d IN (SELECT NULL)
ORDER BY op, d;
