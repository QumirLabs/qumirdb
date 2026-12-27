SELECT count(*) AS cnt FROM (SELECT customer, line FROM orders WHERE status <> 1 EXCEPT SELECT customer, line FROM orders WHERE status <> 2) AS q;
