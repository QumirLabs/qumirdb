-- Queries take QumirDB's own types by name, so a module cannot declare one of them.
CREATE MODULE text LANGUAGE ozlang AS $$
(block
  (type StringView <struct (Weight i64)>)
  (fun weight ((var x i64)) -> i64
    (block (return x))))
$$;
SELECT a FROM t;
