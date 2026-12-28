SELECT DISTINCT d.h, s.d
FROM sales AS s JOIN dim AS d ON s.k = d.k
ORDER BY d.h, s.d;
