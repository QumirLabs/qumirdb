-- The rows that a LIMIT keeps may differ between two reads.
SELECT *
FROM (SELECT count(*) AS n FROM (SELECT q FROM facts ORDER BY id LIMIT 5) AS s WHERE q < 4) AS lo,
     (SELECT count(*) AS n2 FROM (SELECT q FROM facts ORDER BY id LIMIT 5) AS s WHERE q >= 4) AS hi;
