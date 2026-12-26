-- A bare NULL beside a TIMESTAMP is an INTERVAL, beside a DATE an INTEGER and as the factor
-- of an INTERVAL an INTEGER; COALESCE, which takes one type only, shows the result type.
SELECT coalesce(ts + NULL, ts) AS a, coalesce(ts - NULL, ts) AS b, coalesce(NULL - ts, ts - ts) AS c,
       coalesce(INTERVAL '1' DAY * NULL, INTERVAL '2' DAY) AS e, coalesce(d + NULL, d) AS f, coalesce(d - NULL, d) AS g
FROM stamps WHERE id = 1;
