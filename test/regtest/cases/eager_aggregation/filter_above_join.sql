SELECT d.w, s.r, COUNT(s.x) AS n, SUM(s.x) AS sx
FROM dim AS d LEFT JOIN sales AS s ON s.k = d.k
WHERE COALESCE(s.r, 0) = 0
GROUP BY d.w, s.r
ORDER BY d.w, s.r;
