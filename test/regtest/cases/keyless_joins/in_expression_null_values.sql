SELECT id,
    a NOT IN (SELECT k FROM s WHERE k > 1) AS null_operand,
    id NOT IN (SELECT x FROM u) AS null_in_list,
    a NOT IN (SELECT x FROM e) AS empty_list
FROM t
WHERE id = 1 OR id = 3 OR NOT (id IN (SELECT x FROM u));
