WITH q AS (SELECT id, w FROM t WHERE grp = 1) SELECT a.id, a.w, b.w AS w_2 FROM q AS a, q AS b WHERE a.id = b.id AND a.id < 15 ORDER BY a.id;
