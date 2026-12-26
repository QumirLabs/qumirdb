-- A constant INTERVAL expression of whole days is a day count beside a DATE, also with
-- a negated INTERVAL, a negative factor, a product of integers and a CAST factor.
SELECT id, d + 2 * INTERVAL '1' DAY AS a, d - (INTERVAL '1' DAY + INTERVAL '1' DAY) AS b,
       INTERVAL '12' HOUR * 2 + d AS c, d + -5 days AS e, d + INTERVAL '1' DAY * -2 AS f,
       d + 2 * 3 * INTERVAL '1' DAY AS g, d + INTERVAL '1' DAY * CAST(2 AS INTEGER) AS h
FROM stamps ORDER BY id;
