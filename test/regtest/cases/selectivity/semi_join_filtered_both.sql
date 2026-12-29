SELECT count(*) AS cnt FROM customers AS c WHERE c.city = 1 AND EXISTS (SELECT 1 FROM orders AS o WHERE o.customer = c.id AND o.status = 1);
