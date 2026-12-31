-- a.x cannot be NULL: its count, the count inside its avg and count(*) are one state.
-- The outer join makes b.x nullable, so b.x keeps a count of its own.
SELECT a.k, count(*) AS n, count(a.x) AS c, avg(a.x) AS m, count(b.x) AS bc, avg(b.x) AS bm
FROM t a LEFT JOIN t b ON b.x = a.x + 4
GROUP BY a.k;
