SELECT d.k, d.h, COUNT(*) AS n
FROM dim AS d LEFT JOIN sales AS s ON d.k = s.k
GROUP BY d.k, d.h
ORDER BY d.k, d.h;
