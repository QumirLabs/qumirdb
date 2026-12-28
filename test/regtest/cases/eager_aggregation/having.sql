SELECT d.h, SUM(s.x) AS sx
FROM sales AS s JOIN dim AS d ON s.k = d.k
GROUP BY d.h
HAVING SUM(s.x) > 100 AND COUNT(*) > 30
ORDER BY d.h;
