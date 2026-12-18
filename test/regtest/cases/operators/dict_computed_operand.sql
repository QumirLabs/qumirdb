-- A computed operand of a dictionary column: each comparison stays a lookup of a dictionary table.
SELECT upper(m) BETWEEN 'A' AND 'MAIL' AS b,
       CASE upper(m) WHEN 'AIR' THEN 1 WHEN 'MAIL' THEN 2 WHEN 'SHIP' THEN 3 ELSE 0 END AS c, count(*) AS n
FROM t
WHERE lower(m) BETWEEN 'air' AND 'rail'
GROUP BY 1, 2
ORDER BY 1, 2;
