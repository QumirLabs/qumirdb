SELECT x.id FROM (SELECT id, CAST(d AS TIMESTAMP) AS ts FROM date_values) x
WHERE EXISTS (SELECT count(*) FROM (SELECT d AS d2, id FROM date_values) x WHERE x.d2 = ts AND x.id > 0) ORDER BY 1;
