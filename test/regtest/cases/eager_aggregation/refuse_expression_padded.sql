SELECT d.k, d.h, SUM(COALESCE(s.x, 100)) AS sx, SUM(1) AS ones
FROM dim AS d LEFT JOIN sales AS s ON d.k = s.k
GROUP BY d.k, d.h
ORDER BY d.k, d.h;
