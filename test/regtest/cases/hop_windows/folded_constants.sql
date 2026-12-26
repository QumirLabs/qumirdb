-- Slide, size and offset are constant expressions, folded as any other: the windows of offset.sql.
SELECT k, count(*) AS c, min(ts) AS lo FROM HOP(e, ts, 2 + 2, 2 * 4, -(-3)) GROUP BY k;
