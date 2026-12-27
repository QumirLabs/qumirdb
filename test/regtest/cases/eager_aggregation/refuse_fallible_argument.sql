SELECT d.h, SUM(s.a / s.b) AS q
FROM sales AS s JOIN dim AS d ON s.k = d.k
GROUP BY d.h
ORDER BY d.h;
