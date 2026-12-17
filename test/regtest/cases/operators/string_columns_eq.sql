SELECT k, 'eq' AS op FROM t WHERE a = b UNION ALL SELECT k, 'ne' AS op FROM t WHERE a <> b;
