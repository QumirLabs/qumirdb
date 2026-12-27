SELECT d.h, SUM(s.x) AS sx
FROM sales AS s JOIN dim AS d ON s.k = d.k
WHERE d.h = 'c' AND d.lim = 5 AND d.w = 1
GROUP BY d.h
ORDER BY d.h;
