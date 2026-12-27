SELECT b.k, SUM(a.x) AS sx, COUNT(*) AS n
FROM sales AS a JOIN sales AS b ON a.k = b.k
GROUP BY b.k
ORDER BY b.k;
