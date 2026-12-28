SELECT d.h, s.a, SUM(s.x) AS sx
FROM sales AS s JOIN dim AS d ON s.k = d.k
GROUP BY d.h, s.a
ORDER BY d.h, s.a;
