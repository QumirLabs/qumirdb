SELECT k, count(*) AS cnt FROM (SELECT quad AS k, w FROM t UNION ALL SELECT grp AS k, w FROM t) AS u WHERE k IN (SELECT grp FROM t) GROUP BY k ORDER BY k;
