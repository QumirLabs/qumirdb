SELECT 'group' AS part, s, count(*) AS n, min(k) AS lo FROM sd GROUP BY s
UNION ALL
SELECT 'distinct', s, 0, 0 FROM (SELECT DISTINCT s FROM sd) d
UNION ALL
SELECT 'join', a.s, count(*), min(b.k)
FROM (SELECT k, s FROM sd WHERE k % 7 <> 0) a JOIN sd b ON a.s = b.s
GROUP BY a.s;
