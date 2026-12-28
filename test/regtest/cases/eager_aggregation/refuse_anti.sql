SELECT s.d, s.k, COUNT(*) AS n, SUM(s.x) AS sx
FROM sales AS s JOIN days ON s.d = days.d
WHERE NOT EXISTS (SELECT 1 FROM dim AS d WHERE d.k = s.k AND d.lim < days.y)
GROUP BY s.d, s.k
ORDER BY s.d, s.k;
