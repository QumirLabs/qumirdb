-- ISO 8601 UTC: a 'T' or a space, up to six fraction digits, an optional 'Z'; the text always
-- has six fraction digits and 'Z'. An instant before 1970 is on the day that starts before it.
SELECT TIMESTAMP '2026-12-26T16:37:25.123456Z' AS a, TIMESTAMP '2026-12-26 16:37:25' AS b,
       TIMESTAMP '2026-12-26 16:37:25.5' AS c, TIMESTAMP '1969-12-31 23:59:59.999999' AS d,
       TIMESTAMP '+294247-01-10 04:00:54.775807' AS e, CAST(TIMESTAMP '0001-01-01 00:00:00' AS VARCHAR) AS f,
       CAST('2026-12-26 16:37:25.1Z' AS TIMESTAMP) AS g
FROM stamps WHERE id = 1;
