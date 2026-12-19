-- The scan probes the runtime filter with a key whose row groups hold
-- dictionary codes, so it reads that key as strings.
SELECT t.m, count(*) AS n FROM t JOIN t b ON t.m = b.m WHERE b.k = 4 GROUP BY t.m;
