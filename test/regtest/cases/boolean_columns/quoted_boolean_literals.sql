SELECT a.x, a.b = 'yes' AS yes, a.n IN ('t', 'off') AS listed
FROM t a JOIN t b ON a.x = b.x AND b.n <> 'f'
WHERE a.x < 16 AND a.b = '1'
ORDER BY a.x;
