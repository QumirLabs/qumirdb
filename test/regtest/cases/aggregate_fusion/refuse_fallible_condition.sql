-- `a / b > 1` of one member would be computed for the rows of the other, where b is 0.
SELECT (SELECT count(*) FROM facts WHERE b <> 0 AND a / b > 1) AS lo,
       (SELECT count(*) FROM facts WHERE b = 0) AS hi;
