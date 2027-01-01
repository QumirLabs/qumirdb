-- The fused row joins the other inputs of the cross join as each member did.
SELECT m.d, lo.n, hi.n2, lo.n + hi.n2 AS both
FROM dim AS m,
     (SELECT count(*) AS n FROM facts WHERE q < 9) AS lo,
     (SELECT count(*) AS n2 FROM facts WHERE q >= 9) AS hi
WHERE m.d < hi.n2
ORDER BY m.d;
