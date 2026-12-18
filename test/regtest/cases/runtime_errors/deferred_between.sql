-- abs(v) runs once for both bounds; the rows the filter drops raise no error.
SELECT id, abs(v) BETWEEN 0 AND 4 AS c FROM t WHERE v > -10 ORDER BY id;
