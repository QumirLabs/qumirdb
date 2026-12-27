SELECT d.h, SUM(s.x) AS sx, SUM(d.w) AS sw
FROM sales AS s JOIN dim AS d ON s.k = d.k
GROUP BY d.h
ORDER BY d.h;
