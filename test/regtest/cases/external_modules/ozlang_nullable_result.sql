-- A function may answer NULL for a value. COALESCE computes no argument after one that is never NULL.
CREATE MODULE math LANGUAGE ozlang AS $$
(block
  (use qumirdb)
  (fun maybe ((var x f64)) -> <named Nullable [f64]>
    (block (return (cast (struct ((Value x) (Valid (> x 5.0)))) <named Nullable [f64]>)))))
$$;
SELECT a, coalesce(maybe(a), 0) AS b, NULLIF(maybe(a), 4) AS c, maybe(a) IN (3, 9) AS d, coalesce(1, CAST(CAST(a AS DECIMAL(9,2)) AS DECIMAL(9,0))) AS e FROM t;
