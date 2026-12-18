-- The join residual computes l.b - r.b once for both bounds.
SELECT l.id AS li, r.id AS ri FROM t l JOIN t r ON l.a = r.a AND l.b - r.b BETWEEN 0 AND 30 ORDER BY 1, 2;
