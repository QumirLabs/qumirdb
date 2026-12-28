SELECT d.h, days.y, COUNT(*) AS n, SUM(s.x) AS sx, MAX(s.x) AS mx
FROM sales AS s JOIN dim AS d ON s.k = d.k JOIN days ON s.d = days.d
GROUP BY ROLLUP (d.h, days.y)
ORDER BY d.h, days.y;
