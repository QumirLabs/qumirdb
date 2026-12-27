SELECT d.h, COUNT(DISTINCT s.r) AS na, SUM(s.x) AS sx
FROM sales AS s JOIN dim AS d ON s.k = d.k
GROUP BY d.h
ORDER BY d.h;
