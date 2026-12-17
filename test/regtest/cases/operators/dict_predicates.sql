SELECT CASE WHEN m LIKE 'AIR%' THEN 'air' WHEN m IN ('TRUCK', 'MAIL') THEN 'road' ELSE 'other' END AS kind,
       m <> 'SHIP' AS not_ship, count(*) AS c, min(k) AS lo, max(k) AS hi
FROM t
WHERE (m IN ('AIR', 'TRUCK', 'FOB') AND n = 'NONE')
   OR (m BETWEEN 'MAIL' AND 'SHIP' AND n NOT LIKE '%O%')
   OR (m IS NULL AND lower(n) = 'cod')
   OR m NOT IN ('AIR', NULL)
GROUP BY 1, 2
ORDER BY 1, 2;
