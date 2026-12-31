-- The grand total over an empty table is one row with a NULL sum, so no value is NOT IN the list.
SELECT v FROM w WHERE v NOT IN (SELECT sum(v) FROM t GROUP BY ROLLUP(k));
