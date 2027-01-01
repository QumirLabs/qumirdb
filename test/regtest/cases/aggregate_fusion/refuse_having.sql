-- HAVING may leave no row, so the aggregate is not a factor of one row.
SELECT *
FROM (SELECT count(*) AS n FROM facts WHERE q < 9 HAVING count(*) > 100) AS lo,
     (SELECT count(*) AS n2 FROM facts WHERE q >= 9) AS hi;
