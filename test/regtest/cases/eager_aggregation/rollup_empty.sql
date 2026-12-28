SELECT s.k, s.r, COUNT(*) AS n, COUNT(s.x) AS nx, SUM(s.x) AS sx
FROM sales AS s JOIN sales AS b ON s.k = b.k
WHERE b.a + s.r < 0
GROUP BY ROLLUP (s.k, s.r)
ORDER BY s.k, s.r;
