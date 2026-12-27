SELECT count(*) AS groups FROM (SELECT DISTINCT grp, tag FROM (SELECT grp, tag FROM t UNION ALL SELECT grp, tag FROM t WHERE grp < 2) AS u) AS q;
