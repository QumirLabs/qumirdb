SELECT d.h, days.y, SUM(s.x) AS sx, COUNT(*) AS n
FROM sales AS s JOIN days ON s.d = days.d JOIN dim AS d ON s.k = d.k
WHERE days.y > 1999
GROUP BY d.h, days.y
ORDER BY d.h, days.y;
