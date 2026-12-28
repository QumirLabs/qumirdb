SELECT days.y, COUNT(*) AS n, SUM(s.x) AS sx
FROM sales AS s JOIN days ON s.d = days.d
WHERE NOT EXISTS (SELECT 1 FROM dim AS d WHERE d.k = s.k AND d.lim > s.r)
GROUP BY days.y
ORDER BY days.y;
