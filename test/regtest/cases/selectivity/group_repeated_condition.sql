WITH q AS (SELECT grp, tag, count(*) AS cnt FROM t GROUP BY grp, tag) SELECT a.tag, a.cnt AS cnt_1, b.cnt AS cnt_2 FROM q AS a, q AS b WHERE a.tag = b.tag AND a.grp = 1 AND b.grp = 2 ORDER BY a.tag;
