SELECT count(*) AS cnt FROM (SELECT c.id FROM customers AS c JOIN t ON t.id = c.city WHERE t.tag = 'red' GROUP BY c.id) AS q WHERE NOT EXISTS (SELECT 1 FROM orders AS o WHERE o.customer = q.id);
