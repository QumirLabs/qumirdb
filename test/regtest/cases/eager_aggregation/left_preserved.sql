SELECT d.h, COUNT(*) AS n, SUM(s.x) AS sx
FROM sales AS s LEFT JOIN dim AS d ON s.k = d.k
GROUP BY d.h
ORDER BY d.h;
