-- The order decides which rows the skip drops, and the filter sees only the rest.
SELECT count(*) AS n, sum(k) AS s FROM (SELECT k FROM t ORDER BY k DESC OFFSET 3) u WHERE k < 11;
