SELECT id, max(id) OVER (PARTITION BY g ORDER BY s DESC, id) AS m,
    rank() OVER (PARTITION BY s, id % 5 ORDER BY id DESC) AS rs, sum(id) OVER (PARTITION BY i ORDER BY id) AS si
FROM t ORDER BY id;
