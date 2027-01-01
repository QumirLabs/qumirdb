SELECT *
FROM (SELECT count(*) AS n, sum(x) AS s, count(DISTINCT k) AS dk FROM facts WHERE q < 5) AS lo,
     (SELECT count(*) AS n2, sum(x) AS s2, count(DISTINCT k) AS dk2 FROM facts WHERE q >= 5) AS hi;
