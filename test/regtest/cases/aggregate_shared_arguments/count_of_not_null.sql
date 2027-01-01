-- a.x cannot be NULL: its count, the count inside its avg and count(*) are one state, and
-- its sum, min and max are not nullable. The second min and max are below zero in group 2.
-- The outer join makes b.x nullable, so b.x keeps a count of its own.
SELECT a.k, count(*) AS n, count(a.x) AS c, avg(a.x) AS m, count(b.x) AS bc, avg(b.x) AS bm,
    sum(a.x) AS s, min(a.x) AS lo, max(a.x) AS hi, min(a.x - a.x * a.x) AS nlo, max(a.x - a.x * a.x) AS nhi
FROM t a LEFT JOIN t b ON b.x = a.x + 4
GROUP BY a.k;
