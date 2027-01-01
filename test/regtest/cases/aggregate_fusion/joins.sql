-- The join conditions and `m.d < 4` are shared; the conditions on `w` go to the masks.
SELECT *
FROM (SELECT count(*) AS n1, sum(f.x) AS s1 FROM facts AS f, dim AS m WHERE f.d = m.d AND m.d < 4 AND m.w = 10) AS ten,
     (SELECT count(*) AS n3, sum(g.x) AS s3 FROM facts AS g, dim AS n WHERE g.d = n.d AND n.d < 4 AND n.w = 30) AS thirty,
     (SELECT count(*) AS n2, sum(h.x) AS s2 FROM facts AS h, dim AS o WHERE h.d = o.d AND o.d < 4 AND o.w IS NULL) AS none;
