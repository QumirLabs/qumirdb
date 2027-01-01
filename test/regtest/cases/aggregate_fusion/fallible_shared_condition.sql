-- The cast fails on a row that neither member reads, so the OR of the masks stands before it.
SELECT (SELECT count(*) FROM dim WHERE name IS NOT NULL AND CAST(w * d AS DECIMAL(2,0)) > 5) AS named,
       (SELECT count(*) FROM dim WHERE d < 3 AND CAST(w * d AS DECIMAL(2,0)) > 5) AS low;
