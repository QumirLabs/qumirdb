-- Aggregates with keys are not one row each.
SELECT lo.k, lo.n, hi.n2
FROM (SELECT k, count(*) AS n FROM facts WHERE q < 9 GROUP BY k) AS lo,
     (SELECT k, count(*) AS n2 FROM facts WHERE q >= 9 GROUP BY k) AS hi
WHERE lo.k = hi.k
ORDER BY lo.k;
