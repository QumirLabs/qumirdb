WITH x AS (SELECT p.k, p.v FROM r p JOIN r q ON p.k = q.k WHERE p.v <> q.v)
SELECT 'a' AS g, x.k, count(*) AS n FROM x WHERE x.k IN (SELECT k FROM i WHERE v = 10) GROUP BY x.k
UNION ALL
SELECT 'b' AS g, x.k, count(*) AS n FROM x WHERE x.k IN (SELECT k FROM i WHERE v = 3) GROUP BY x.k;
