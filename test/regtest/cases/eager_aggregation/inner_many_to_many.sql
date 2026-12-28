SELECT d.h, COUNT(*) AS n, COUNT(s.x) AS nx, SUM(s.x) AS sx, MIN(s.x) AS mn, MAX(s.s) AS mx, AVG(s.x) AS av
FROM sales AS s JOIN dim AS d ON s.k = d.k
GROUP BY d.h
ORDER BY d.h;
