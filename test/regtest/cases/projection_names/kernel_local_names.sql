-- Columns named like the locals of a generated kernel (n, i, cols) reach the filter, project,
-- residual and aggregate kernels bare, after the subqueries have dropped their qualifiers.
SELECT i, count(*) AS c, sum(n + selection * left_row) AS s, max(upper(cols)) AS u
FROM (SELECT n, cols, selection, left_row FROM kernel_locals ORDER BY n LIMIT 10) a
JOIN (SELECT i, cols AS k, rowset FROM kernel_locals ORDER BY n LIMIT 11) b
  ON a.cols = b.k AND n + i + rowset > 6
WHERE n > 1 AND cols <> 'z'
GROUP BY i ORDER BY i;
