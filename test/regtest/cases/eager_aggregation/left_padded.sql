SELECT d.k, d.h, SUM(s.x) AS sx, COUNT(s.x) AS nx, MIN(s.x) AS mn, MAX(s.f) AS mf
FROM dim AS d LEFT JOIN sales AS s ON d.k = s.k
GROUP BY d.k, d.h
ORDER BY d.k, d.h;
