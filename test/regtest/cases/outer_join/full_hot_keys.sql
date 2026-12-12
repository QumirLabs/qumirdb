SELECT count(*) AS n, count(l.v) AS ln, count(r.v) AS rn, sum(l.v) AS lv, sum(r.v) AS rv
FROM (
    SELECT o1.ov + o2.ov AS v, CASE WHEN o1.ov > 0 THEN -1 ELSE o1.ov END AS k
    FROM o o1, o o2, o o3, o o4) l
FULL JOIN (
    SELECT o1.ov - o2.ov AS v, CASE WHEN o1.ov > 0 THEN -2 ELSE o1.ov END AS k
    FROM o o1, o o2, o o3, o o4) r
ON l.k = r.k;
