-- tick counts its calls, so the last call of the last row returns them all: 3 per row,
-- one per construct (a copy per use would make 6).
CREATE MODULE counter LANGUAGE ozlang AS $$
(block
  (var calls = 0)
  (fun tick ((var x i64)) -> i64
    (block (= calls (+ calls 1)) (return calls))))
$$;
SELECT max(CASE tick(id) WHEN 0 THEN 0 WHEN -1 THEN 0 ELSE NULLIF(tick(id), 0) END) AS calls
FROM z
WHERE tick(id) BETWEEN 1 AND 100;
