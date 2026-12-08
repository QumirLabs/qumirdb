-- Columns named like the locals of a generated kernel (n, i, cols), like its generated names
-- (__c0_value), its parameters (__arena__, __regexes__) or a function (upper) reach the filter,
-- project, residual and aggregate kernels bare, after the subqueries have dropped their qualifiers.
SELECT i, count(*) AS c, sum(n + selection * left_row + "upper") AS s, max(upper(cols)) AS u
FROM (SELECT n, cols, selection, left_row, "__c0_value", "__arena__", "upper"
      FROM kernel_locals ORDER BY n LIMIT 10) a
JOIN (SELECT i, cols AS k, rowset, "__regexes__" FROM kernel_locals ORDER BY n LIMIT 11) b
  ON a.cols = b.k AND n + i + rowset > 6
WHERE n > 1 AND cols <> 'z' AND "__c0_value" > 2 AND "__arena__" > 3 AND "__regexes__" >= 0
  AND cols || 'y' <> 'zz' AND regexp_replace(cols, 'x', 'q') <> 'q'
GROUP BY i ORDER BY i;
