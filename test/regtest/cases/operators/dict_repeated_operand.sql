-- A repeat inside a dictionary-table predicate: upper(m) runs once per dictionary entry.
SELECT m, count(*) AS n FROM t WHERE upper(m) || upper(m) = 'AIRAIR' OR upper(m) || upper(m) = 'MAILMAIL' GROUP BY m ORDER BY m;
