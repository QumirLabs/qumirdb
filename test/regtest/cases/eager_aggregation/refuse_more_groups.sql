SELECT d.lim, SUM(s.x) AS sx, COUNT(*) AS n
FROM sales AS s JOIN dim AS d ON s.k = d.k JOIN days ON s.d = days.d
GROUP BY d.lim
ORDER BY d.lim;
