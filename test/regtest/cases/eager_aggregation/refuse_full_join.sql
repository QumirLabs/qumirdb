SELECT d.h, SUM(s.x) AS sx
FROM sales AS s FULL JOIN dim AS d ON s.k = d.k
GROUP BY d.h
ORDER BY d.h;
