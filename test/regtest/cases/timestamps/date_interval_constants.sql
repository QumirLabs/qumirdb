-- A constant INTERVAL expression of whole days is a day count beside a DATE.
SELECT id, d + 2 * INTERVAL '1' DAY AS a, d - (INTERVAL '1' DAY + INTERVAL '1' DAY) AS b,
       INTERVAL '12' HOUR * 2 + d AS c
FROM stamps ORDER BY id;
