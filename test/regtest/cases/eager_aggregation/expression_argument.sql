SELECT d.h, SUM(s.x * 2 + s.a) AS sx, AVG(s.x * s.a) AS av, SUM(s.f) AS sf
FROM sales AS s JOIN dim AS d ON s.k = d.k
GROUP BY d.h
ORDER BY d.h;
