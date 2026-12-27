SELECT count(*) AS cnt FROM customers AS c WHERE c.city = 1 AND NOT EXISTS (SELECT 1 FROM orders AS o WHERE o.customer = c.id);
