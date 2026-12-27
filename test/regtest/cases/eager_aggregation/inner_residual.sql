SELECT s.k, s.r, COUNT(*) AS n, SUM(s.x) AS sx
FROM sales AS s JOIN sales AS b ON s.k = b.k AND s.r < b.a
GROUP BY s.k, s.r
ORDER BY s.k, s.r;
