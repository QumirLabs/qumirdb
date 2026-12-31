-- The struct is three columns, so the constant tag after it is the fourth one.
CREATE MODULE orbital LANGUAGE rust AS $$
#[repr(C)]
pub struct OrbitResult { pub root: f64, pub square: f64, pub positive: bool }
#[no_mangle]
pub extern "C" fn orbit_result(a: f64) -> OrbitResult {
  OrbitResult { root: a.sqrt(), square: a, positive: a > 0.0 }
}
$$;
CREATE FUNCTION orbit_result(a DOUBLE) RETURNS (DOUBLE, DOUBLE, BOOL)
SET MODULE TO orbital SET SYMBOL TO orbit_result;
SELECT square, tag
FROM (SELECT orbit_result(a) AS (root, square, positive), 1 AS tag FROM t
      UNION ALL
      SELECT orbit_result(a) AS (root, square, positive), 10 AS tag FROM t) u
WHERE square > 5;
