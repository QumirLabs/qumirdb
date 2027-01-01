WITH q AS (SELECT id, sum(w) AS s FROM t WHERE grp = 1 GROUP BY id) SELECT count(*) AS n FROM q AS a WHERE NOT EXISTS (SELECT 1 FROM q AS b WHERE b.id = a.id AND b.s = a.s);
