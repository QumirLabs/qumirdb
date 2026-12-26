-- Unary minus negates an INTERVAL: a constant, one beside a TIMESTAMP and a column.
SELECT id, -INTERVAL '2' DAY AS a, ts + -INTERVAL '2' DAY AS b, -(ts - ts_ms) AS c
FROM stamps ORDER BY id;
