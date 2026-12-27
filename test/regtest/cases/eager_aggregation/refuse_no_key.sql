SELECT f.h, COUNT(s.x) AS nx
FROM sales AS s, far AS f
GROUP BY f.h
ORDER BY f.h;
